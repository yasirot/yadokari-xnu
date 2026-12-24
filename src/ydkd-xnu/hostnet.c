/*
 * SPDX-License-Identifier: MIT
 *
 * ネットワーク (hostnet.h、internal/design/network.md)。ゲストの en0 のフレームを libslirp (QEMU の -netdev user と同じ
 * ユーザーモードの NAT: DHCP、DNS の中継、TCP / UDP をホストの socket に) と交換する。
 *
 * - libslirp と依存の glib は LGPL を含むので取り込まず、--net の時だけ ydkd-xnu.exe の横の libslirp-0.dll を
 *   LoadLibrary で読む (無ければネットワーク無しで起動を続ける)。DLL は UCRT、こちらは msvcrt なので、CRT のもの
 *   (malloc / free の組、FILE *) を境の向こうに渡さない
 * - libslirp は 1 本のスレッドからしか呼べないので、受け持ちのスレッド (net_thread) がすべての呼び出しを持つ
 *   - ゲスト → ホスト: CPU のスレッドが hostnet_send で送る輪に写し、WSAPoll で眠っていれば起こす (ループバックの
 *     UDP の socket に 1 バイト)。uproc の錠は取らない
 *   - ホスト → ゲスト: libslirp の send_packet が受ける輪に積み、mailbox を増やして CPU 0 を起こす (入力と同じ)。
 *     カーネルの受け取りのスレッドが hostnet_recv で取る (Win32 を呼ばないので、カーネルのスタックから直に)
 * - 何がホストの外へ出たかを見るため、DHCP、DNS の問い合わせの名前、TCP の接続の始まりを記録に書く
 *   (YDK_NET_LOG=0 で出さない、=1 ですべてのフレーム)
 * - ゲストへ渡した量は 10 MB ごとに記録に書く。YDK_NET_RX_LIMIT_MB=N で、N MB を超えたらゲストへのフレームを全部落とす
 *   (大きなダウンロードを始めさせない試しのため。TCP は送り直しを待つだけになる)
 */
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include "hostnet.h"
#include "pushbrake.h"
#ifdef YDK_HAVE_SLIRP
#include <libslirp.h>
#endif

static void log_line(const char *fmt, ...) __attribute__((format(gnu_printf, 1, 2)));
static void log_line(const char *fmt, ...)
{
	/* 1 回の WriteFile で書く (ほかのスレッドの記録 (見張りの一覧など) と行の途中で混ざらないように) */
	static const char prefix[] = "ydkd-xnu: ネット: ";
	char buf[640];
	size_t p = sizeof prefix - 1;
	memcpy(buf, prefix, p);
	va_list ap;
	va_start(ap, fmt);
	int n = vsnprintf(buf + p, sizeof buf - p - 1, fmt, ap);
	va_end(ap);
	if (n < 0)
		return;
	if (n > (int)(sizeof buf - p - 2))
		n = (int)(sizeof buf - p - 2);
	buf[p + (size_t)n] = '\n';
	DWORD w;
	WriteFile(GetStdHandle(STD_ERROR_HANDLE), buf, (DWORD)(p + (size_t)n + 1), &w, NULL);
}

static int requested, enabled;
/* ローカル管理の決まった番地 ("YDK")。ホストの番地から作らない */
static uint8_t guest_mac[8] = {0x02, 0x59, 0x44, 0x4b, 0x00, 0x01};
static volatile int32_t mailbox;

void hostnet_request(void)
{
	requested = 1;
}

int hostnet_enabled(void)
{
	return enabled;
}

void hostnet_mac(uint8_t mac[8])
{
	memcpy(mac, guest_mac, 8);
}

volatile int32_t *hostnet_mailbox(void)
{
	return &mailbox;
}

struct frame {
	uint32_t len;
	uint8_t data[YDK_NET_FRAME_MAX];
};

/* ホスト → ゲスト: 書くのは受け持ちのスレッドだけ、読むのはカーネルの受け取りのスレッドだけ */
#define RX_SLOTS 1024
static struct frame *rx_ring;
static volatile uint32_t rx_head, rx_tail;
static volatile LONG rx_dropped;

/* ゲスト → ホスト: 書くのは CPU のスレッド (いくつも。錠の中で)、読むのは受け持ちのスレッド */
#define TX_SLOTS 512
static struct frame *tx_ring;
static uint32_t tx_head, tx_tail;
static CRITICAL_SECTION tx_cs;
static volatile LONG tx_dropped;
static volatile LONG loop_sleeping;
static SOCKET wake_sock = INVALID_SOCKET;
static volatile LONG64 n_tx, n_rx;
/* ゲストへ渡したバイト数 (受け持ちのスレッドだけが書く)、YDK_NET_RX_LIMIT_MB の上限 (0 は無し) */
static long long rx_bytes, rx_limit;
static int rx_limit_hit;

int32_t YDK_SYSV hostnet_recv(uint64_t buf, uint32_t size)
{
	uint32_t t = rx_tail;
	if (!enabled || t == __atomic_load_n(&rx_head, __ATOMIC_ACQUIRE))
		return 0;
	const struct frame *f = &rx_ring[t % RX_SLOTS];
	int32_t n = (int32_t)f->len;
	if (f->len <= size)
		memcpy((void *)(uintptr_t)buf, f->data, f->len);
	else
		n = -1;
	__atomic_store_n(&rx_tail, t + 1, __ATOMIC_RELEASE);
	return n;
}

static void wake_loop(void)
{
	if (InterlockedCompareExchange(&loop_sleeping, 0, 1) == 1 && wake_sock != INVALID_SOCKET)
		send(wake_sock, "w", 1, 0);
}

int32_t hostnet_send(uint64_t frame, uint32_t len)
{
	if (!enabled || len < 14 || len > YDK_NET_FRAME_MAX)
		return -1;
	EnterCriticalSection(&tx_cs);
	if (tx_head - tx_tail >= TX_SLOTS) {
		LeaveCriticalSection(&tx_cs);
		InterlockedIncrement(&tx_dropped);
		wake_loop();
		return -1;
	}
	struct frame *f = &tx_ring[tx_head % TX_SLOTS];
	memcpy(f->data, (const void *)(uintptr_t)frame, len);
	f->len = len;
	tx_head++;
	LeaveCriticalSection(&tx_cs);
	wake_loop();
	return 0;
}

/* --- フレームの記録 ------------------------------------------------------------------------------- */
static int log_mode = 1; /* 0 出さない、1 外へ出るものの要点、2 すべて */

static uint16_t be16(const uint8_t *p)
{
	return (uint16_t)(p[0] << 8 | p[1]);
}

static void ip4(char *s, size_t n, const uint8_t *p)
{
	snprintf(s, n, "%u.%u.%u.%u", p[0], p[1], p[2], p[3]);
}

/* DNS の問いの名前 (q は DNS の見出しの先頭) */
static void dns_qname(const uint8_t *q, size_t len, char *out, size_t outn)
{
	size_t at = 12, o = 0;
	out[0] = 0;
	while (at < len && q[at] && o + 2 < outn) {
		size_t l = q[at++];
		if (l > 63 || at + l > len)
			break;
		if (o)
			out[o++] = '.';
		for (size_t i = 0; i < l && o + 1 < outn; i++)
			out[o++] = (q[at + i] > 32 && q[at + i] < 127) ? (char)q[at + i] : '?';
		at += l;
	}
	out[o] = 0;
}

static void log_frame(int out, const uint8_t *p, size_t len)
{
	if (!log_mode || len < 14)
		return;
	const char *dir = out ? "ゲスト→" : "→ゲスト";
	uint16_t type = be16(p + 12);
	if (type == 0x0806 && len >= 42) {
		static int narp;
		if (log_mode == 2 || narp++ < 4) {
			char a[20], b[20];
			ip4(a, sizeof a, p + 38);
			ip4(b, sizeof b, p + 28);
			log_line("%s ARP %s %s (%s)", dir, be16(p + 20) == 1 ? "問い" : "答え", a, b);
		}
		return;
	}
	if (type != 0x0800 || len < 34) {
		if (log_mode == 2)
			log_line("%s ethertype %#06x %zu バイト", dir, type, len);
		return;
	}
	const uint8_t *ip = p + 14;
	size_t ihl = (size_t)(ip[0] & 15) * 4;
	if (ihl < 20 || 14 + ihl > len)
		return;
	const uint8_t *l4 = ip + ihl;
	size_t l4len = len - 14 - ihl;
	char src[20], dst[20];
	ip4(src, sizeof src, ip + 12);
	ip4(dst, sizeof dst, ip + 16);
	uint8_t proto = ip[9];
	if (proto == 17 && l4len >= 8) {
		uint16_t sp = be16(l4), dp = be16(l4 + 2);
		const uint8_t *pl = l4 + 8;
		size_t pln = l4len - 8;
		if ((sp == 67 || sp == 68) && (dp == 67 || dp == 68) && pln >= 240) {
			int mt = 0;
			for (size_t at = 240; at + 2 <= pln && pl[at] != 255;) {
				if (pl[at] == 0) {
					at++;
					continue;
				}
				if (pl[at] == 53 && at + 2 < pln)
					mt = pl[at + 2];
				at += 2 + (size_t)pl[at + 1];
			}
			static const char *const names[] = {"?", "DISCOVER", "OFFER", "REQUEST", "DECLINE", "ACK", "NAK", "RELEASE", "INFORM"};
			char yi[20];
			ip4(yi, sizeof yi, pl + 16);
			log_line("%s DHCP %s (yiaddr %s)", dir, names[mt >= 1 && mt <= 8 ? mt : 0], yi);
			return;
		}
		if ((dp == 53 || sp == 53) && pln >= 12) {
			char name[256];
			dns_qname(pl, pln, name, sizeof name);
			if (dp == 53)
				log_line("%s DNS 問い %s (%s:%u → %s:53)", dir, name, src, sp, dst);
			else
				log_line("%s DNS 答え %s rcode %u 答え %u 個", dir, name, pl[3] & 15, be16(pl + 6));
			return;
		}
		if (log_mode == 2)
			log_line("%s UDP %s:%u → %s:%u %zu バイト", dir, src, sp, dst, dp, pln);
		return;
	}
	if (proto == 6 && l4len >= 20) {
		uint8_t fl = l4[13];
		int syn = (fl & 0x02) && !(fl & 0x10), rst = fl & 0x04;
		if (log_mode == 2 || (out && syn) || (!out && rst)) {
			log_line("%s TCP %s:%u → %s:%u%s%s%s%s", dir, src, be16(l4), dst, be16(l4 + 2), fl & 0x02 ? " SYN" : "",
				 fl & 0x10 ? " ACK" : "", fl & 0x01 ? " FIN" : "", rst ? " RST" : "");
		}
		return;
	}
	if (proto == 1 && l4len >= 8) {
		static int nicmp;
		if (log_mode == 2 || nicmp++ < 8)
			log_line("%s ICMP type %u code %u %s → %s", dir, l4[0], l4[1], src, dst);
		return;
	}
	if (log_mode == 2)
		log_line("%s IPv4 proto %u %s → %s", dir, proto, src, dst);
}

static struct pushbrake brake;
static int brake_on; /* YDK_NET_PUSH_BRAKE=1 (main.c が --a64 の時に入れる) */

static void net_summary(void)
{
	if (enabled && brake_on)
		log_line("push の sandbox: 「無い」と答えた DNS %llu 個、出さなかったフレーム %llu 個 (番地 %u 個)", (unsigned long long)brake.dns,
			 (unsigned long long)brake.sandbox, brake.nip);
	if (enabled && brake.dropped)
		log_line("push サーバーへのつなぎ直しが多すぎるので、外へ出さなかった SYN %llu 個 (pushbrake.h)", (unsigned long long)brake.dropped);
	if (enabled)
		log_line("送った %lld フレーム、受けた %lld フレーム (%.1f MB)、落とした (送る輪 %ld、受ける輪 %ld)", (long long)n_tx,
			 (long long)n_rx, (double)rx_bytes / 1e6, (long)tx_dropped, (long)rx_dropped);
}

#ifndef YDK_HAVE_SLIRP
int hostnet_start(void (*wake)(void))
{
	(void)wake;
	if (requested)
		log_line("この ydkd-xnu は libslirp の見出しの無い所で作ったので、ネットワークは無い");
	return 0;
}
#else
/* --- libslirp (DLL から引く) ------------------------------------------------------------------- */
static struct {
	__typeof__(slirp_new) *new_;
	__typeof__(slirp_input) *input;
	__typeof__(slirp_pollfds_fill_socket) *fill;
	__typeof__(slirp_pollfds_poll) *poll;
	__typeof__(slirp_handle_timer) *handle_timer;
	__typeof__(slirp_version_string) *version;
} sl;
static Slirp *slirp;
static void (*wake_cpu)(void);

static int64_t now_ns(void)
{
	static LARGE_INTEGER f;
	LARGE_INTEGER t;
	if (!f.QuadPart)
		QueryPerformanceFrequency(&f);
	QueryPerformanceCounter(&t);
	return (int64_t)((double)t.QuadPart * 1e9 / (double)f.QuadPart);
}

static slirp_ssize_t cb_send_packet(const void *buf, size_t len, void *opaque)
{
	(void)opaque;
	log_frame(0, buf, len);
	if (len > YDK_NET_FRAME_MAX) {
		InterlockedIncrement(&rx_dropped);
		return (slirp_ssize_t)len;
	}
	if (rx_limit && rx_bytes + (long long)len > rx_limit) {
		if (!rx_limit_hit) {
			rx_limit_hit = 1;
			log_line("ゲストへ渡した量が YDK_NET_RX_LIMIT_MB (%lld MB) に達したので、ここからゲストへのフレームを落とす",
				 rx_limit / 1000000);
		}
		InterlockedIncrement(&rx_dropped);
		return (slirp_ssize_t)len;
	}
	if ((rx_bytes + (long long)len) / 10000000 != rx_bytes / 10000000)
		log_line("ゲストへ渡した量: %lld MB", (rx_bytes + (long long)len) / 1000000);
	rx_bytes += (long long)len;
	uint32_t h = rx_head;
	if (h - __atomic_load_n(&rx_tail, __ATOMIC_ACQUIRE) >= RX_SLOTS) {
		/* ゲストが受け取っていない。落とす (TCP が後で送り直す) */
		if (InterlockedIncrement(&rx_dropped) == 1)
			log_line("ゲストへのフレームが溜まりすぎたので落とす");
		return (slirp_ssize_t)len;
	}
	struct frame *f = &rx_ring[h % RX_SLOTS];
	memcpy(f->data, buf, len);
	f->len = (uint32_t)len;
	__atomic_store_n(&rx_head, h + 1, __ATOMIC_RELEASE);
	n_rx++;
	__atomic_fetch_add(&mailbox, 1, __ATOMIC_SEQ_CST);
	if (wake_cpu)
		wake_cpu();
	return (slirp_ssize_t)len;
}

static void cb_guest_error(const char *msg, void *opaque)
{
	(void)opaque;
	log_line("libslirp: ゲストの誤り: %s", msg);
}

static int64_t cb_clock_get_ns(void *opaque)
{
	(void)opaque;
	return now_ns();
}

/* libslirp のタイマー (IPv6 の RA だけ。IPv6 は切っているので、ふつうは使われない) */
#define NTIMERS 8
static struct ytimer {
	int used;
	SlirpTimerId id;
	void *cb_opaque;
	int64_t expire_ms; /* -1 は止めている */
} timers[NTIMERS];

static void *cb_timer_new_opaque(SlirpTimerId id, void *cb_opaque, void *opaque)
{
	(void)opaque;
	for (int i = 0; i < NTIMERS; i++) {
		if (!timers[i].used) {
			timers[i] = (struct ytimer){1, id, cb_opaque, -1};
			return &timers[i];
		}
	}
	log_line("libslirp のタイマーが足りない");
	return NULL;
}

static void cb_timer_free(void *timer, void *opaque)
{
	(void)opaque;
	if (timer)
		((struct ytimer *)timer)->used = 0;
}

static void cb_timer_mod(void *timer, int64_t expire_ms, void *opaque)
{
	(void)opaque;
	if (timer)
		((struct ytimer *)timer)->expire_ms = expire_ms;
}

static void cb_register_poll_socket(slirp_os_socket s, void *opaque)
{
	(void)s;
	(void)opaque;
}

static void cb_notify(void *opaque)
{
	(void)opaque;
	wake_loop();
}

/* WSAPoll の並び (受け持ちのスレッドだけが使う)。0 番は起こすための socket */
static WSAPOLLFD *pfds;
static int npfds, cappfds;

static int cb_add_poll(slirp_os_socket fd, int events, void *opaque)
{
	(void)opaque;
	if (npfds == cappfds) {
		int nc = cappfds ? cappfds * 2 : 64;
		WSAPOLLFD *p = realloc(pfds, (size_t)nc * sizeof *p);
		if (!p)
			return -1;
		pfds = p;
		cappfds = nc;
	}
	/* WSAPoll は POLLPRI を受けない (WSAEINVAL)。帯域外のデータは POLLRDBAND で見る */
	SHORT ev = 0;
	if (events & SLIRP_POLL_IN)
		ev |= POLLRDNORM;
	if (events & SLIRP_POLL_PRI)
		ev |= POLLRDBAND;
	if (events & SLIRP_POLL_OUT)
		ev |= POLLWRNORM;
	pfds[npfds] = (WSAPOLLFD){.fd = fd, .events = ev, .revents = 0};
	return npfds++;
}

static int cb_get_revents(int idx, void *opaque)
{
	(void)opaque;
	if (idx < 0 || idx >= npfds)
		return 0;
	SHORT r = pfds[idx].revents;
	int ev = 0;
	if (r & POLLRDNORM)
		ev |= SLIRP_POLL_IN;
	if (r & POLLRDBAND)
		ev |= SLIRP_POLL_PRI;
	if (r & POLLWRNORM)
		ev |= SLIRP_POLL_OUT;
	if (r & (POLLERR | POLLNVAL))
		ev |= SLIRP_POLL_ERR;
	if (r & POLLHUP)
		ev |= SLIRP_POLL_HUP;
	return ev;
}

static int pop_tx(struct frame *out)
{
	int got = 0;
	EnterCriticalSection(&tx_cs);
	if (tx_tail != tx_head) {
		struct frame *f = &tx_ring[tx_tail % TX_SLOTS];
		out->len = f->len;
		memcpy(out->data, f->data, f->len);
		tx_tail++;
		got = 1;
	}
	LeaveCriticalSection(&tx_cs);
	return got;
}

static int tx_pending(void)
{
	EnterCriticalSection(&tx_cs);
	int p = tx_tail != tx_head;
	LeaveCriticalSection(&tx_cs);
	return p;
}

static DWORD WINAPI net_thread(void *arg)
{
	(void)arg;
	static struct frame f;
	int poll_errors = 0;
	for (;;) {
		while (pop_tx(&f)) {
			n_tx++;
			if (brake_on && pb_dns_block(&brake, f.data, f.len)) {
				if (brake.dns == 1)
					log_line("push の sandbox サーバーの名前は、外へ聞かずに「無い」と答える (YDK_NET_PUSH_BRAKE=0 で切る)");
				cb_send_packet(f.data, f.len, NULL);
				continue;
			}
			if (brake_on && pb_sandbox(&brake, f.data, f.len)) {
				if (brake.sandbox == 1)
					log_line("push の sandbox サーバーに DNS を通らずにつないだ: この番地へは、もう出さない");
				continue;
			}
			if (brake_on && !pb_allow(&brake, f.data, f.len, now_ns() / 1000000)) {
				if (brake.dropped == 1)
					log_line("push サーバーへのつなぎ直しが多すぎる: ここから 1 分に 1 回だけ通す (YDK_NET_PUSH_BRAKE=0 で切る)");
				continue;
			}
			log_frame(1, f.data, f.len);
			sl.input(slirp, f.data, (int)f.len);
		}
		npfds = 0;
		cb_add_poll(wake_sock, SLIRP_POLL_IN, NULL);
		uint32_t timeout = 1000; /* ms。libslirp が TCP のタイマーなどで縮める */
		sl.fill(slirp, &timeout, cb_add_poll, NULL);
		int64_t now_ms = now_ns() / 1000000;
		for (int i = 0; i < NTIMERS; i++) {
			if (timers[i].used && timers[i].expire_ms >= 0) {
				int64_t d = timers[i].expire_ms - now_ms;
				if (d < (int64_t)timeout)
					timeout = d < 0 ? 0 : (uint32_t)d;
			}
		}
		InterlockedExchange(&loop_sleeping, 1);
		if (tx_pending())
			timeout = 0;
		int r = WSAPoll(pfds, (ULONG)npfds, (INT)timeout);
		InterlockedExchange(&loop_sleeping, 0);
		if (r < 0) {
			if (poll_errors++ < 4)
				log_line("WSAPoll が失敗 (%d)", WSAGetLastError());
			Sleep(10);
		}
		if (r > 0 && (pfds[0].revents & POLLRDNORM)) {
			char b[64];
			while (recv(wake_sock, b, sizeof b, 0) > 0) {
			}
		}
		sl.poll(slirp, r < 0, cb_get_revents, NULL);
		now_ms = now_ns() / 1000000;
		for (int i = 0; i < NTIMERS; i++) {
			if (timers[i].used && timers[i].expire_ms >= 0 && timers[i].expire_ms <= now_ms) {
				timers[i].expire_ms = -1;
				sl.handle_timer(slirp, timers[i].id, timers[i].cb_opaque);
			}
		}
	}
	return 0;
}

/* 起こすための socket: ループバックの UDP を自分自身につなぐ (送ると WSAPoll が戻る) */
static SOCKET make_wake_socket(void)
{
	SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
	if (s == INVALID_SOCKET)
		return s;
	struct sockaddr_in a = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
	int alen = sizeof a;
	u_long nb = 1;
	if (bind(s, (struct sockaddr *)&a, sizeof a) != 0 || getsockname(s, (struct sockaddr *)&a, &alen) != 0 ||
	    connect(s, (struct sockaddr *)&a, sizeof a) != 0 || ioctlsocket(s, FIONBIO, &nb) != 0) {
		closesocket(s);
		return INVALID_SOCKET;
	}
	return s;
}

/* libslirp-0.dll を ydkd-xnu.exe の横 (か YDK_SLIRP_DIR) から読む。依存の DLL も同じ所から */
static HMODULE load_slirp(char *where, size_t wn)
{
	char dirs[2][MAX_PATH - 32];
	int nd = 0;
	const char *env = getenv("YDK_SLIRP_DIR");
	if (env && *env)
		snprintf(dirs[nd++], sizeof dirs[0], "%s", env);
	DWORD n = GetModuleFileNameA(NULL, dirs[nd], sizeof dirs[0]);
	if (n > 0 && n < sizeof dirs[0]) {
		char *s = strrchr(dirs[nd], '\\');
		if (s) {
			*s = 0;
			nd++;
		}
	}
	for (int i = 0; i < nd; i++) {
		char p[2 * MAX_PATH];
		snprintf(p, sizeof p, "%s\\libslirp-0.dll", dirs[i]);
		if (GetFileAttributesA(p) == INVALID_FILE_ATTRIBUTES)
			continue;
		HMODULE h = LoadLibraryExA(p, NULL, LOAD_WITH_ALTERED_SEARCH_PATH);
		snprintf(where, wn, "%s", p);
		if (h)
			return h;
		log_line("%s を読めない (エラー %lu。glib などの依存の DLL が同じ所にあるか)", p, GetLastError());
	}
	return NULL;
}

int hostnet_start(void (*wake)(void))
{
	if (!requested)
		return 0;
	const char *lm = getenv("YDK_NET_LOG");
	if (lm && *lm)
		log_mode = atoi(lm) == 1 ? 2 : atoi(lm) == 0 ? 0 : 1;
	const char *pb = getenv("YDK_NET_PUSH_BRAKE");
	brake_on = pb && *pb && *pb != '0';
	const char *rl = getenv("YDK_NET_RX_LIMIT_MB");
	if (rl && *rl) {
		rx_limit = atoll(rl) * 1000000;
		log_line("ゲストへ渡す量の上限: %lld MB (YDK_NET_RX_LIMIT_MB)", rx_limit / 1000000);
	}
	char where[2 * MAX_PATH] = "";
	HMODULE h = load_slirp(where, sizeof where);
	if (!h) {
		if (!where[0])
			log_line("libslirp-0.dll が見つからない (ydkd-xnu.exe の横に置くか YDK_SLIRP_DIR で指す)。ネットワーク無しで続ける");
		else
			log_line("libslirp-0.dll を読めないので、ネットワーク無しで続ける");
		return 0;
	}
	sl.new_ = (__typeof__(sl.new_))(void *)GetProcAddress(h, "slirp_new");
	sl.input = (__typeof__(sl.input))(void *)GetProcAddress(h, "slirp_input");
	sl.fill = (__typeof__(sl.fill))(void *)GetProcAddress(h, "slirp_pollfds_fill_socket");
	sl.poll = (__typeof__(sl.poll))(void *)GetProcAddress(h, "slirp_pollfds_poll");
	sl.handle_timer = (__typeof__(sl.handle_timer))(void *)GetProcAddress(h, "slirp_handle_timer");
	sl.version = (__typeof__(sl.version))(void *)GetProcAddress(h, "slirp_version_string");
	if (!sl.new_ || !sl.input || !sl.fill || !sl.poll || !sl.handle_timer || !sl.version) {
		log_line("%s に要る関数が無い (libslirp 4.8 以降が要る)。ネットワーク無しで続ける", where);
		return 0;
	}
	WSADATA wd;
	if (WSAStartup(MAKEWORD(2, 2), &wd) != 0) {
		log_line("WSAStartup が失敗。ネットワーク無しで続ける");
		return 0;
	}
	wake_sock = make_wake_socket();
	rx_ring = calloc(RX_SLOTS, sizeof *rx_ring);
	tx_ring = calloc(TX_SLOTS, sizeof *tx_ring);
	if (wake_sock == INVALID_SOCKET || !rx_ring || !tx_ring) {
		log_line("準備に失敗 (socket %d)。ネットワーク無しで続ける", WSAGetLastError());
		return 0;
	}
	InitializeCriticalSection(&tx_cs);
	static SlirpConfig cfg;
	static SlirpCb cb;
	cfg.version = 6; /* register_poll_socket (SOCKET の版) を使う */
	cfg.in_enabled = true;
	inet_pton(AF_INET, "10.0.2.0", &cfg.vnetwork);
	inet_pton(AF_INET, "255.255.255.0", &cfg.vnetmask);
	inet_pton(AF_INET, "10.0.2.2", &cfg.vhost);
	inet_pton(AF_INET, "10.0.2.15", &cfg.vdhcp_start);
	inet_pton(AF_INET, "10.0.2.3", &cfg.vnameserver);
	cfg.in6_enabled = false;
	cfg.if_mtu = 1500;
	cfg.if_mru = 1500;
	/* ゲストからホストの 127.0.0.1 のサービスには届かない (最小権限) */
	cfg.disable_host_loopback = true;
	cb.send_packet = cb_send_packet;
	cb.guest_error = cb_guest_error;
	cb.clock_get_ns = cb_clock_get_ns;
	cb.timer_free = cb_timer_free;
	cb.timer_mod = cb_timer_mod;
	cb.notify = cb_notify;
	cb.timer_new_opaque = cb_timer_new_opaque;
	cb.register_poll_socket = cb_register_poll_socket;
	cb.unregister_poll_socket = cb_register_poll_socket;
	slirp = sl.new_(&cfg, &cb, NULL);
	if (!slirp) {
		log_line("slirp_new が失敗。ネットワーク無しで続ける");
		return 0;
	}
	wake_cpu = wake;
	enabled = 1;
	HANDLE t = CreateThread(NULL, 1u << 20, net_thread, NULL, 0, NULL);
	if (!t) {
		enabled = 0;
		log_line("受け持ちのスレッドを作れない。ネットワーク無しで続ける");
		return 0;
	}
	CloseHandle(t);
	atexit(net_summary);
	log_line("libslirp %s (%s)。ゲスト 10.0.2.15 (DHCP)、ゲートウェイ 10.0.2.2、DNS 10.0.2.3、MAC "
		 "%02x:%02x:%02x:%02x:%02x:%02x",
		 sl.version(), where, guest_mac[0], guest_mac[1], guest_mac[2], guest_mac[3], guest_mac[4], guest_mac[5]);
	return 1;
}
#endif
