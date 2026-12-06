/*
 * SPDX-License-Identifier: MIT
 *
 * 入力 (ydkd-xnu の --fb のウィンドウのキーボードとマウス。host ops 版 19 の input_*)。
 *
 * 本物の Mac では USB のキーボードとマウスが HID の report を送り、IOHIDFamily がそれを読む。ここでは:
 * - ウィンドウの手続き (hostfb.c、ウィンドウのスレッド) が Windows のキーとマウスの知らせを受け、キーは走査コード
 *   (lParam の 16〜24 ビット。配列に依らない、キーの物理的な位置) から USB HID のキーボードのページ (0x07) の usage
 *   にし、マウスはクライアントの中の位置を framebuffer に合わせた絶対の位置 (0〜YDK_INPUT_ABS_MAX) にする
 *   (macOS のカーソルが Windows のカーソルとぴったり重なるように、相対ではなくタブレットの形)
 * - 1 つずつ溜め (書くのはウィンドウのスレッドだけ、読むのはカーネルの入力の kext のスレッドだけの輪)、mailbox の数を
 *   増やして CPU 0 を起こす。カーネルの側は src/xnu-arch/input_ydk.c と src/kexts/ydkhid
 * - 試験 (YDK_INPUT_TEST、YDK_INPUT_FILE): 上と同じ輪に、ウィンドウのスレッドから直に溜める
 */
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include "hostinput.h"
#include "hostfb.h"
#include "uproc.h"
#include "hostfs.h"
#include "perf.h"
#include "elog.h"

static void log_line(const char *fmt, ...) __attribute__((format(gnu_printf, 1, 2)));
static void log_line(const char *fmt, ...)
{
	char buf[512];
	va_list ap;
	va_start(ap, fmt);
	int n = vsnprintf(buf, sizeof buf - 1, fmt, ap);
	va_end(ap);
	if (n < 0)
		return;
	if (n > (int)sizeof buf - 2)
		n = (int)sizeof buf - 2;
	buf[n++] = '\n';
	eprintf("ydkd-xnu: %.*s", n, buf); /* 頭と本文を 1 回で */
}

#define RING 1024
static struct ydk_input_event ring[RING];
static volatile uint32_t r_head; /* 書く側 (ウィンドウのスレッド) だけが進める */
static volatile uint32_t r_tail; /* 読む側 (カーネルのスレッド) だけが進める */
static volatile int32_t mailbox;
static void (*wake_cpu)(void);
static uint32_t dropped;

/* 押しているキー (HID の usage ごと。重ねて押した知らせ (自動の繰り返し) を落とし、フォーカスを失ったら全部離す) */
static uint8_t key_down[256];
/* マウスの今の状態 */
static uint32_t cur_buttons, cur_x, cur_y;
static int have_pos;
static int wheel_acc, hwheel_acc;

#define TEST_TIMER 0x7d01
#define FILE_TIMER 0x7d02

void hostinput_init(void (*wake)(void))
{
	wake_cpu = wake;
}

volatile int32_t *hostinput_mailbox(void)
{
	return &mailbox;
}

static uint64_t now_ns(void)
{
	LARGE_INTEGER f, t;
	QueryPerformanceFrequency(&f);
	QueryPerformanceCounter(&t);
	return (uint64_t)((double)t.QuadPart * 1e9 / (double)f.QuadPart);
}

/* 書く側は窓のスレッドと、Reims の窓のスレッド (YDK_GPU_WINDOW=1) の 2 本になりうるので錠で 1 本ずつにする */
static SRWLOCK push_lock = SRWLOCK_INIT;

static void push(const struct ydk_input_event *ev)
{
	AcquireSRWLockExclusive(&push_lock);
	uint32_t h = r_head;
	if (h - __atomic_load_n(&r_tail, __ATOMIC_ACQUIRE) >= RING) {
		/* カーネルが受け取っていない (止まっている、まだ kext が無い)。古いものを残し、新しいものを捨てる */
		if (dropped++ == 0)
			log_line("入力: 溜まりすぎたので捨てる (カーネルが受け取っていない)");
		ReleaseSRWLockExclusive(&push_lock);
		return;
	}
	ring[h % RING] = *ev;
	ring[h % RING].time = now_ns();
	__atomic_store_n(&r_head, h + 1, __ATOMIC_RELEASE);
	ReleaseSRWLockExclusive(&push_lock);
	__atomic_fetch_add(&mailbox, 1, __ATOMIC_SEQ_CST);
	if (wake_cpu)
		wake_cpu();
}

/* カーネルのスレッド (入力の kext) から直に呼ばれる。ev はホストの番地 (窓の形のポインタ) */
/* 入力がホストで起きてからカーネルが受け取るまで (hostinput_poll) の度数。キーとポインタ別、ms の上限ごと */
static const double dl_edge[] = {0.5, 1, 2, 5, 10, 20, 50, 100, 1e30};
#define NDL (sizeof dl_edge / sizeof dl_edge[0])
static uint64_t dl_hist[2][NDL], dl_n[2];
static double dl_max[2];

int32_t YDK_SYSV hostinput_poll(struct ydk_input_event *ev)
{
	uint32_t t = r_tail;
	if (t == __atomic_load_n(&r_head, __ATOMIC_ACQUIRE))
		return 0;
	*ev = ring[t % RING];
	__atomic_store_n(&r_tail, t + 1, __ATOMIC_RELEASE);
	/* 受け取るのはカーネルの 1 本のスレッドなので、数えは錠なしでよい */
	double ms = (double)(now_ns() - ev->time) / 1e6;
	int k = ev->kind == YDK_INPUT_KEY ? 0 : 1;
	size_t b = 0;
	while (b + 1 < NDL && ms > dl_edge[b])
		b++;
	dl_hist[k][b]++;
	dl_n[k]++;
	if (ms > dl_max[k])
		dl_max[k] = ms;
	return 1;
}

/* 終わり (main.c の host_exit): 届くまでの度数 */
void hostinput_report(void)
{
	for (int k = 0; k < 2; k++) {
		if (!dl_n[k])
			continue;
		char line[512];
		int n = snprintf(line, sizeof line, "ydkd-xnu: 入力: %s がカーネルに届くまで %llu 回、最長 %.1f ms、度数 (ms 以下):",
				 k ? "ポインタ" : "キー", (unsigned long long)dl_n[k], dl_max[k]);
		for (size_t b = 0; b < NDL; b++) {
			if (b + 1 < NDL)
				n += snprintf(line + n, sizeof line - (size_t)n, " %g:%llu", dl_edge[b], (unsigned long long)dl_hist[k][b]);
			else
				n += snprintf(line + n, sizeof line - (size_t)n, " それ以上:%llu", (unsigned long long)dl_hist[k][b]);
		}
		log_line("%s", line + strlen("ydkd-xnu: "));
	}
}

/*
 * 走査コード (set 1。lParam の 16〜23 ビット、24 ビットが E0 の拡張) → USB HID のキーボードのページの usage。
 * 0 は扱わない。日本語のキーボードのキーは、Apple の JIS キーボードと同じ usage にする (英数 = LANG2、かな = LANG1、
 * ¥ = International3、ろ (_) = International1)
 */
static const uint8_t sc_plain[0x80] = {
	[0x01] = 0x29, /* Esc */
	[0x02] = 0x1e, [0x03] = 0x1f, [0x04] = 0x20, [0x05] = 0x21, [0x06] = 0x22, /* 1〜5 */
	[0x07] = 0x23, [0x08] = 0x24, [0x09] = 0x25, [0x0a] = 0x26, [0x0b] = 0x27, /* 6〜0 */
	[0x0c] = 0x2d, [0x0d] = 0x2e, [0x0e] = 0x2a, [0x0f] = 0x2b,                /* - = BS Tab */
	[0x10] = 0x14, [0x11] = 0x1a, [0x12] = 0x08, [0x13] = 0x15, [0x14] = 0x17, /* Q W E R T */
	[0x15] = 0x1c, [0x16] = 0x18, [0x17] = 0x0c, [0x18] = 0x12, [0x19] = 0x13, /* Y U I O P */
	[0x1a] = 0x2f, [0x1b] = 0x30, [0x1c] = 0x28, [0x1d] = 0xe0,                /* [ ] Enter 左 Ctrl */
	[0x1e] = 0x04, [0x1f] = 0x16, [0x20] = 0x07, [0x21] = 0x09, [0x22] = 0x0a, /* A S D F G */
	[0x23] = 0x0b, [0x24] = 0x0d, [0x25] = 0x0e, [0x26] = 0x0f,                /* H J K L */
	[0x27] = 0x33, [0x28] = 0x34, [0x29] = 0x35, [0x2a] = 0xe1, [0x2b] = 0x31, /* ; ' ` 左 Shift \ */
	[0x2c] = 0x1d, [0x2d] = 0x1b, [0x2e] = 0x06, [0x2f] = 0x19, [0x30] = 0x05, /* Z X C V B */
	[0x31] = 0x11, [0x32] = 0x10, [0x33] = 0x36, [0x34] = 0x37, [0x35] = 0x38, /* N M , . / */
	[0x36] = 0xe5, [0x37] = 0x55, [0x38] = 0xe2, [0x39] = 0x2c, [0x3a] = 0x39, /* 右 Shift、KP *、左 Alt、Space、Caps */
	[0x3b] = 0x3a, [0x3c] = 0x3b, [0x3d] = 0x3c, [0x3e] = 0x3d, [0x3f] = 0x3e, /* F1〜F5 */
	[0x40] = 0x3f, [0x41] = 0x40, [0x42] = 0x41, [0x43] = 0x42, [0x44] = 0x43, /* F6〜F10 */
	[0x45] = 0x53, [0x46] = 0x47,                                              /* Num Lock、Scroll Lock */
	[0x47] = 0x5f, [0x48] = 0x60, [0x49] = 0x61, [0x4a] = 0x56,                /* KP 7 8 9 - */
	[0x4b] = 0x5c, [0x4c] = 0x5d, [0x4d] = 0x5e, [0x4e] = 0x57,                /* KP 4 5 6 + */
	[0x4f] = 0x59, [0x50] = 0x5a, [0x51] = 0x5b, [0x52] = 0x62, [0x53] = 0x63, /* KP 1 2 3 0 . */
	[0x54] = 0x46, [0x56] = 0x64, [0x57] = 0x44, [0x58] = 0x45, [0x59] = 0x67, /* SysRq、非 US の \、F11、F12、KP = */
	[0x64] = 0x68, [0x65] = 0x69, [0x66] = 0x6a, [0x67] = 0x6b, [0x68] = 0x6c, /* F13〜F17 */
	[0x69] = 0x6d, [0x6a] = 0x6e, [0x6b] = 0x6f, [0x6c] = 0x70, [0x6d] = 0x71, /* F18〜F22 */
	[0x6e] = 0x72, [0x76] = 0x73,                                              /* F23、F24 */
	[0x70] = 0x90, [0x73] = 0x87, [0x79] = 0x90, [0x7b] = 0x91, [0x7d] = 0x89, /* かな、ろ、変換、無変換、¥ */
	[0x7e] = 0x85,                                                             /* KP , */
};

static uint32_t scan_to_hid(uint32_t sc, int ext, WPARAM vk)
{
	if (vk == VK_PAUSE)
		return 0x48;
	if (vk == VK_NUMLOCK)
		return 0x53;
	if (!ext)
		return sc < 0x80 ? sc_plain[sc] : 0;
	switch (sc) {
	case 0x1c: return 0x58; /* KP Enter */
	case 0x1d: return 0xe4; /* 右 Ctrl */
	case 0x35: return 0x54; /* KP / */
	case 0x37: return 0x46; /* Print Screen */
	case 0x38: return 0xe6; /* 右 Alt */
	case 0x47: return 0x4a; /* Home */
	case 0x48: return 0x52; /* ↑ */
	case 0x49: return 0x4b; /* Page Up */
	case 0x4b: return 0x50; /* ← */
	case 0x4d: return 0x4f; /* → */
	case 0x4f: return 0x4d; /* End */
	case 0x50: return 0x51; /* ↓ */
	case 0x51: return 0x4e; /* Page Down */
	case 0x52: return 0x49; /* Insert */
	case 0x53: return 0x4c; /* Delete */
	case 0x5b: return 0xe3; /* 左 Windows (Command) */
	case 0x5c: return 0xe7; /* 右 Windows */
	case 0x5d: return 0x65; /* Application */
	case 0x5e: return 0x66; /* Power (ACPI の電源のキー。Mac の電源キーと同じく、修飾キーとでシステム終了) */
	case 0xf1: return 0x91; /* 한자 (LANG2) */
	case 0xf2: return 0x90; /* 한/영 (LANG1) */
	}
	return 0;
}

static void key_event(uint32_t usage, int down)
{
	if (!usage || usage > 0xff)
		return;
	if (down == key_down[usage])
		return; /* 自動の繰り返し (macOS が自分で繰り返す) か、二重の離す */
	key_down[usage] = (uint8_t)down;
	struct ydk_input_event ev = {.kind = YDK_INPUT_KEY, .usage = usage, .down = (uint32_t)down};
	push(&ev);
}

static void release_all(void)
{
	for (uint32_t u = 0; u < 256; u++)
		if (key_down[u])
			key_event(u, 0);
	if (cur_buttons) {
		cur_buttons = 0;
		struct ydk_input_event ev = {.kind = YDK_INPUT_POINTER, .x = cur_x, .y = cur_y};
		push(&ev);
	}
}

/* 入力からゲストのカーソルが動くまでの時間 (hostgpu.c の on_cursor_move が数える): まだ届いていない最初の動きの時刻 (QPC) */
volatile LONG64 hostinput_ptr_t;

static uint32_t last_px = UINT32_MAX, last_py = UINT32_MAX;

static void pointer_event(int wheel, int hwheel)
{
	/* 入力からゲストのカーソルが動くまでの時刻は、位置が変わった時だけ立てる (ボタンだけの知らせは次の動きまで残って長く見えた) */
	if (!wheel && !hwheel && (cur_x != last_px || cur_y != last_py)) {
		last_px = cur_x;
		last_py = cur_y;
		LARGE_INTEGER t;
		QueryPerformanceCounter(&t);
		InterlockedCompareExchange64(&hostinput_ptr_t, t.QuadPart, 0);
	}
	struct ydk_input_event ev = {
		.kind = YDK_INPUT_POINTER, .buttons = cur_buttons, .x = cur_x, .y = cur_y, .wheel = wheel, .hwheel = hwheel,
	};
	push(&ev);
}

/* クライアントの中の位置 → 絶対の位置 (framebuffer を伸ばして写しているので、クライアントの大きさで割る) */
static void set_pos(HWND hw, LPARAM lp)
{
	RECT rc;
	GetClientRect(hw, &rc);
	int x = (short)LOWORD(lp), y = (short)HIWORD(lp);
	int w = rc.right > 1 ? rc.right : 2, h = rc.bottom > 1 ? rc.bottom : 2;
	if (x < 0)
		x = 0;
	if (y < 0)
		y = 0;
	if (x > w - 1)
		x = w - 1;
	if (y > h - 1)
		y = h - 1;
	cur_x = (uint32_t)((uint64_t)x * YDK_INPUT_ABS_MAX / (uint32_t)(w - 1));
	cur_y = (uint32_t)((uint64_t)y * YDK_INPUT_ABS_MAX / (uint32_t)(h - 1));
	have_pos = 1;
}

static uint32_t buttons_of(WPARAM wp)
{
	uint32_t b = 0;
	if (wp & MK_LBUTTON)
		b |= 1;
	if (wp & MK_RBUTTON)
		b |= 2;
	if (wp & MK_MBUTTON)
		b |= 4;
	if (wp & MK_XBUTTON1)
		b |= 8;
	if (wp & MK_XBUTTON2)
		b |= 16;
	return b;
}

static void test_run(void);
static void file_poll(void);

int hostinput_message(HWND hw, UINT msg, WPARAM wp, LPARAM lp)
{
	switch (msg) {
	case WM_KEYDOWN:
	case WM_SYSKEYDOWN:
	case WM_KEYUP:
	case WM_SYSKEYUP: {
		int down = msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN;
		/* Alt+F4 は Windows に任せる (ウィンドウを隠す) */
		if (msg == WM_SYSKEYDOWN && wp == VK_F4)
			return 0;
		uint32_t usage = scan_to_hid((uint32_t)(lp >> 16) & 0xff, (int)(lp >> 24) & 1, wp);
		if (!down && usage && !key_down[usage]) {
			/*
			 * 押していないキーを離す知らせ: Print Screen は離す知らせだけが来るので押してから離す。ほかのキー (ウィンドウ
			 * の外で押し、押したままフォーカスが来たもの) は捨てる (押していないキーを打たない)
			 */
			if (usage != 0x46)
				return 1;
			key_event(usage, 1);
		}
		key_event(usage, down);
		return 1; /* WM_SYSKEY* も Windows に渡さない (Alt や F10 でメニューに入らない) */
	}
	case WM_KILLFOCUS:
		release_all();
		return 0;
	case WM_MOUSEMOVE: {
		uint32_t ox = cur_x, oy = cur_y, ob = cur_buttons;
		int had = have_pos;
		set_pos(hw, lp);
		cur_buttons = buttons_of(wp);
		if (!had || ox != cur_x || oy != cur_y || ob != cur_buttons)
			pointer_event(0, 0);
		return 1;
	}
	case WM_LBUTTONDOWN:
	case WM_RBUTTONDOWN:
	case WM_MBUTTONDOWN:
	case WM_XBUTTONDOWN:
	case WM_LBUTTONUP:
	case WM_RBUTTONUP:
	case WM_MBUTTONUP:
	case WM_XBUTTONUP:
		set_pos(hw, lp);
		cur_buttons = buttons_of(GET_KEYSTATE_WPARAM(wp));
		/* 押している間はウィンドウの外に出ても知らせが来るように */
		if (cur_buttons)
			SetCapture(hw);
		else
			ReleaseCapture();
		pointer_event(0, 0);
		if (msg == WM_LBUTTONDOWN || msg == WM_RBUTTONDOWN || msg == WM_MBUTTONDOWN || msg == WM_XBUTTONDOWN)
			SetFocus(hw);
		return msg == WM_XBUTTONDOWN || msg == WM_XBUTTONUP ? 0 : 1; /* X ボタンは TRUE を返す決まりなので DefWindowProc へ */
	case WM_MOUSEWHEEL:
	case WM_MOUSEHWHEEL: {
		/* lParam は画面の位置なので使わない。120 を 1 刻みにする (高分解能のホイールは溜めて) */
		int *acc = msg == WM_MOUSEWHEEL ? &wheel_acc : &hwheel_acc;
		*acc += GET_WHEEL_DELTA_WPARAM(wp);
		int n = *acc / WHEEL_DELTA;
		*acc -= n * WHEEL_DELTA;
		cur_buttons = buttons_of(GET_KEYSTATE_WPARAM(wp));
		if (n)
			msg == WM_MOUSEWHEEL ? pointer_event(n, 0) : pointer_event(0, n);
		return 1;
	}
	case WM_TIMER:
		if (wp == TEST_TIMER) {
			KillTimer(hw, TEST_TIMER);
			test_run();
			return 1;
		}
		if (wp == FILE_TIMER) {
			file_poll();
			return 1;
		}
		return 0;
	}
	return 0;
}

/*
 * 試験の入力: YDK_INPUT_TEST="秒;項目;項目..." (ウィンドウを出してから「秒」後に送る)。
 *   t文字列  打つ (US 配列の ASCII。「\n」は Enter)
 *   m X,Y    マウスを framebuffer の画素 (X,Y) に動かす
 *   c / r    左 / 右のクリック (押して 80 ms 後に離す。人の手のクリックに近く。前は 2 ms で離していた。12-05 に
 *            システム設定の extension の中の文字の欄が focus を取れない件の疑いで延ばしたが、それは直らなかった)
 *   w N      縦のホイールを N 刻み (上が正)
 *   d SC / u SC  走査コード (16 進。e05b のように e0 で始まれば拡張) のキーを押す / 離す (Command は e05b)
 *   U / P    テスト用のアカウントの名前 / パスワードを打つ (環境変数 YDK_INPUT_USER / YDK_INPUT_PASS。値は書かない)
 *   S        ゲストにシステム終了を頼む (Control + Option + Command + 電源)
 * 例:YDK_INPUT_TEST="25;techo HID-OK\n;m100,200;c;w-2"
 * YDK_INPUT_FILE=ファイル: ファイルに書き足された行 (同じ項目を ; で区切る) を、書かれた時に送る。画面を見ながら
 * 外から GUI を動かすため
 */
static char *test_script;
static const char *input_file;
static long long input_off;
static int mx, my;

void hostinput_test_start(HWND hw)
{
	input_file = getenv("YDK_INPUT_FILE");
	if (input_file && *input_file) {
		log_line("入力のファイル: %s", input_file);
		/* 20 ms おき (前は 500 ms: 台本が書いた Return が平均 0.25 秒遅れて届き、開く時間の測りに入っていた。decisions-2026-12-04.md) */
		SetTimer(hw, FILE_TIMER, 20, NULL);
	}
	const char *s = getenv("YDK_INPUT_TEST");
	if (!s || !*s)
		return;
	test_script = _strdup(s);
	unsigned sec = (unsigned)atoi(test_script);
	log_line("入力の試験: %u 秒後に「%s」", sec, test_script);
	SetTimer(hw, TEST_TIMER, sec * 1000u, NULL);
}

/* US 配列の ASCII → (走査コード、Shift) */
static int ascii_scan(char c, int *shift)
{
	static const char lower[] = "\0\0" "1234567890-=\0\0" "qwertyuiop[]\0\0" "asdfghjkl;'`\0\\" "zxcvbnm,./";
	static const char upper[] = "\0\0" "!@#$%^&*()_+\0\0" "QWERTYUIOP{}\0\0" "ASDFGHJKL:\"~\0|" "ZXCVBNM<>?";
	*shift = 0;
	if (c == ' ')
		return 0x39;
	if (c == '\n')
		return 0x1c;
	for (int i = 2; i < (int)sizeof lower - 1; i++) {
		if (lower[i] && lower[i] == c)
			return i;
		if (upper[i] && upper[i] == c) {
			*shift = 1;
			return i;
		}
	}
	return 0;
}

/*
 * 試験の入力はウィンドウの知らせを通さず、ここから直に溜める (ウィンドウが最小化されていてもクライアントの大きさに
 * よらず、フォーカスも取らない)。sc が 0xe0XX なら拡張のキー。速すぎると取りこぼすので 1 つごとに少し待つ
 */
static void test_key(int sc, int down)
{
	key_event(scan_to_hid((uint32_t)sc & 0xff, (sc & 0xff00) == 0xe000, 0), down);
	Sleep(2);
}

/* framebuffer の画素 (x, y) → 絶対の位置 */
static void test_pointer(int x, int y, uint32_t buttons)
{
	uint32_t fw = 0, fh = 0, rb;
	uint64_t pa;
	hostfb_info(&pa, &fw, &fh, &rb);
	x = x < 0 ? 0 : (fw && x > (int)fw - 1 ? (int)fw - 1 : x);
	y = y < 0 ? 0 : (fh && y > (int)fh - 1 ? (int)fh - 1 : y);
	cur_x = fw > 1 ? (uint32_t)((uint64_t)x * YDK_INPUT_ABS_MAX / (fw - 1)) : 0;
	cur_y = fh > 1 ? (uint32_t)((uint64_t)y * YDK_INPUT_ABS_MAX / (fh - 1)) : 0;
	cur_buttons = buttons;
	have_pos = 1;
	pointer_event(0, 0);
	Sleep(2);
}

/* 文字列を US 配列のキーで打つ (\n は Return) */
static void type_text(const char *s)
{
	for (const char *p = s; *p; p++) {
		char c = *p;
		if (c == '\\' && p[1] == 'n') {
			c = '\n';
			p++;
		}
		int shift, sc = ascii_scan(c, &shift);
		if (!sc)
			continue;
		if (shift)
			test_key(0x2a, 1);
		test_key(sc, 1);
		test_key(sc, 0);
		if (shift)
			test_key(0x2a, 0);
	}
}

/*
 * ゲストにシステム終了を頼む: Control + Option + Command + 電源 (Mac の「アプリを終わらせてシステム終了」。保存して
 * いない書類があればアプリが尋ねる)。窓を閉じる時 (hostfb.c) と、入力の項目 S から
 */
void hostinput_request_shutdown(void)
{
	log_line("ゲストにシステム終了を頼む (Control + Option + Command + 電源)");
	test_key(0x1d, 1);   /* 左 Control */
	test_key(0x38, 1);   /* 左 Alt (Option) */
	test_key(0xe05b, 1); /* 左 Windows (Command) */
	test_key(0xe05e, 1); /* 電源 */
	Sleep(150);
	test_key(0xe05e, 0);
	test_key(0xe05b, 0);
	test_key(0x38, 0);
	test_key(0x1d, 0);
}

static void run_items(char *items)
{
	char *save = NULL;
	for (char *item = strtok_s(items, ";", &save); item; item = strtok_s(NULL, ";", &save)) {
		switch (item[0]) {
		case 'S':
			hostinput_request_shutdown();
			break;
		case 't':
			type_text(item + 1);
			break;
		case 'U':
		case 'P': {
			/*
			 * テスト用のアカウントの名前 / パスワードを打つ。値は環境変数 YDK_INPUT_USER / YDK_INPUT_PASS (exp/stage3/after-g1.ps1
			 * がリポジトリの .env (git の外) から入れる)。input.txt にも記録にも値を書かずに済む
			 */
			const char *v = getenv(item[0] == 'U' ? "YDK_INPUT_USER" : "YDK_INPUT_PASS");
			if (v && *v)
				type_text(v);
			else
				log_line("入力のファイル: %c の値 (YDK_INPUT_%s) が無い", item[0], item[0] == 'U' ? "USER" : "PASS");
			break;
		}
		case 'd':
		case 'u':
			test_key((int)strtol(item + 1, NULL, 16), item[0] == 'd');
			break;
		case 'm':
			sscanf(item + 1, "%d,%d", &mx, &my);
			test_pointer(mx, my, 0);
			break;
		case 'c':
		case 'r': {
			uint32_t b = item[0] == 'c' ? 1 : 2;
			test_pointer(mx, my, b);
			Sleep(80);
			test_pointer(mx, my, 0);
			break;
		}
		case 'w':
			pointer_event(atoi(item + 1), 0);
			break;
		case 'W':
			/* 影の触った量を数える (YDK_DSCWS=1。uproc.c の uproc_dscws_scan)。続く文字は記録の名前 */
			uproc_dscws_scan(item[1] ? item + 1 : "W");
			break;
		case 'F':
			/* 共有キャッシュの中身をゲストに読ませる確かめの段 B (YDK_DSCFILL=check。dscfill.c) */
			dscfill_phase_b();
			break;
		case 'K':
			/* K<名前>: その名前の ydkproc の枠ごとの状態と、ユーザーの呼び出しの鎖 (uproc.c の uproc_chain_dump) */
			uproc_chain_dump(item + 1);
			break;
		case 'M':
			/* 区切りの印: 時刻、perf-snap (YDK_PERF)、Reims の数と前の印からの pacing の行 (main.c の perf_mark) */
			perf_mark(item[1] ? item + 1 : "M");
			break;
		case 'T': {
			/* T<ms>,<文字列>: 1 字ずつ <ms> 空けて打つ (人の速さで打つ試し。t は一度に打つ) */
			int ms = atoi(item + 1);
			const char *s = strchr(item, ',');
			char one[3] = {0};
			for (const char *p = s ? s + 1 : ""; *p; p++) {
				one[0] = *p;
				one[1] = 0;
				if (*p == '\\' && p[1] == 'n') {
					one[1] = 'n';
					one[2] = 0;
					p++;
				}
				type_text(one);
				Sleep((DWORD)(ms > 0 ? ms : 150));
			}
			break;
		}		case 'Q':
			/* メモリの影の試しの様子 (YDK_DSCFILL=sim。dscfill.c)。続く文字は記録の名前 */
			dscfill_status(item[1] ? item + 1 : "Q");
			break;
		}
	}
}

static void test_run(void)
{
	char *items = strchr(test_script, ';'); /* 最初は秒 */
	if (items)
		run_items(items + 1);
	log_line("入力の試験: 送った");
}

/* 書き足された行のうち、改行で終わったものだけを送る */
static void file_poll(void)
{
	FILE *f = fopen(input_file, "rb");
	if (!f)
		return;
	char line[4096];
	if (_fseeki64(f, input_off, SEEK_SET) == 0) {
		while (fgets(line, sizeof line, f)) {
			size_t n = strlen(line);
			if (n == 0 || line[n - 1] != '\n')
				break;
			input_off += (long long)n;
			line[--n] = 0;
			if (n && line[n - 1] == '\r')
				line[--n] = 0;
			/* 打つ文字 (t の項目) は記録に写さない (ログインのパスワードを打つことがある)。文字数だけ */
			char shown[512];
			size_t o = 0;
			for (const char *p = line; *p && o + 24 < sizeof shown;) {
				const char *e = strchr(p, ';');
				size_t len = e ? (size_t)(e - p) : strlen(p);
				if (o)
					shown[o++] = ';';
				if (*p == 't')
					o += (size_t)snprintf(shown + o, sizeof shown - o, "t<%zu 文字>", len - 1);
				else
					o += (size_t)snprintf(shown + o, sizeof shown - o, "%.*s", (int)(len < 40 ? len : 40), p);
				p += len + (e ? 1 : 0);
			}
			shown[o < sizeof shown ? o : sizeof shown - 1] = 0;
			log_line("入力のファイル: 「%s」", shown);
			run_items(line);
		}
	}
	fclose(f);
}
/*
 * ---- Reims の DLL の窓 (YDK_GPU_WINDOW=1。hostgpu.c) からの入力。Reims の UI のスレッドから呼ばれ、待たない ----
 * ポインタはゲストの画素 (今のモード width x height) の絶対の位置。今の窓と同じ絶対の範囲 (YDK_INPUT_ABS_MAX) にする
 */
static volatile LONG ext_x, ext_y, ext_buttons;

void hostinput_ext_pointer(uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t buttons)
{
	uint32_t ax = w > 1 ? (uint32_t)((uint64_t)x * YDK_INPUT_ABS_MAX / (w - 1)) : 0;
	uint32_t ay = h > 1 ? (uint32_t)((uint64_t)y * YDK_INPUT_ABS_MAX / (h - 1)) : 0;
	int moved = (LONG)ax != ext_x || (LONG)ay != ext_y;
	ext_x = (LONG)ax;
	ext_y = (LONG)ay;
	ext_buttons = (LONG)buttons;
	if (moved) {
		LARGE_INTEGER t;
		QueryPerformanceCounter(&t);
		InterlockedCompareExchange64(&hostinput_ptr_t, t.QuadPart, 0);
	}
	struct ydk_input_event ev = {.kind = YDK_INPUT_POINTER, .buttons = buttons, .x = ax, .y = ay};
	push(&ev);
}

void hostinput_ext_wheel(int dy, int dx)
{
	if (!dy && !dx)
		return;
	struct ydk_input_event ev = {.kind = YDK_INPUT_POINTER, .buttons = (uint32_t)ext_buttons, .x = (uint32_t)ext_x,
		.y = (uint32_t)ext_y, .wheel = dy, .hwheel = -dx}; /* Reims の dx は左が正、ここは右が正 (WM_MOUSEHWHEEL と同じ) */
	push(&ev);
}

/*
 * キーは SDL の位置のまま (USB HID の usage) 来る。日本語のキーボードのキーは今の窓 (sc_plain) と同じ usage に直す:
 * カタカナひらがな (International2) と変換 (International4) は かな (LANG1)、無変換 (International5) は 英数 (LANG2)
 */
static volatile uint8_t ext_down[256];

void hostinput_ext_key(uint32_t usage, int down)
{
	switch (usage) {
	case 0x88: usage = 0x90; break;
	case 0x8a: usage = 0x90; break;
	case 0x8b: usage = 0x91; break;
	}
	if (!usage || usage > 0xff)
		return;
	if (!!down == ext_down[usage])
		return;
	ext_down[usage] = (uint8_t)!!down;
	struct ydk_input_event ev = {.kind = YDK_INPUT_KEY, .usage = usage, .down = (uint32_t)!!down};
	push(&ev);
}
/*
 * ---- YDK_GPU_WINDOW_CAPTURE=0 (Reims の窓が入力を捕まえない形、hostgpu.c) の Win キー ----
 * Reims の窓は捕まえないとマウスを窓の外へ自由に出せる (Windows に返す) が、キーボードも捕まえないので Win キー (Mac の ⌘)
 * を Windows に取られる (⌘C が Windows のショートカットになる)。低いレベルのキーボードのフックで、このプロセスの窓が前に
 * ある時だけ Win キーを Windows に渡さず、ゲストに ⌘ (左 Win → 左 ⌘、右 Win → 右 ⌘) として送る。離す時は、前にある窓に
 * かかわらず、ゲストで押したままなら送る (押したまま別の窓に移っても ⌘ が残らないように)。ほかのキーは Reims の窓のまま
 */
static HHOOK win_hook;
static DWORD self_pid;

static int ours_in_front(void)
{
	HWND f = GetForegroundWindow();
	DWORD pid = 0;
	if (f)
		GetWindowThreadProcessId(f, &pid);
	return pid && pid == self_pid;
}

static LRESULT CALLBACK win_key_proc(int code, WPARAM wp, LPARAM lp)
{
	if (code == HC_ACTION) {
		const KBDLLHOOKSTRUCT *k = (const KBDLLHOOKSTRUCT *)lp;
		if ((k->vkCode == VK_LWIN || k->vkCode == VK_RWIN) && !(k->flags & LLKHF_INJECTED)) {
			uint32_t usage = k->vkCode == VK_LWIN ? 0xe3 : 0xe7;
			int down = !(k->flags & LLKHF_UP);
			if (down && ours_in_front()) {
				hostinput_ext_key(usage, 1);
				return 1; /* Windows (スタートメニュー、Win のショートカット) に渡さない */
			}
			if (!down && ext_down[usage]) {
				hostinput_ext_key(usage, 0);
				if (ours_in_front())
					return 1;
			}
		}
	}
	return CallNextHookEx(win_hook, code, wp, lp);
}

static DWORD WINAPI win_hook_thread(LPVOID arg)
{
	(void)arg;
	self_pid = GetCurrentProcessId();
	win_hook = SetWindowsHookExA(WH_KEYBOARD_LL, win_key_proc, GetModuleHandleA(NULL), 0);
	if (!win_hook) {
		log_line("入力: Win キーのフックを付けられない (err=%lu)。⌘ は Windows に取られる", GetLastError());
		return 1;
	}
	/* 低いレベルのフックは、付けたスレッドのメッセージの輪で呼ばれる */
	MSG m;
	while (GetMessageA(&m, NULL, 0, 0) > 0) {
		TranslateMessage(&m);
		DispatchMessageA(&m);
	}
	return 0;
}

void hostinput_win_hook_start(void)
{
	static volatile LONG started;
	if (InterlockedExchange(&started, 1))
		return;
	HANDLE t = CreateThread(NULL, 0, win_hook_thread, NULL, 0, NULL);
	if (t) {
		SetThreadPriority(t, THREAD_PRIORITY_HIGHEST); /* 低いレベルのフックは遅いと Windows に外される */
		CloseHandle(t);
	}
}