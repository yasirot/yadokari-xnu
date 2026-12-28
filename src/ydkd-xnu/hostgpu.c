/*
 * SPDX-License-Identifier: MIT
 *
 * ydkd-xnu: ゲストに見せる GPU のホストの側 (internal/design/metal-stage1.md)。QEMU の reims-graphics-pci の代わり。
 *
 * - reims-vgpu のホストのライブラリ (reims_vgpu_c.dll。GPL-2.0-or-later OR LGPL-3.0-or-later のうち LGPL-3.0-or-later を
 *   選ぶ) を LoadLibrary で読み、C の口だけで呼ぶ。下の型と関数の形は、ライブラリの C の取り決め (reims_vgpu.h、
 *   docs/api.md) をこちらで書いたもの (見出しは取り込まない。internal/research/licenses-and-tools.md の 12-03)
 * - region (BAR 2、1 GiB) は、物理番地 RAM の後ろに physmem が作るセクションで、physmap のそのビューをライブラリに渡す
 *   (patches/reims-vgpu のパッチ: config の region_host_address)。カーネルと ydkproc には RAM と同じ道で写る
 * - BAR 0 (4 KiB) は裏付けの無い物理番地 (physmem_add_mmio)。カーネルが触ると例外になり、main.c が 1 命令を真似て
 *   hostgpu_mmio_read / write に回す。0x800 から上は MSI-X の表と PBA で、ここで持つ
 * - 設定空間 (256 バイト) もここで持つ: 1234:5247、class 0x038000、BAR 0 / BAR 2 (64 ビット)、MSI-X の capability
 * - 割り込み: ライブラリの raise_interrupt のたびに mailbox (host ops の gpu_mailbox) を増やして CPU 0 を起こす。arch 層の
 *   idle の処理 (割り込みの文脈) が YdkPCI の kext の登録した handler を呼ぶ (gpu_ydk.c)。MSI-X の表か全体が覆われて
 *   いる間は PBA に残し、覆いが外れた時に届ける
 * - 窓なし (headless)。画は段 2 で read_display から hostfb に写す
 */
#include <windows.h>
#include <psapi.h>
#include <stddef.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "elog.h"
#include "hostfb.h"
#include "hostinput.h"
#include "hostseamless.h"
#include "hostgpu.h"
#include "physmem.h"
#include "../xnu-arch/include/ydk_xnu/window.h"

/* --- ライブラリの C の取り決め (こちらで書いた形。reims_vgpu.h の版 7 の config と版 5 の callbacks + パッチの欄) --- */
typedef int32_t rvg_status;
typedef struct rvg_device rvg_device; /* 中は見ない */
struct rvg_memory_range {
	uint64_t physical_address;
	uint64_t physical_length;
	void *host_address;
};
struct rvg_memory_map {
	const struct rvg_memory_range *ranges;
	size_t range_count;
};
struct rvg_memory_range_file { /* Windows: セクションの handle と、その中の位置 */
	void *handle;
	uint32_t flags;
	uint64_t offset;
};
struct rvg_coord {
	uint16_t x, y;
};
struct rvg_cursor_glyph { /* RGBA (straight alpha)、幅 * 4 バイトの行 */
	uint32_t struct_size;
	uint32_t width, height;
	struct rvg_coord hot_spot;
	const uint8_t *rgba;
	size_t rgba_length;
};
struct rvg_callbacks {
	uint32_t struct_size;
	void *ctx;
	void (*destroy)(void *ctx);
	void (*raise_interrupt)(void *ctx, uint32_t vector);
	void (*cursor_glyph)(void *ctx, const struct rvg_cursor_glyph *glyph);
	void (*cursor_show)(void *ctx, uint8_t show);
	void (*cursor_move)(void *ctx);
	void *route_doorbell, *route_doorbell_page;
	void (*cursor_glyph_at)(void *ctx, uint32_t display, const struct rvg_cursor_glyph *glyph);
	void (*cursor_show_at)(void *ctx, uint32_t display, uint8_t show);
	void (*cursor_move_at)(void *ctx, uint32_t display);
	void *pool_add, *pool_remove;
};
/* 版 7 の窓 (RvgWindowCallbacks、RvgWindowConfig)。YDK_GPU_WINDOW=1 の時だけ渡す */
struct rvg_window_callbacks {
	uint32_t struct_size;
	void *ctx;
	void (*destroy)(void *ctx);
	void (*pointer)(void *ctx, uint16_t x, uint16_t y, uint16_t width, uint16_t height, uint32_t buttons);
	void (*wheel)(void *ctx, int32_t dy, int32_t dx);
	void (*key)(void *ctx, uint16_t usage, _Bool down);
	void (*close)(void *ctx);
	void *scroll; /* 渡さない (wheel に来る) */
};
struct rvg_window_config {
	uint32_t struct_size;
	const struct rvg_window_callbacks *callbacks;
	uint16_t mode_width, mode_height;
};
struct rvg_config {
	uint32_t struct_size;
	const struct rvg_callbacks *callbacks;
	const void *window;
	const struct rvg_memory_map *memory_map;
	const struct rvg_memory_range_file *memory_files;
	uint32_t guest_arch;     /* 0 = x86-64 */
	uint32_t doorbell_pages; /* 0: BAR 4 を出さない */
	uint32_t display_count;
	const void *const *display_windows;
	uint64_t pool_physical_address, pool_physical_length; /* 0, 0: Shared pool を出さない */
	uint32_t pool_host_memory;
	uint16_t headless_mode_width, headless_mode_height;
	void *region_host_address; /* パッチ 0001 の欄 */
	uint64_t region_length;
	void *pool_host_address; /* パッチ 0002 の欄。プールを出す時だけ struct_size に入れる (前の DLL と同じ形のまま) */
	_Bool (*pool_host_commit)(void *ctx, void *at, uint64_t len); /* パッチ 0005 の欄。プールの番地だけ取った時に入れる */
};

static const char *(*p_status_message)(rvg_status);
static rvg_status (*p_create)(const struct rvg_config *, rvg_device **);
static void *(*p_region)(const rvg_device *, uint64_t *);
static uint32_t (*p_mmio_read)(rvg_device *, uint64_t);
static void (*p_mmio_write_taking)(rvg_device *, uint64_t, uint32_t);
static void (*p_release)(rvg_device *);
static rvg_status (*p_read_display)(rvg_device *, uint8_t *dst, size_t dst_length, uint32_t *width, uint32_t *height);
static rvg_status (*p_read_display_at)(rvg_device *, uint32_t display, uint8_t *dst, size_t dst_length, uint32_t *width, uint32_t *height);
static struct rvg_coord (*p_cursor_position)(const rvg_device *);
static struct rvg_coord (*p_cursor_position_at)(const rvg_device *, uint32_t display);
static uint32_t gpu_ndisp = 1;
static int (*p_quiesce_for_exit)(uint64_t); /* C の bool (1 バイト) を返す。下位 8 ビットだけ見る */
static void (*p_write_counts)(void);

/* --- 装置 --- */
#define REGION_SIZE (1ull << 30)
#define BAR0_SIZE 0x1000ull
#define MSIX_TABLE 0x800
#define MSIX_PBA 0xC00
#define MSIX_CAP 0x40

static rvg_device *dev;
static struct hostgpu_bars bars;
static uint8_t cfg[256];
static uint32_t bar_probe[6]; /* BAR に 0xffffffff を書いた (大きさを問う) 印 */
static struct {
	uint32_t addr_lo, addr_hi, data, ctrl;
} msix[1];
static volatile LONG msix_pending;
static volatile LONG raises;
static volatile uint64_t gpu_activity_ms;
static inline void gpu_touch_activity(void)
{
	__atomic_store_n(&gpu_activity_ms, GetTickCount64(), __ATOMIC_RELEASE);
}
/* 割り込みを上げるたびに増やす (host ops の gpu_mailbox)。増やしたら CPU 0 を起こす (net_mailbox と同じ) */
static volatile int32_t mailbox;
static void (*wake_cpu)(void);

static void deliver(void)
{
	__atomic_fetch_add(&mailbox, 1, __ATOMIC_SEQ_CST);
	if (wake_cpu)
		wake_cpu();
}
static SRWLOCK cfg_lock = SRWLOCK_INIT;

static void put16(uint32_t off, uint16_t v) { memcpy(cfg + off, &v, 2); }
static void put32(uint32_t off, uint32_t v) { memcpy(cfg + off, &v, 4); }
static uint16_t get16(uint32_t off) { uint16_t v; memcpy(&v, cfg + off, 2); return v; }

static void cfg_reset(void)
{
	memset(cfg, 0, sizeof cfg);
	put16(0x00, 0x1234);  /* vendor */
	put16(0x02, 0x5247);  /* device */
	put16(0x06, 0x0010);  /* status: capability の一覧あり */
	cfg[0x08] = 0;        /* revision */
	cfg[0x09] = 0x00;     /* prog-if */
	cfg[0x0a] = 0x80;     /* subclass: other */
	cfg[0x0b] = 0x03;     /* class: display */
	cfg[0x0e] = 0x00;     /* header type 0 */
	/* BAR 0: 64 ビットの memory (型 0x4)、BAR 2: 64 ビットの prefetchable (0xc) */
	put32(0x10, (uint32_t)bars.bar0_pa | 0x4);
	put32(0x14, (uint32_t)(bars.bar0_pa >> 32));
	put32(0x18, (uint32_t)bars.bar2_pa | 0xc);
	put32(0x1c, (uint32_t)(bars.bar2_pa >> 32));
	cfg[0x34] = MSIX_CAP; /* capability の一覧の頭 */
	/* MSI-X: id 0x11、次 0、message control (表の大きさ - 1 = 0)、表は BAR 0 の 0x800、PBA は 0xc00 */
	cfg[MSIX_CAP] = 0x11;
	cfg[MSIX_CAP + 1] = 0;
	put16(MSIX_CAP + 2, 0);
	put32(MSIX_CAP + 4, MSIX_TABLE | 0);
	put32(MSIX_CAP + 8, MSIX_PBA | 0);
	cfg[0x3d] = 0; /* INTx は無い */
}

/* BAR の大きさの問い (0xffffffff を書いた後の読み) の答え。i は BAR の番号 (0〜5) */
static uint32_t bar_size_answer(int i)
{
	uint64_t size = i <= 1 ? BAR0_SIZE : (i <= 3 ? REGION_SIZE : 0);
	if (!size)
		return 0;
	uint64_t mask = ~(size - 1);
	if (i == 0)
		return (uint32_t)mask | 0x4;
	if (i == 2)
		return (uint32_t)mask | 0xc;
	return (uint32_t)(mask >> 32);
}

uint32_t hostgpu_cfg_read(uint32_t off, int width)
{
	uint32_t v = 0;
	if (off >= sizeof cfg || off + (uint32_t)width > sizeof cfg)
		return 0xffffffff;
	AcquireSRWLockShared(&cfg_lock);
	if (off >= 0x10 && off < 0x28 && width == 4 && bar_probe[(off - 0x10) / 4])
		v = bar_size_answer((int)(off - 0x10) / 4);
	else
		memcpy(&v, cfg + off, (size_t)width);
	ReleaseSRWLockShared(&cfg_lock);
	return v;
}

void hostgpu_cfg_write(uint32_t off, int width, uint32_t v)
{
	if (off >= sizeof cfg || off + (uint32_t)width > sizeof cfg)
		return;
	AcquireSRWLockExclusive(&cfg_lock);
	if (off >= 0x10 && off < 0x28 && width == 4) {
		/* BAR: 大きさの問い (全部 1) だけ覚える。番地は動かさない (ホストが決めて nub に渡した所) */
		bar_probe[(off - 0x10) / 4] = v == 0xffffffff;
	} else if (off == 0x04 && width >= 2) {
		put16(0x04, (uint16_t)(v & 0x0406)); /* memory、bus master、INTx 無効 */
	} else if (off == MSIX_CAP + 2 && width >= 2) {
		put16(MSIX_CAP + 2, (uint16_t)(v & 0xc000)); /* enable、function mask (表の大きさは読みだけ) */
	} else if (off == MSIX_CAP && width == 4) {
		put16(MSIX_CAP + 2, (uint16_t)((v >> 16) & 0xc000));
	}
	ReleaseSRWLockExclusive(&cfg_lock);
	if (msix_pending && !(get16(MSIX_CAP + 2) & 0x4000) && !(msix[0].ctrl & 1)) {
		InterlockedExchange(&msix_pending, 0);
		deliver();
	}
}

uint32_t hostgpu_mmio_read(uint64_t off)
{
	if (off < MSIX_TABLE)
		return dev ? p_mmio_read(dev, off) : 0;
	if (off >= MSIX_TABLE && off < MSIX_TABLE + sizeof msix) {
		const uint32_t *t = (const uint32_t *)msix;
		return t[(off - MSIX_TABLE) / 4];
	}
	if (off == MSIX_PBA)
		return msix_pending ? 1 : 0;
	return 0;
}

void hostgpu_mmio_write(uint64_t off, uint32_t v)
{
	if (off < MSIX_TABLE) {
		gpu_touch_activity();
		if (dev)
			p_mmio_write_taking(dev, off, v);
		return;
	}
	if (off >= MSIX_TABLE && off < MSIX_TABLE + sizeof msix) {
		uint32_t *t = (uint32_t *)msix;
		t[(off - MSIX_TABLE) / 4] = v;
		if (off == MSIX_TABLE + 12 && !(v & 1) && msix_pending) {
			InterlockedExchange(&msix_pending, 0);
			deliver();
		}
	}
}

static void on_raise(void *ctx, uint32_t vector)
{
	(void)ctx;
	(void)vector;
	gpu_touch_activity();
	InterlockedIncrement(&raises);
	/* 表のベクターか全体が覆われていれば PBA に残す。覆いが外れた時に届ける */
	if ((get16(MSIX_CAP + 2) & 0x4000) || (msix[0].ctrl & 1)) {
		InterlockedExchange(&msix_pending, 1);
		return;
	}
	deliver();
}

static void on_destroy(void *ctx)
{
	(void)ctx;
}

volatile int32_t *hostgpu_mailbox(void)
{
	return &mailbox;
}

void hostgpu_set_wake(void (*wake)(void))
{
	wake_cpu = wake;
}

int hostgpu_present(void)
{
	return dev != NULL;
}

void hostgpu_bars(struct hostgpu_bars *b)
{
	*b = bars;
}

static double commit_mb(void)
{
	PROCESS_MEMORY_COUNTERS_EX c = {0};
	c.cb = sizeof c;
	GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS *)&c, sizeof c);
	return c.PrivateUsage / 1048576.0;
}

/*
 * Shared pool を、使う分だけコミットする形 (YDK_GPU_POOL_RESERVE=1。--a64 の既定で、main.c が置く。exp/e23-pool-reserve)。=0 の形は起動した時に 4 GB を丸ごと
 * コミットする。reims はブロック (16 MB) を GPU に取り込む直前にここを呼ぶ (パッチ 0005)。空いている一番低い所から使うので、
 * コミットは使った一番高い所の近くで止まる。返すことはできない (Windows はセクションのビューの MEM_DECOMMIT を断る)
 */
static uint8_t *pool_at; /* 番地だけ取った時のプールの頭。前の形なら NULL */
static uint64_t pool_len_at;
static volatile LONG64 pool_calls, pool_refused;

static _Bool on_pool_commit(void *ctx, void *at, uint64_t len)
{
	InterlockedIncrement64(&pool_calls);
	if (VirtualAlloc(at, (SIZE_T)len, MEM_COMMIT, PAGE_READWRITE))
		return 1;
	DWORD e = GetLastError();
	if (InterlockedIncrement64(&pool_refused) <= 5)
		eprintf("ydkd-xnu: GPU: Shared pool の %#llx から %llu MB をコミットできない (err=%lu)。ゲストはバッファーを作れない\n",
			(unsigned long long)((uint8_t *)at - pool_at), (unsigned long long)(len >> 20), e);
	return 0;
}

/* プールのうちコミットした量を Windows に聞いて出す (終わりと、数を書かせた時) */
void hostgpu_pool_report(void)
{
	if (!pool_at)
		return;
	uint64_t sum = 0, top = 0;
	MEMORY_BASIC_INFORMATION m;
	for (uint64_t o = 0; o < pool_len_at && VirtualQuery(pool_at + o, &m, sizeof m);) {
		uint64_t end = (uint64_t)((uint8_t *)m.BaseAddress - pool_at) + m.RegionSize;
		if (m.State == MEM_COMMIT) {
			sum += end - o;
			top = end;
		}
		o = end;
	}
	eprintf("ydkd-xnu: GPU: Shared pool のうちコミットした %llu / %llu MB (一番高い所 %llu MB、頼まれた %lld 回、断った %lld 回)\n",
		(unsigned long long)(sum >> 20), (unsigned long long)(pool_len_at >> 20), (unsigned long long)(top >> 20),
		(long long)pool_calls, (long long)pool_refused);
}

#define GETP(var, name)                                                                         \
	do {                                                                                     \
		FARPROC fp_ = GetProcAddress(lib, name);                                         \
		memcpy(&(var), &fp_, sizeof fp_);                                                \
		if (!fp_) {                                                                      \
			snprintf(err, errlen, "%s に %s が無い", dll, name);                       \
			return -1;                                                               \
		}                                                                                \
	} while (0)

/* --- 画面 (段 2 の初め): ライブラリの read_display で読み、hostfb の窓に写す。カーソルは callback で受けて重ねる --- */
static uint32_t disp_w, disp_h;
static SRWLOCK cur_lock = SRWLOCK_INIT;
static uint8_t cur_rgba[256 * 256 * 4];
static uint32_t cur_w, cur_h, cur_hx, cur_hy;
static volatile LONG cur_shown;

static void on_cursor_glyph(void *ctx, const struct rvg_cursor_glyph *g)
{
	(void)ctx;
	if (!g || g->width == 0 || g->height == 0 || g->width > 256 || g->height > 256 ||
	    g->rgba_length < (size_t)g->width * g->height * 4)
		return;
	AcquireSRWLockExclusive(&cur_lock);
	memcpy(cur_rgba, g->rgba, (size_t)g->width * g->height * 4);
	cur_w = g->width;
	cur_h = g->height;
	cur_hx = g->hot_spot.x;
	cur_hy = g->hot_spot.y;
	ReleaseSRWLockExclusive(&cur_lock);
	hostfb_cursor_glyph(g->rgba, g->width, g->height, g->hot_spot.x, g->hot_spot.y); /* YDK_HOST_CURSOR=1 の時だけ使う */
}

static void on_cursor_glyph_at(void *ctx, uint32_t display, const struct rvg_cursor_glyph *g)
{
	(void)display;
	gpu_touch_activity();
	on_cursor_glyph(ctx, g);
}

static void on_cursor_show(void *ctx, uint8_t show)
{
	(void)ctx;
	gpu_touch_activity();
	InterlockedExchange(&cur_shown, show ? 1 : 0);
	if (show)
		hostseamless_set_guest_cursor_disp(0);
	hostfb_cursor_show_disp(0, show);
}

static void on_cursor_show_at(void *ctx, uint32_t display, uint8_t show)
{
	(void)ctx;
	gpu_touch_activity();
	if (show)
		hostseamless_set_guest_cursor_disp(display);
	hostfb_cursor_show_disp(display, show);
}

static void on_cursor_move_inner(void);

static void on_cursor_move(void *ctx)
{
	(void)ctx;
	gpu_touch_activity();
	hostseamless_set_guest_cursor_disp(0);
	on_cursor_move_inner();
}

static void on_cursor_move_at(void *ctx, uint32_t display)
{
	(void)ctx;
	gpu_touch_activity();
	hostseamless_set_guest_cursor_disp(display);
	on_cursor_move_inner();
}

/* 入力からゲストのカーソルが動くまで (hostinput.c の hostinput_ptr_t から on_cursor_move まで) の度数 (ms の上限ごと) */
static const double lat_edge[] = {1, 2, 5, 10, 20, 50, 100, 200, 500, 1e30};
#define NLAT (sizeof lat_edge / sizeof lat_edge[0])
static volatile LONG64 lat_hist[NLAT], lat_n;
static double lat_sum_ms, lat_max_ms;

static void on_cursor_move_inner(void)
{
	/* 位置は画面を読むたびに rvg_graphics_device_cursor_position で読む */
	LONG64 t0 = InterlockedExchange64(&hostinput_ptr_t, 0);
	if (!t0)
		return;
	LARGE_INTEGER now, f;
	QueryPerformanceCounter(&now);
	QueryPerformanceFrequency(&f);
	double ms = (double)(now.QuadPart - t0) * 1000.0 / (double)f.QuadPart;
	size_t k = 0;
	while (k + 1 < NLAT && ms > lat_edge[k])
		k++;
	InterlockedIncrement64(&lat_hist[k]);
	InterlockedIncrement64(&lat_n);
	lat_sum_ms += ms; /* callback は 1 本のスレッドから */
	if (ms > lat_max_ms)
		lat_max_ms = ms;
	/* 調べ (YDK_INPUT_WATCH=ms。hostinput.c): その時間を超えた遅れを、時刻つきで 200 行まで */
	static double watch = -1;
	static int lines;
	if (watch < 0) {
		const char *e = getenv("YDK_INPUT_WATCH");
		watch = e && *e ? atof(e) : 0;
	}
	if (watch > 0 && ms >= watch && lines < 200) {
		lines++;
		eprintf("ydkd-xnu: GPU: カーソルが動くまで %.0f ms (起動から %.2f 秒)\n", ms, hostinput_up_sec());
	}
}

void hostgpu_cursor_report(void)
{
	if (!lat_n)
		return;
	char line[512];
	int n = snprintf(line, sizeof line, "ydkd-xnu: GPU: 入力からゲストのカーソルが動くまで %lld 回、平均 %.1f ms、最長 %.1f ms、度数 (ms 以下):",
			 (long long)lat_n, lat_sum_ms / (double)lat_n, lat_max_ms);
	for (size_t k = 0; k < NLAT; k++) {
		if (k + 1 < NLAT)
			n += snprintf(line + n, sizeof line - (size_t)n, " %g:%lld", lat_edge[k], (long long)lat_hist[k]);
		else
			n += snprintf(line + n, sizeof line - (size_t)n, " それ以上:%lld", (long long)lat_hist[k]);
	}
	eprintf("%s\n", line);
}

/* buf (fw x fh の BGRA) にカーソルを重ねる */
static void draw_cursor(uint8_t *buf, uint32_t fw, uint32_t fh)
{
	/* YDK_HOST_CURSOR=1: カーソルは窓の上で Windows が出す (hostfb.c)。画には重ねない */
	if (!cur_shown || hostfb_host_cursor())
		return;
	struct rvg_coord pos = p_cursor_position(dev);
	AcquireSRWLockShared(&cur_lock);
	int x0 = (int)pos.x - (int)cur_hx, y0 = (int)pos.y - (int)cur_hy;
	for (uint32_t y = 0; y < cur_h; y++) {
		int dy = y0 + (int)y;
		if (dy < 0 || dy >= (int)fh)
			continue;
		for (uint32_t x = 0; x < cur_w; x++) {
			int dx = x0 + (int)x;
			if (dx < 0 || dx >= (int)fw)
				continue;
			const uint8_t *s = cur_rgba + ((size_t)y * cur_w + x) * 4;
			uint32_t a = s[3];
			if (!a)
				continue;
			uint8_t *d = buf + ((size_t)dy * fw + (size_t)dx) * 4;
			d[0] = (uint8_t)((s[2] * a + d[0] * (255 - a)) / 255);
			d[1] = (uint8_t)((s[1] * a + d[1] * (255 - a)) / 255);
			d[2] = (uint8_t)((s[0] * a + d[2] * (255 - a)) / 255);
		}
	}
	ReleaseSRWLockShared(&cur_lock);
}

/* 環境変数 YDK_GPU_WINDOW=1: 画面を Reims の DLL 自身の窓に出す (動的解像度。decisions-2026-12-04.md の「2 を区切る」) */
static int gpu_window_on(void)
{
	static int v = -1;
	if (v < 0) {
		const char *e = getenv("YDK_GPU_WINDOW");
		v = e && *e == '1';
	}
	return v;
}

/* Reims の窓の入力 (Reims の UI のスレッドから。待たない) */
static void on_win_pointer(void *ctx, uint16_t x, uint16_t y, uint16_t w, uint16_t h, uint32_t buttons)
{
	(void)ctx;
	hostinput_ext_pointer(x, y, w, h, buttons);
}

static void on_win_wheel(void *ctx, int32_t dy, int32_t dx)
{
	(void)ctx;
	hostinput_ext_wheel(dy, dx);
}

static void on_win_key(void *ctx, uint16_t usage, _Bool down)
{
	(void)ctx;
	hostinput_ext_key(usage, down);
}

static DWORD WINAPI close_thread(LPVOID arg)
{
	(void)arg;
	hostinput_request_shutdown(); /* キーを押して離すまで 150 ms 待つので、Reims の UI のスレッドの外で */
	return 0;
}

static void on_win_close(void *ctx)
{
	(void)ctx;
	eprintf("ydkd-xnu: GPU: Reims の窓が閉じられた。ゲストにシステム終了を頼む\n");
	HANDLE t = CreateThread(NULL, 0, close_thread, NULL, 0, NULL);
	if (t)
		CloseHandle(t);
}
/*
 * 約 60 回/秒、GPU の画面を読んで hostfb に渡す (2 枚を交互に)。ゲストが画面を出すまで (読んだ画が全部黒) は起動の画面の
 * まま。YDK_GPU_FPS で回数を変える。ゲストがモード (解像度) を替えたら、読んだ大きさの画を渡す (前は最初の大きさと違う画を
 * 捨てていて、切り替えた時に窓が止まった)。大きくなる時は新しい 2 枚を取り、前の 2 枚は hostfb が描いている最中かもしれない
 * ので放さない (モードの切り替えはまれ)。
 * YDK_GPU_WINDOW=1: 画面は Reims の窓が出す。ゲストの画面が出たら hostfb の窓を隠し、その後は画面の書き出し (YDK_FB_DUMP)
 * がある時だけ 1 秒に 1 回読む (無ければ読むのをやめる)
 */
static DWORD WINAPI display_main(LPVOID arg)
{
	(void)arg;
	uint32_t nd = gpu_ndisp;
	if (nd < 1)
		nd = 1;
	if (nd > HOSTFB_MAX_DISP)
		nd = HOSTFB_MAX_DISP;
	size_t cap[HOSTFB_MAX_DISP] = {0};
	uint8_t *buf[HOSTFB_MAX_DISP][2] = {{0}};
	int cur[HOSTFB_MAX_DISP] = {0}, shown[HOSTFB_MAX_DISP] = {0}, has_prev[HOSTFB_MAX_DISP] = {0};
	uint32_t lw[HOSTFB_MAX_DISP] = {0}, lh[HOSTFB_MAX_DISP] = {0};
	uint32_t prev_w[HOSTFB_MAX_DISP] = {0}, prev_h[HOSTFB_MAX_DISP] = {0};
	uint64_t fails[HOSTFB_MAX_DISP] = {0}, last_read_ms[HOSTFB_MAX_DISP] = {0};
	for (uint32_t d = 0; d < nd; d++) {
		cap[d] = (size_t)disp_w * disp_h * 4;
		buf[d][0] = malloc(cap[d]);
		buf[d][1] = malloc(cap[d]);
		lw[d] = disp_w;
		lh[d] = disp_h;
		if (!buf[d][0] || !buf[d][1])
			return 1;
	}
	/* 4K / マルチディスプレイのヘッドレス読み戻しはホスト GPU/DWM を圧迫しないよう既定 30 FPS (YDK_GPU_FPS で変更可) */
	const char *fe = getenv("YDK_GPU_FPS");
	int def_fps = (!gpu_window_on() && (nd > 1 || disp_w >= 2560)) ? 30 : 60;
	int fps = fe ? atoi(fe) : def_fps;
	DWORD period = fps > 0 && fps <= 240 ? 1000u / (DWORD)fps : 33;
	int win = gpu_window_on(), dump = getenv("YDK_FB_DUMP") != NULL;
	int was_seamless = 0;
	uint32_t last_snap_gen = 0;
	uint64_t last_act_seen = 0;
	int idle_tail = 0;

	for (;;) {
		if (!dev)
			break;
		uint64_t now = GetTickCount64();
		int seamless_on = hostseamless_active();
		uint32_t sgen = hostseamless_snap_gen();
		if (seamless_on != was_seamless || sgen != last_snap_gen) {
			was_seamless = seamless_on;
			last_snap_gen = sgen;
			gpu_touch_activity();
			idle_tail = 3;
		}
		uint64_t act = __atomic_load_n(&gpu_activity_ms, __ATOMIC_ACQUIRE);
		if (act != last_act_seen) {
			last_act_seen = act;
			idle_tail = 3; /* 最後の GPU 活動から最大 3 フレーム追従したら完全休止 */
		}
		int any_unshown = 0;
		int login_d = hostfb_login_disp();
		if (seamless_on) {
			for (uint32_t d = 0; d < nd; d++)
				if (!shown[d])
					any_unshown = 1;
		} else if (login_d < 0) {
			any_unshown = 1;
		}

		/* GPU が 250ms 以上無活動かつ最終フレーム取得済みなら、Vulkan 読み戻しを完全停止してホスト DWM を軽く保つ */
		if (!any_unshown && idle_tail <= 0 && (now - act) > 250) {
			Sleep(period);
			continue;
		}
		if (!any_unshown && (now - act) > 120 && idle_tail > 0)
			idle_tail--;

		uint32_t app_mask = seamless_on ? hostseamless_disp_mask() : 0;
		uint32_t bar_mask = seamless_on ? hostseamless_bar_mask() : 0;

		for (uint32_t d = 0; d < nd; d++) {
			if (!seamless_on) {
				/* ログイン画面 (窓 1 枚): 最初に画が出た 1 画面だけ読み、隠れた他画面の 4K 読み戻しを省く */
				if (login_d >= 0 && (int)d != login_d)
					continue;
			} else {
				uint32_t bit = 1u << d;
				if (has_prev[d]) {
					if (!(app_mask & bit)) {
						if (!(bar_mask & bit))
							continue;
						/* メニューバーしかない画面は 250ms 間隔 (4 FPS) に間引く */
						if (now - last_read_ms[d] < 250)
							continue;
					}
				}
			}

			uint32_t w = 0, h = 0;
			rvg_status st = (nd > 1 && p_read_display_at)
						? p_read_display_at(dev, d, buf[d][cur[d]], cap[d], &w, &h)
						: p_read_display(dev, buf[d][cur[d]], cap[d], &w, &h);
			last_read_ms[d] = now;
			if (st != 0 && w && h && (size_t)w * h * 4 > cap[d] && (size_t)w * h * 4 <= (512ull << 20)) {
				size_t ncap = (size_t)w * h * 4;
				uint8_t *n0 = malloc(ncap), *n1 = malloc(ncap);
				if (n0 && n1) {
					eprintf("ydkd-xnu: GPU: display %u のモードが %u x %u になった (読む画を取り直す)\n", d, w, h);
					buf[d][0] = n0;
					buf[d][1] = n1;
					cap[d] = ncap;
					cur[d] = 0;
					has_prev[d] = 0;
					continue;
				}
				free(n0);
				free(n1);
			}
			if (st == 0 && w && h) {
				if (w != lw[d] || h != lh[d]) {
					eprintf("ydkd-xnu: GPU: display %u のモード %u x %u → %u x %u\n", d, lw[d], lh[d], w, h);
					lw[d] = w;
					lh[d] = h;
				}
				if (!shown[d]) {
					const uint32_t *p = (const uint32_t *)buf[d][cur[d]];
					size_t np = (size_t)w * h;
					for (size_t i = 0; i < np; i += 97)
						if (p[i] & 0xffffff) {
							shown[d] = 1;
							eprintf("ydkd-xnu: GPU: display %u の画面が出た (%u x %u)。%s\n", d, w, h,
								(d == 0 && win) ? "Reims の窓に任せ、hostfb の窓を隠す" : "窓を GPU の画面に切り替える");
							if (d == 0 && win)
								hostfb_hide();
							break;
						}
				}
				if (shown[d]) {
					if (d == 0)
						draw_cursor(buf[d][cur[d]], w, h);
					/* 前フレームと画素が完全一致していれば描画通知を省き DWM / GDI 負荷をゼロにする */
					size_t nbytes = (size_t)w * (size_t)h * 4;
					if (!has_prev[d] || w != prev_w[d] || h != prev_h[d] ||
					    memcmp(buf[d][cur[d]], buf[d][cur[d] ^ 1], nbytes) != 0) {
						hostfb_set_display_source(d, buf[d][cur[d]], w, h);
						prev_w[d] = w;
						prev_h[d] = h;
						has_prev[d] = 1;
						cur[d] ^= 1;
					}
				}
			} else if (fails[d]++ < 3) {
				eprintf("ydkd-xnu: GPU: display %u read_display が %d (%s)、%u x %u\n", d, st, p_status_message(st), w, h);
			}
		}
		if (win && shown[0]) {
			if (!dump)
				break;
			Sleep(1000);
			continue;
		}
		Sleep(period);
	}
	return 0;
}
/*
 * Reims の Shared pool (YDK_GPU_POOL_MB、0 で出さない。main.c が --a64 の時だけ既定で入れる)。
 * - 要る訳: プールが無いと、ゲストの bundle は小さいバッファーの gpuAddress を自分で選ぶ。Vulkan では番地を選べないので
 *   ホストは別の所に作り、その番地をシェーダーに渡すもの (WebGL2 の uniform block の表など) が何も無い所を読んで、
 *   GPU ごと落ちる (raycast.com、decisions-2026-12-17.md の 7)。プールがあれば、ホストが本当の番地を教える
 * - 形: region と同じく、RAM の後ろの物理番地に続いた 1 つのセクションを置く。カーネルにも ydkproc にも RAM と同じ道で
 *   写るので、ブロックの出し入れのたびに写し直すことが無い。ライブラリはその中を切り分けて GPU に取り込む (パッチ 0002)
 * - 大きさ: 足りなくなるとバッファーが作れない (region には戻らない)。コミットだけ取り、触った分だけ RAM を使う
 *   (YDK_GPU_POOL_RESERVE=1 なら、コミットも使う分だけ。下の on_pool_commit)
 */
static uint64_t pool_size(void)
{
	const char *e = getenv("YDK_GPU_POOL_MB");
	uint64_t mb = e ? strtoull(e, NULL, 10) : 0;
	return mb > 65536 ? 0 : (mb & ~1ull) << 20; /* 2 MB の倍数 */
}

/*
 * REIMS_VGPU_MEMORY_BUDGET_MB の既定 (MB)。IOSurface の GPU 側の写し (全部で 3 分の 2 まで) と、ページを後回しにした写し (4 分の 1
 * まで) の元。越えると、使っていない写しを捨てて後で作り直し、後回しも断る。GPU のメモリでも Windows のコミットに数えられるので、
 * 1024 はページファイルの無かった PC のための値。x86_64 だけの起動 (プールなし) はそのままにし、--a64 では、RAM と
 * まだ取れるコミットの両方に余裕があれば上げる (GPU の持つ量は DLL が見て、少なければそちらに合わせる)
 */
static unsigned memory_budget_mb(void)
{
	return 1024;
}

int hostgpu_init(const char *dll, uint64_t ram, char *err, size_t errlen)
{
	/* ライブラリの既定の置き場は C: の利用者のフォルダ。DLL の隣にする (C: に置かない) */
	char dir[MAX_PATH];
	if (!getenv("REIMS_VGPU_CACHE_DIR") && GetFullPathNameA(dll, sizeof dir, dir, NULL)) {
		char *s = strrchr(dir, '\\');
		if (s) {
			strcpy(s, "\\reims-cache");
			SetEnvironmentVariableA("REIMS_VGPU_CACHE_DIR", dir);
			_putenv_s("REIMS_VGPU_CACHE_DIR", dir);
		}
	}
	/* IOSurface のキャッシュの予算を抑える (パッチの変数) */
	if (!getenv("REIMS_VGPU_MEMORY_BUDGET_MB")) {
		char mb[16];
		snprintf(mb, sizeof mb, "%u", memory_budget_mb());
		SetEnvironmentVariableA("REIMS_VGPU_MEMORY_BUDGET_MB", mb);
		_putenv_s("REIMS_VGPU_MEMORY_BUDGET_MB", mb);
	}
	/*
	 * プールを出す時は、この exe の横の reims_vgpu_c.dll (パッチ 0002 入り。tools/install-arm.ps1 が置く) があればそちらを読む。
	 * --gpu の DLL は x86_64 だけの起動と同じものなので、替えない。キャッシュの置き場 (上) は同じ
	 */
	char own[MAX_PATH + 32];
	DWORD ol = pool_size() ? GetModuleFileNameA(NULL, own, MAX_PATH) : 0;
	char *os = ol && ol < MAX_PATH ? strrchr(own, '\\') : NULL;
	if (os) {
		strcpy(os + 1, "reims_vgpu_c.dll");
		if (GetFileAttributesA(own) != INVALID_FILE_ATTRIBUTES)
			dll = own;
	}
	double c0 = commit_mb();
	HMODULE lib = LoadLibraryExA(dll, NULL, LOAD_WITH_ALTERED_SEARCH_PATH);
	if (!lib) {
		snprintf(err, errlen, "%s を読めない (err=%lu)", dll, GetLastError());
		return -1;
	}
	GETP(p_status_message, "rvg_status_message");
	GETP(p_create, "rvg_graphics_device_create");
	GETP(p_region, "rvg_graphics_device_region");
	GETP(p_mmio_read, "rvg_graphics_device_mmio_read");
	GETP(p_mmio_write_taking, "rvg_graphics_device_mmio_write_taking");
	GETP(p_release, "rvg_graphics_device_release");
	GETP(p_quiesce_for_exit, "rvg_quiesce_for_exit");
	GETP(p_read_display, "rvg_graphics_device_read_display");
	GETP(p_cursor_position, "rvg_graphics_device_cursor_position");
	p_read_display_at = (rvg_status (*)(rvg_device *, uint32_t, uint8_t *, size_t, uint32_t *, uint32_t *))(void *)
		GetProcAddress(lib, "rvg_graphics_device_read_display_at");
	p_cursor_position_at = (struct rvg_coord (*)(const rvg_device *, uint32_t))(void *)
		GetProcAddress(lib, "rvg_graphics_device_cursor_position_at");
	p_write_counts = (void (*)(void))(void *)GetProcAddress(lib, "rvg_write_counts"); /* 無くてもよい */
	{
		const char *dc = getenv("YDK_DISPLAY_COUNT");
		int req = dc ? atoi(dc) : 1;
		if (!gpu_window_on() && req >= 2 && req <= HOSTFB_MAX_DISP && p_read_display_at)
			gpu_ndisp = (uint32_t)req;
		else
			gpu_ndisp = 1;
	}

	/* 物理番地: RAM の終わりを 1 GiB に切り上げた所に BAR 2、その後ろに BAR 0 */
	bars.bar2_pa = (ram + REGION_SIZE - 1) & ~(REGION_SIZE - 1);
	bars.bar2_size = REGION_SIZE;
	bars.bar0_pa = bars.bar2_pa + REGION_SIZE;
	bars.bar0_size = BAR0_SIZE;
	const char *rr_env = getenv("YDK_GPU_REGION_RESERVE");
	int region_reserve = rr_env && *rr_env == '1';
	void *region = physmem_add_device(bars.bar2_pa, REGION_SIZE, region_reserve ? 2 : 0);
	if (!region) {
		snprintf(err, errlen, "region (BAR 2、物理番地 %#llx) を作れない", (unsigned long long)bars.bar2_pa);
		return -1;
	}
	/* リングとスキャンアウト帯は Vulkan の host-memory import が通るよう先にコミットする */
	if (region_reserve)
		(void)physmem_dev_precommit(bars.bar2_pa, 0, gpu_ndisp > 1 ? (160ull << 20) : (64ull << 20));
	if (physmem_add_mmio(bars.bar0_pa, BAR0_SIZE) != 0) {
		snprintf(err, errlen, "BAR 0 (物理番地 %#llx) を置けない", (unsigned long long)bars.bar0_pa);
		return -1;
	}
	/* Shared pool: BAR 0 の後ろの次の 1 GiB の境目から */
	uint64_t pool_len = pool_size(), pool_pa = bars.bar0_pa + REGION_SIZE;
	/* 番地だけ取る形は、取り込む前に頼んでくる DLL (パッチ 0005) の時だけ。前の DLL はコミットしていない所に触る */
	const char *pr = getenv("YDK_GPU_POOL_RESERVE");
	int reserve = pool_len && pr && *pr == '1';
	if (reserve && !GetProcAddress(lib, "rvg_pool_host_commits")) {
		eprintf("ydkd-xnu: GPU: この DLL は使う分だけのコミットを知らない (パッチ 0005 が無い)。Shared pool は丸ごとコミットする\n");
		reserve = 0;
	}
	void *pool = pool_len ? physmem_add_device(pool_pa, pool_len, reserve) : NULL;
	if (pool && reserve) {
		pool_at = pool;
		pool_len_at = pool_len;
	}
	if (pool_len && !pool)
		eprintf("ydkd-xnu: GPU: Shared pool (%llu MB) を置けないので、出さずに続ける\n", (unsigned long long)(pool_len >> 20));
	cfg_reset();

	/* ゲストの RAM の表: 区画ごとに physmap のビューとセクション */
	static struct physmem_range rr[4096];
	static struct rvg_memory_range mr[4096];
	static struct rvg_memory_range_file mf[4096];
	int n = physmem_ram_ranges(rr, 4096);
	for (int i = 0; i < n; i++) {
		mr[i].physical_address = rr[i].pa;
		mr[i].physical_length = rr[i].size;
		mr[i].host_address = (void *)(uintptr_t)(YDK_PHYSMAP_BASE + rr[i].pa);
		mf[i].handle = rr[i].section;
		mf[i].flags = 0;
		mf[i].offset = 0;
	}
	static struct rvg_memory_map map;
	map.ranges = mr;
	map.range_count = (size_t)n;
	static struct rvg_callbacks cb;
	cb.struct_size = sizeof cb;
	cb.destroy = on_destroy;
	cb.raise_interrupt = on_raise;
	cb.cursor_glyph = on_cursor_glyph;
	cb.cursor_show = on_cursor_show;
	cb.cursor_move = on_cursor_move;
	cb.cursor_glyph_at = on_cursor_glyph_at;
	cb.cursor_show_at = on_cursor_show_at;
	cb.cursor_move_at = on_cursor_move_at;
	static struct rvg_config c;
	c.struct_size = !pool ? offsetof(struct rvg_config, pool_host_address) : reserve ? sizeof c : offsetof(struct rvg_config, pool_host_commit);
	if (pool && reserve)
		c.pool_host_commit = on_pool_commit;
	c.callbacks = &cb;
	c.memory_map = &map;
	c.memory_files = mf;
	/*
	 * YDK_GPU_GUEST_ARCH=arm64: 装置に arm64 のゲストとして答えさせる (RVG_GUEST_ARCH_ARM64)。ARM の WindowServer (ydk_a64 と
	 * arm64e の ReimsGraphics の起動) で使う。arm64 の CoreAnimation は framebuffer fetch を自分の shader に組み込み、装置が
	 * isFramebufferReadSupported を NO と答えると、メニューバーや vibrancy の所を黒く描く (reims の device_info.rs の lane_flags)。
	 * arm64 のゲストには、環境変数 REIMS_VGPU_ARM64_POOL=1 の時だけ Shared pool を出す (パッチ 0004。DLL が読む)。出さないと
	 * SURFACE_CACHE_EVERY も入らず、2 面の 4K の動画などを毎フレーム GPU に写し直す。既定は x86-64 のまま
	 */
	const char *ga = getenv("YDK_GPU_GUEST_ARCH");
	c.guest_arch = (ga && strcmp(ga, "arm64") == 0) ? 1 : 0;
	if (c.guest_arch)
		eprintf("ydkd-xnu: GPU: 装置は arm64 のゲストとして答える (YDK_GPU_GUEST_ARCH=arm64)\n");
	uint64_t fpa;
	uint32_t frb;
	hostfb_info(&fpa, &disp_w, &disp_h, &frb);
	if (!disp_w || !disp_h) {
		disp_w = 1280;
		disp_h = 800;
	}
	c.headless_mode_width = (uint16_t)disp_w;
	c.headless_mode_height = (uint16_t)disp_h;
	if (!gpu_window_on() && gpu_ndisp > 1) {
		c.display_count = gpu_ndisp;
		hostfb_set_display_count(gpu_ndisp);
		eprintf("ydkd-xnu: GPU: マルチディスプレイ %u 画面 (ヘッドレス %u x %u)\n", gpu_ndisp, disp_w, disp_h);
	}
	/*
	 * YDK_GPU_WINDOW=1: Reims の DLL 自身の窓。窓の大きさがゲストのモードになり、引っ張るとゲストに知らせる (動的解像度)。
	 * 絵は GPU の上で窓に描く。入力は今の HID の道 (hostinput.c) に渡す。閉じるボタンはゲストにシステム終了を頼む。
	 * 開く大きさは --fb の大きさ (Windows ではピクセル)
	 */
	static struct rvg_window_callbacks wcb;
	static struct rvg_window_config wcfg;
	if (gpu_window_on()) {
		wcb.struct_size = sizeof wcb;
		wcb.pointer = on_win_pointer;
		wcb.wheel = on_win_wheel;
		wcb.key = on_win_key;
		wcb.close = on_win_close;
		wcfg.struct_size = sizeof wcfg;
		wcfg.callbacks = &wcb;
		wcfg.mode_width = (uint16_t)disp_w;
		wcfg.mode_height = (uint16_t)disp_h;
		c.window = &wcfg;
		/*
		 * YDK_GPU_WINDOW_CAPTURE=0: 窓は入力を捕まえない (Reims の REIMS_VGPU_WINDOW_CAPTURE=0)。マウスは窓の外へ自由に出て
		 * Windows に戻る (Ctrl+Alt+Win で離す要が無い)。Win キー (⌘) は Windows に取られるので、低いレベルのフックで
		 * このプロセスの窓が前の時だけゲストに送る (hostinput.c)
		 */
		const char *cap = getenv("YDK_GPU_WINDOW_CAPTURE");
		int free_pointer = cap && *cap == '0';
		if (free_pointer) {
			SetEnvironmentVariableA("REIMS_VGPU_WINDOW_CAPTURE", "0");
			_putenv_s("REIMS_VGPU_WINDOW_CAPTURE", "0");
			hostinput_win_hook_start();
		}
		eprintf("ydkd-xnu: GPU: 画面は Reims の窓に出す (YDK_GPU_WINDOW=1、開く大きさ %u x %u、入力を%s)\n", disp_w, disp_h,
			free_pointer ? "捕まえない (マウスは窓の外へ出られる。Win キーはフックで ⌘ に)" : "クリックで捕まえる (Ctrl+Alt+Win で離す)");
	}
	c.region_host_address = region;
	c.region_length = REGION_SIZE;
	if (pool) {
		c.pool_physical_address = pool_pa;
		c.pool_physical_length = pool_len;
		c.pool_host_address = pool;
	}
	LARGE_INTEGER f, t0, t1;
	QueryPerformanceFrequency(&f);
	QueryPerformanceCounter(&t0);
	rvg_status st = p_create(&c, &dev);
	if (st != 0 && pool) {
		/* パッチ 0002 の無い DLL は断る (プールの callback が無い)。プール無しで作り直す */
		eprintf("ydkd-xnu: GPU: Shared pool 付きでは装置を作れない: %d (%s)。出さずに作り直す\n", st, p_status_message(st));
		pool = NULL;
		c.struct_size = offsetof(struct rvg_config, pool_host_address);
		c.pool_physical_address = c.pool_physical_length = 0;
		c.pool_host_address = NULL;
		st = p_create(&c, &dev);
	}
	QueryPerformanceCounter(&t1);
	if (st != 0) {
		snprintf(err, errlen, "装置を作れない: %d (%s)", st, p_status_message(st));
		dev = NULL;
		return -1;
	}
	uint64_t rsize = 0;
	void *got = p_region(dev, &rsize);
	uint32_t magic = p_mmio_read(dev, 0), version = p_mmio_read(dev, 4);
	eprintf("ydkd-xnu: GPU: %s を読み、装置を作った (%.0f ms)。region %p (%llu MB、%s、%s)、BAR 2 %#llx、BAR 0 %#llx、"
		"MAGIC %#x、版 %u、コミット %.0f → %.0f MB、ゲストの RAM の区画 %d 個\n",
		dll, (t1.QuadPart - t0.QuadPart) * 1000.0 / f.QuadPart, got, (unsigned long long)(rsize >> 20),
		got == region ? "ホストのセクション" : "ライブラリの物 (パッチが効いていない)",
		region_reserve ? "使う分だけコミット" : "丸ごとコミット", (unsigned long long)bars.bar2_pa,
		(unsigned long long)bars.bar0_pa, magic, version, c0, commit_mb(), n);
	if (got != region) {
		snprintf(err, errlen, "ライブラリが region を自分で取った (パッチの当たっていない DLL)");
		return -1;
	}
	if (pool)
		eprintf("ydkd-xnu: GPU: Shared pool %llu MB、物理番地 %#llx、%p、%s (ゲストに出したかは「reims-vgpu: pool:」の行)\n",
			(unsigned long long)(pool_len >> 20), (unsigned long long)pool_pa, pool, reserve ? "使う分だけコミット" : "丸ごとコミット");
	eprintf("ydkd-xnu: GPU: キャッシュの予算 %s MB、置き場 %s\n", getenv("REIMS_VGPU_MEMORY_BUDGET_MB"), getenv("REIMS_VGPU_CACHE_DIR"));
	if (hostfb_enabled())
		CloseHandle(CreateThread(NULL, 0, display_main, NULL, 0, NULL));
	return 0;
}

/* Reims の数 (degradation counts) と、前の呼びから 2〜60 秒なら pacing の行を書かせる (perf_mark) */
void hostgpu_write_counts(void)
{
	if (dev && p_write_counts)
		p_write_counts();
	hostgpu_pool_report();
	physmem_dev_report();
}

/*
 * プロセスを終える直前 (host_exit) に 1 回。Reims のスレッドと GPU の仕事を長くて ms まで待って止める。GPU のドライバーが作った
 * パイプラインのキャッシュ (reims-cache の pipelines-*) は、動いている間は大きさが倍になった時しか書かれず、残りはここで書かれる。
 * 呼ばずに ExitProcess すると、前に書いた後で作った分を起動のたびに作り直す。装置は放さない (ほかの CPU がまだ触りうる)
 */
void hostgpu_quiesce(unsigned ms)
{
	static volatile LONG once;
	if (!dev || InterlockedExchange(&once, 1))
		return;
	ULONGLONG t0 = GetTickCount64();
	p_quiesce_for_exit(ms); /* 装置が生きているので答えはいつも「いいえ」。待ちきれなかった時は DLL が warn を出す */
	eprintf("ydkd-xnu: GPU: Reims を止めてキャッシュを書いた (%llu ms)\n", (unsigned long long)(GetTickCount64() - t0));
}

void hostgpu_shutdown(void)
{
	if (!dev)
		return;
	p_release(dev);
	dev = NULL;
	int q = p_quiesce_for_exit(5000) & 0xff;
	eprintf("ydkd-xnu: GPU: 装置を放した (quiesce %s)\n", q ? "済" : "時間切れ");
}
