/*
 * SPDX-License-Identifier: MIT
 *
 * 画面 (ydkd-xnu の --fb=幅x高さ)。ゲストの物理メモリに framebuffer (32 ビットの画素、xRGB。メモリの中では B G R x
 * の順で、Windows の 32 ビットの DIB と同じ) を取り、Windows のウィンドウに約 30 回/秒で写す (GPU の画面は来た画ごと、
 * 最大約 60 回/秒)。arch 層は起動の画面
 * (boot_args の Video) としてカーネルに渡す (本物の Mac の EFI の framebuffer と同じ)。XNU の文字の画面 (-v) と、
 * IOGraphics の IONDRVFramebuffer (GPU の無い時に起動の画面を使う) がここに描く。
 * ウィンドウのキーボードとマウスの知らせは hostinput.c に渡す (host ops 版 19 の入力)
 */
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "hostfb.h"
#include "hostinput.h"
#include "hostdrop.h"
#include "hostseamless.h"
#include "elog.h"
#include "../xnu-arch/include/ydk_xnu/window.h"

static uint32_t fb_w, fb_h;
static uint64_t fb_pa;
static HANDLE fb_thread;
/*
 * GPU の画面 (--gpu。hostgpu.c がライブラリの read_display で読んだ写し、fb_w x fb_h の BGRA)。NULL なら起動の画面
 * (物理メモリの fb) を描く。WindowServer が GPU の framebuffer を開くと、起動の画面は描かれなくなる
 */
static const uint8_t *volatile gpu_pixels;
/* GPU の画が来た回数 (窓は数が変わった時だけ描き直す) */
static volatile LONG gpu_frames;

static HWND fb_hwnd;
static volatile LONG fb_disp_count = 1;
static volatile LONG fb_login_idx = -1; /* マルチディスプレイ起動時、最初に画が出た (=macOS メイン画面の) ディスプレイ */
#define WM_YDK_CURSOR (WM_APP + 1)

/*
 * 環境変数 YDK_GPU_HIRES=1: GPU の画が来たら、窓の 16 ms のタイマーを待たずにすぐ描き直させる (画を読む輪と描く輪が
 * 揃っていないと、最大 16 ms の遅れが足される)
 */
static int gpu_hires(void)
{
	static int v = -1;
	if (v < 0) {
		const char *e = getenv("YDK_GPU_HIRES");
		v = e && *e == '1';
	}
	return v;
}

/* GPU の画の大きさ (ゲストのモード。解像度を替えると fb_w x fb_h と違う)。画と大きさは錠で一緒に替える */
static SRWLOCK gpu_lock = SRWLOCK_INIT;
static uint32_t gpu_w, gpu_h;
static struct {
	const uint8_t *pixels;
	uint32_t w, h;
} disp_fb[HOSTFB_MAX_DISP];
static const void *fb_pixels(void);

void hostfb_set_display_count(uint32_t nd)
{
	if (nd < 1)
		nd = 1;
	if (nd > HOSTFB_MAX_DISP)
		nd = HOSTFB_MAX_DISP;
	InterlockedExchange(&fb_disp_count, (LONG)nd);
}

int hostfb_login_disp(void)
{
	LONG v = InterlockedCompareExchange(&fb_login_idx, 0, 0);
	return v >= 0 && v < HOSTFB_MAX_DISP ? (int)v : -1;
}

void hostfb_set_display_source(uint32_t idx, const uint8_t *pixels, uint32_t w, uint32_t h)
{
	if (idx >= HOSTFB_MAX_DISP)
		return;
	if (pixels)
		InterlockedCompareExchange(&fb_login_idx, (LONG)idx, -1);
	LONG active_d = InterlockedCompareExchange(&fb_login_idx, 0, 0);
	if (active_d < 0)
		active_d = 0;
	AcquireSRWLockExclusive(&gpu_lock);
	disp_fb[idx].pixels = pixels;
	disp_fb[idx].w = w;
	disp_fb[idx].h = h;
	if ((LONG)idx == active_d || (idx == 0 && !gpu_pixels)) {
		gpu_pixels = pixels;
		gpu_w = w;
		gpu_h = h;
	}
	ReleaseSRWLockExclusive(&gpu_lock);
	if ((LONG)idx == active_d) {
		InterlockedIncrement(&gpu_frames);
		if (pixels && fb_hwnd && gpu_hires() && IsWindowVisible(fb_hwnd))
			InvalidateRect(fb_hwnd, NULL, FALSE);
	}
	if (pixels)
		hostseamless_on_frame_disp(idx);
}

void hostfb_set_source_sized(const uint8_t *pixels, uint32_t w, uint32_t h)
{
	hostfb_set_display_source(0, pixels, w, h);
}

void hostfb_set_source(const uint8_t *pixels)
{
	hostfb_set_source_sized(pixels, fb_w, fb_h);
}

/* YDK_GPU_WINDOW=1: 画面は Reims の窓が出すので、こちらの窓を隠す (入力のファイルのタイマーと書き出しは動いたまま) */
void hostfb_hide(void)
{
	if (fb_hwnd)
		ShowWindowAsync(fb_hwnd, SW_HIDE);
}

void hostfb_show_desktop(int show)
{
	if (show) {
		/* シームレスからデスクトップ表示に戻す時は常に Display 0 (プライマリ) を見る */
		if (InterlockedCompareExchange(&fb_login_idx, 0, 0) != 0) {
			AcquireSRWLockExclusive(&gpu_lock);
			if (disp_fb[0].pixels) {
				InterlockedExchange(&fb_login_idx, 0);
				gpu_pixels = disp_fb[0].pixels;
				gpu_w = disp_fb[0].w;
				gpu_h = disp_fb[0].h;
			}
			ReleaseSRWLockExclusive(&gpu_lock);
		}
	}
	if (fb_hwnd)
		ShowWindowAsync(fb_hwnd, show ? SW_SHOW : SW_HIDE);
}

/* シームレスモード用: 指定ディスプレイの GPU フレームバッファから (gx, gy, gw, gh) を切り出して (dx, dy, dw, dh) へ描画 */
void hostfb_blit_crop_display(uint32_t idx, void *hdc, int dx, int dy, int dw, int dh, int gx, int gy, int gw, int gh, uint32_t disp_w, uint32_t disp_h)
{
	HDC dc = (HDC)hdc;
	if (!dc || idx >= HOSTFB_MAX_DISP || dw <= 0 || dh <= 0 || gw <= 0 || gh <= 0 || !disp_w || !disp_h)
		return;
	AcquireSRWLockShared(&gpu_lock);
	const uint8_t *base = disp_fb[idx].pixels ? disp_fb[idx].pixels : (idx == 0 ? (const uint8_t *)fb_pixels() : NULL);
	uint32_t sw = disp_fb[idx].pixels ? disp_fb[idx].w : (idx == 0 ? fb_w : 0);
	uint32_t sh = disp_fb[idx].pixels ? disp_fb[idx].h : (idx == 0 ? fb_h : 0);
	if (!base || !sw || !sh) {
		ReleaseSRWLockShared(&gpu_lock);
		RECT r = {dx, dy, dx + dw, dy + dh};
		FillRect(dc, &r, (HBRUSH)GetStockObject(BLACK_BRUSH));
		return;
	}
	/* ゲスト画面 [0, disp_w) x [0, disp_h) からはみ出した領域は描画先も同じ割合でクリップし、絶対に引き伸ばさない */
	int cx0 = gx < 0 ? 0 : gx;
	int cy0 = gy < 0 ? 0 : gy;
	int cx1 = (gx + gw) > (int)disp_w ? (int)disp_w : (gx + gw);
	int cy1 = (gy + gh) > (int)disp_h ? (int)disp_h : (gy + gh);
	if (cx1 <= cx0 || cy1 <= cy0) {
		ReleaseSRWLockShared(&gpu_lock);
		return;
	}
	int ddx = dx + (int)((int64_t)(cx0 - gx) * (int64_t)dw / (int64_t)gw);
	int ddy = dy + (int)((int64_t)(cy0 - gy) * (int64_t)dh / (int64_t)gh);
	int ddw = (int)((int64_t)(cx1 - cx0) * (int64_t)dw / (int64_t)gw);
	int ddh = (int)((int64_t)(cy1 - cy0) * (int64_t)dh / (int64_t)gh);
	if (ddw <= 0 || ddh <= 0) {
		ReleaseSRWLockShared(&gpu_lock);
		return;
	}
	int sx = (int)((int64_t)cx0 * (int64_t)sw / (int64_t)disp_w);
	int sy = (int)((int64_t)cy0 * (int64_t)sh / (int64_t)disp_h);
	int sx2 = (int)(((int64_t)cx1 * (int64_t)sw + (int64_t)disp_w - 1) / (int64_t)disp_w);
	int sy2 = (int)(((int64_t)cy1 * (int64_t)sh + (int64_t)disp_h - 1) / (int64_t)disp_h);
	if (sx < 0)
		sx = 0;
	if (sy < 0)
		sy = 0;
	if (sx2 > (int)sw)
		sx2 = (int)sw;
	if (sy2 > (int)sh)
		sy2 = (int)sh;
	int cw = sx2 - sx;
	int ch = sy2 - sy;
	if (cw <= 0 || ch <= 0) {
		ReleaseSRWLockShared(&gpu_lock);
		return;
	}
	/* 先頭行オフセットで top-down DIB の ySrc を常に 0 にする */
	const uint8_t *row_base = base + (size_t)sy * (size_t)sw * 4;
	BITMAPINFO bi = {0};
	bi.bmiHeader.biSize = sizeof bi.bmiHeader;
	bi.bmiHeader.biWidth = (LONG)sw;
	bi.bmiHeader.biHeight = -(LONG)ch;
	bi.bmiHeader.biPlanes = 1;
	bi.bmiHeader.biBitCount = 32;
	bi.bmiHeader.biCompression = BI_RGB;
	if (ddw == cw && ddh == ch) {
		SetDIBitsToDevice(dc, ddx, ddy, (DWORD)cw, (DWORD)ch, sx, 0, 0, (UINT)ch, row_base, &bi, DIB_RGB_COLORS);
	} else {
		/* HALFTONE はソフトウェアフィルタでホスト DWM を重くするため COLORONCOLOR を使用 */
		SetStretchBltMode(dc, COLORONCOLOR);
		StretchDIBits(dc, ddx, ddy, ddw, ddh, sx, 0, cw, ch, row_base, &bi, DIB_RGB_COLORS, SRCCOPY);
	}
	ReleaseSRWLockShared(&gpu_lock);
}

void hostfb_blit_crop(void *hdc, int dx, int dy, int dw, int dh, int gx, int gy, int gw, int gh, uint32_t disp_w, uint32_t disp_h)
{
	hostfb_blit_crop_display(0, hdc, dx, dy, dw, dh, gx, gy, gw, gh, disp_w, disp_h);
}

/* ---- YDK_HOST_CURSOR=1: ゲストのカーソルを Windows のカーソルとして出す (hostfb.h) ---- */
static SRWLOCK hc_lock = SRWLOCK_INIT;
static uint8_t *hc_rgba; /* 届いた形 (RGBA) */
static uint32_t hc_w, hc_h, hc_hx, hc_hy;
static volatile LONG hc_shown = 1, hc_shown_mask = 1, hc_dirty, hc_s_dirty;
static HCURSOR hc_cur;    /* fb_thread だけが触る */
static double hc_scale;   /* 作った時の倍率 */
static HCURSOR hc_s_cur;  /* seamless_main スレッドだけが触る */
static double hc_s_scale;

int hostfb_host_cursor(void)
{
	static int v = -1;
	if (v < 0) {
		const char *e = getenv("YDK_HOST_CURSOR");
		v = e && *e == '1';
	}
	return v;
}

void hostfb_cursor_glyph(const uint8_t *rgba, uint32_t w, uint32_t h, uint32_t hot_x, uint32_t hot_y)
{
	if (!hostfb_host_cursor() || !w || !h || w > 256 || h > 256)
		return;
	AcquireSRWLockExclusive(&hc_lock);
	uint8_t *p = realloc(hc_rgba, (size_t)w * h * 4);
	if (p) {
		hc_rgba = p;
		memcpy(hc_rgba, rgba, (size_t)w * h * 4);
		hc_w = w;
		hc_h = h;
		hc_hx = hot_x;
		hc_hy = hot_y;
	}
	ReleaseSRWLockExclusive(&hc_lock);
	InterlockedExchange(&hc_dirty, 1);
	InterlockedExchange(&hc_s_dirty, 1);
	if (fb_hwnd)
		PostMessageA(fb_hwnd, WM_YDK_CURSOR, 0, 0);
	hostseamless_on_cursor();
}

void hostfb_cursor_show_disp(uint32_t disp, int show)
{
	if (!hostfb_host_cursor() || disp >= HOSTFB_MAX_DISP)
		return;
	LONG bit = 1L << disp;
	LONG old, nv;
	do {
		old = hc_shown_mask;
		nv = show ? (old | bit) : (old & ~bit);
	} while (InterlockedCompareExchange(&hc_shown_mask, nv, old) != old);
	InterlockedExchange(&hc_shown, nv != 0 ? 1 : 0);
	if (fb_hwnd)
		PostMessageA(fb_hwnd, WM_YDK_CURSOR, 0, 0);
	hostseamless_on_cursor();
}

void hostfb_cursor_show(int show)
{
	hostfb_cursor_show_disp(0, show);
}

/* 届いた形から Windows のカーソルを作る (窓のスレッド)。窓が framebuffer と違う大きさなら、同じ倍率で拡大縮小する */
static HCURSOR hc_build(double scale)
{
	AcquireSRWLockShared(&hc_lock);
	if (!hc_rgba) {
		ReleaseSRWLockShared(&hc_lock);
		return NULL;
	}
	int w = (int)(hc_w * scale + 0.5), h = (int)(hc_h * scale + 0.5);
	w = w < 1 ? 1 : w > 256 ? 256 : w;
	h = h < 1 ? 1 : h > 256 ? 256 : h;
	BITMAPV5HEADER bh = {0};
	bh.bV5Size = sizeof bh;
	bh.bV5Width = w;
	bh.bV5Height = -h;
	bh.bV5Planes = 1;
	bh.bV5BitCount = 32;
	bh.bV5Compression = BI_BITFIELDS;
	bh.bV5RedMask = 0x00ff0000;
	bh.bV5GreenMask = 0x0000ff00;
	bh.bV5BlueMask = 0x000000ff;
	bh.bV5AlphaMask = 0xff000000;
	void *bits = NULL;
	HDC dc = GetDC(NULL);
	HBITMAP color = CreateDIBSection(dc, (BITMAPINFO *)&bh, DIB_RGB_COLORS, &bits, NULL, 0);
	ReleaseDC(NULL, dc);
	HBITMAP mask = CreateBitmap(w, h, 1, 1, NULL);
	HCURSOR c = NULL;
	if (color && mask && bits) {
		uint8_t *d = bits;
		for (int y = 0; y < h; y++)
			for (int x = 0; x < w; x++) {
				uint32_t sx = (uint32_t)(x / scale), sy = (uint32_t)(y / scale);
				sx = sx < hc_w ? sx : hc_w - 1;
				sy = sy < hc_h ? sy : hc_h - 1;
				const uint8_t *s = hc_rgba + ((size_t)sy * hc_w + sx) * 4;
				uint8_t *o = d + ((size_t)y * w + x) * 4;
				o[0] = s[2]; /* B */
				o[1] = s[1]; /* G */
				o[2] = s[0]; /* R */
				o[3] = s[3]; /* A (straight) */
			}
		ICONINFO ii = {FALSE, (DWORD)(hc_hx * scale + 0.5), (DWORD)(hc_hy * scale + 0.5), mask, color};
		c = (HCURSOR)CreateIconIndirect(&ii);
	}
	ReleaseSRWLockShared(&hc_lock);
	if (color)
		DeleteObject(color);
	if (mask)
		DeleteObject(mask);
	return c;
}

/* 窓のスレッド: 形が変わっていれば作り直し、マウスが窓の中なら今のカーソルにする */
static void hc_apply(HWND hw, int force)
{
	RECT rc;
	GetClientRect(hw, &rc);
	uint32_t srcw = gpu_pixels && gpu_w ? gpu_w : fb_w;
	double scale = srcw ? (double)rc.right / (double)srcw : 1.0;
	if (scale <= 0)
		scale = 1.0;
	if (InterlockedExchange(&hc_dirty, 0) || scale != hc_scale || !hc_cur) {
		HCURSOR n = hc_build(scale);
		static int logged;
		if (logged++ < 6)
			eprintf("ydkd-xnu: ホストのカーソル: 形 %ux%u、ホットスポット (%u,%u)、倍率 %.2f、Windows のカーソル %s\n", hc_w, hc_h, hc_hx,
				hc_hy, scale, n ? "作れた" : "作れない");
		if (n) {
			HCURSOR old = hc_cur;
			hc_cur = n;
			hc_scale = scale;
			if (old)
				DestroyCursor(old);
		}
	}
	POINT p;
	if (!force && !(GetCursorPos(&p) && WindowFromPoint(p) == hw && ScreenToClient(hw, &p) && p.x >= 0 && p.y >= 0 &&
			p.x < rc.right && p.y < rc.bottom))
		return;
	/* 形がまだ届いていなければ矢印 (見えなくしない) */
	SetCursor(!hc_shown ? NULL : hc_cur ? hc_cur : LoadCursor(NULL, IDC_ARROW));
}

/* シームレス窓スレッド専用: ホストカーソルを適用 (YDK_HOST_CURSOR=1 時) */
int hostfb_apply_host_cursor(double scale)
{
	if (!hostfb_host_cursor() || !gpu_pixels)
		return 0;
	if (scale <= 0.0)
		scale = 1.0;
	if (InterlockedExchange(&hc_s_dirty, 0) || scale != hc_s_scale || !hc_s_cur) {
		HCURSOR n = hc_build(scale);
		if (n) {
			HCURSOR old = hc_s_cur;
			hc_s_cur = n;
			hc_s_scale = scale;
			if (old)
				DestroyCursor(old);
		}
	}
	SetCursor(!hc_shown ? NULL : hc_s_cur ? hc_s_cur : LoadCursor(NULL, IDC_ARROW));
	return 1;
}

static const void *fb_pixels(void)
{
	const uint8_t *g = gpu_pixels;
	return g ? (const void *)g : (const void *)(uintptr_t)(YDK_PHYSMAP_BASE + fb_pa);
}

int hostfb_parse(const char *spec, char *err, size_t errlen)
{
	unsigned w = 0, h = 0;
	if (sscanf(spec, "%ux%u", &w, &h) != 2 || w < 320 || h < 200 || w > 7680 || h > 4320) {
		snprintf(err, errlen, "--fb は 幅x高さ (例 1280x800)");
		return -1;
	}
	fb_w = w;
	fb_h = h;
	return 0;
}

int hostfb_enabled(void)
{
	return fb_w != 0;
}

uint64_t hostfb_size(void)
{
	return ((uint64_t)fb_w * fb_h * 4 + 0xfff) & ~0xfffull;
}

/*
 * 物理メモリに取る画面の領域 (VRAM の役)。IOGraphicsFamily は WindowServer に VRAM を写すとき、画面そのものより
 * 広い範囲 (切りのよい大きさ) を写す。画面をメモリの一番上にぴったり置くと、その先が物理メモリの外に出てホストが
 * 写せず panic した。2 のべき乗 (16MB 以上) に切り上げ、画面はその先頭に置く
 */
uint64_t hostfb_region_size(void)
{
	uint64_t r = 16ull << 20;
	while (r < hostfb_size())
		r <<= 1;
	return r;
}

void hostfb_set_pa(uint64_t pa)
{
	fb_pa = pa;
}

void hostfb_info(uint64_t *pa, uint32_t *w, uint32_t *h, uint32_t *rowbytes)
{
	*pa = fb_pa;
	*w = fb_w;
	*h = fb_h;
	*rowbytes = fb_w * 4;
}

static void dump_periodic(unsigned sec);

/* iOS の窓を閉じる。1 回目はシステム終了を頼み、それで終わらない時のために、2 回目からは強制終了も選べる */
static void close_ios(HWND hw)
{
	static int asked;
	if (asked) {
		if (MessageBoxW(hw,
				L"iOS はまだシステム終了の途中です。待たずに強制終了しますか？\n\n"
				L"強制終了すると、保存の途中だったデータが失われることがあります",
				L"yadokari-xnu", MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) == IDYES)
			host_force_off();
		return;
	}
	int r = MessageBoxW(hw,
			    L"iOS をシステム終了しますか？\n\n"
			    L"はい: システム終了 (終わると、この窓も閉じます)\n"
			    L"いいえ: 窓をしまう (iOS は動いたまま)",
			    L"yadokari-xnu", MB_YESNOCANCEL | MB_ICONQUESTION | MB_DEFBUTTON1);
	if (r == IDYES) {
		asked = 1; /* 頼めなかった時も、次は強制終了を選べる */
		SetWindowTextW(hw, hostinput_request_shutdown()
				       ? L"yadokari-xnu (システム終了中…)"
				       : L"yadokari-xnu (システム終了を頼めません。もう一度閉じると強制終了できます)");
	} else if (r == IDNO) {
		ShowWindow(hw, SW_MINIMIZE);
	}
}

static LRESULT CALLBACK fb_proc(HWND hw, UINT msg, WPARAM wp, LPARAM lp)
{
	/*
	 * macOS は USB タブレットの絶対座標 (0..32767) を常に「カーソルが現在乗っている単一ディスプレイ」に写すため、
	 * 1 枚表示のログイン画面では通常の hostinput_message() (0..cw → 0..32767) がそのまま 1:1 で一致する。
	 */
	if (hostdrop_message(hw, msg, wp, lp) || hostinput_message(hw, msg, wp, lp))
		return 0;
	switch (msg) {
	case WM_SETCURSOR:
		/* YDK_HOST_CURSOR=1: GPU の画面の上では、ゲストのカーソルの形を Windows のカーソルとして出す */
		if (hostfb_host_cursor() && gpu_pixels && LOWORD(lp) == HTCLIENT) {
			hc_apply(hw, 1);
			return TRUE;
		}
		break;
	case WM_YDK_CURSOR:
		if (gpu_pixels)
			hc_apply(hw, 0);
		return 0;
	case WM_TIMER:
		if (wp == 2) {
			static unsigned n;
			const char *every = getenv("YDK_FB_DUMP_EVERY");
			n++;
			dump_periodic(n * (unsigned)atoi(every ? every : "0"));
			return 0;
		}
		if (!IsWindowVisible(hw))
			return 0;
		{
			static LONG seen = -1;
			static unsigned tick;
			tick++;
			LONG f = gpu_frames;
			if (gpu_pixels ? f != seen : (tick & 1) == 0) {
				seen = f;
				InvalidateRect(hw, NULL, FALSE);
			}
		}
		return 0;
	case WM_PAINT: {
		PAINTSTRUCT ps;
		HDC dc = BeginPaint(hw, &ps);
		LONG d = InterlockedCompareExchange(&fb_login_idx, 0, 0);
		if (d < 0 || d >= HOSTFB_MAX_DISP)
			d = 0;
		AcquireSRWLockShared(&gpu_lock);
		const void *src = disp_fb[d].pixels ? (const void *)disp_fb[d].pixels : fb_pixels();
		uint32_t sw = disp_fb[d].pixels ? disp_fb[d].w : (gpu_pixels ? gpu_w : fb_w);
		uint32_t sh = disp_fb[d].pixels ? disp_fb[d].h : (gpu_pixels ? gpu_h : fb_h);
		RECT rc;
		GetClientRect(hw, &rc);
		if (!src || !sw || !sh) {
			FillRect(dc, &rc, (HBRUSH)GetStockObject(BLACK_BRUSH));
		} else {
			BITMAPINFO bi = {0};
			bi.bmiHeader.biSize = sizeof bi.bmiHeader;
			bi.bmiHeader.biWidth = (LONG)sw;
			bi.bmiHeader.biHeight = -(LONG)sh; /* 上から下へ */
			bi.bmiHeader.biPlanes = 1;
			bi.bmiHeader.biBitCount = 32;
			bi.bmiHeader.biCompression = BI_RGB;
			if (rc.right == (LONG)sw && rc.bottom == (LONG)sh) {
				SetDIBitsToDevice(dc, 0, 0, sw, sh, 0, 0, 0, sh, src, &bi, DIB_RGB_COLORS);
			} else {
				/* HALFTONE は 4K 等でホスト DWM を重くするため COLORONCOLOR を使用 */
				SetStretchBltMode(dc, COLORONCOLOR);
				StretchDIBits(dc, 0, 0, rc.right, rc.bottom, 0, 0, (int)sw, (int)sh, src, &bi, DIB_RGB_COLORS, SRCCOPY);
			}
		}
		ReleaseSRWLockShared(&gpu_lock);
		EndPaint(hw, &ps);
		return 0;
	}
	case WM_CLOSE: {
		/*
		 * 閉じる: ゲストのシステム終了を頼むか、最小化するか (前は最小化だけで、止めるにはコンソールの Ctrl-C か
		 * プロセスを殺すしかなく、ファイルシステムを書き出さないまま止まった)。システム終了はゲストが電源を切ると
		 * ydkd-xnu も終わる (終了コード 11)
		 */
		if (hostinput_is_ios()) {
			close_ios(hw);
			return 0;
		}
		int r = MessageBoxW(hw,
				    L"macOS をシステム終了しますか？\n\n"
				    L"はい: システム終了 (開いているアプリを終わらせてから電源を切る)\n"
				    L"いいえ: 窓をしまう (macOS は動いたまま)\n\n"
				    L"ログイン画面では効かないので、右上の電源のボタンから「システム終了」を選んでください",
				    L"yadokari-xnu", MB_YESNOCANCEL | MB_ICONQUESTION | MB_DEFBUTTON1);
		if (r == IDYES) {
			SetWindowTextW(hw, L"yadokari-xnu (システム終了中…)");
			hostinput_request_shutdown();
		} else if (r == IDNO) {
			ShowWindow(hw, SW_MINIMIZE);
		}
		return 0;
	}
	}
	return DefWindowProcA(hw, msg, wp, lp);
}

static DWORD WINAPI fb_main(LPVOID arg)
{
	(void)arg;
	WNDCLASSA wc = {0};
	wc.lpfnWndProc = fb_proc;
	wc.hInstance = GetModuleHandleA(NULL);
	wc.lpszClassName = "ydkfb";
	wc.hCursor = LoadCursor(NULL, IDC_ARROW);
	RegisterClassA(&wc);

	/* 初期・ログイン時は常にプライマリモニタに 1 枚だけ開く (マルチディスプレイ展開はシームレス開始後) */
	RECT wa = {0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN)};
	SystemParametersInfoA(SPI_GETWORKAREA, 0, &wa, 0);
	int maxw = (int)((wa.right - wa.left) * 0.80);
	int maxh = (int)((wa.bottom - wa.top) * 0.80);
	int cw = (int)fb_w, ch = (int)fb_h;
	if (maxw > 320 && maxh > 200 && (cw > maxw || ch > maxh)) {
		double sx = (double)maxw / (double)cw;
		double sy = (double)maxh / (double)ch;
		double sc = sx < sy ? sx : sy;
		if (sc > 0.1) {
			cw = (int)(cw * sc + 0.5);
			ch = (int)(ch * sc + 0.5);
		}
	}
	RECT r = {0, 0, cw, ch};
	AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, FALSE);
	int ww = r.right - r.left, wh = r.bottom - r.top;
	int px = wa.left + (wa.right - wa.left - ww) / 2;
	int py = wa.top + (wa.bottom - wa.top - wh) / 2;

	const char *minimized = getenv("YDK_FB_MINIMIZED");
	int min = minimized && atoi(minimized) > 0;
	fb_hwnd = CreateWindowExA(0, "ydkfb", "yadokari-xnu", WS_OVERLAPPEDWINDOW | (min ? 0 : WS_VISIBLE), px,
				  py, ww, wh, NULL, NULL, wc.hInstance, NULL);
	if (!fb_hwnd)
		return 1;
	if (min)
		ShowWindow(fb_hwnd, SW_SHOWMINNOACTIVE);
	SetTimer(fb_hwnd, 1, 16, NULL);
	const char *every = getenv("YDK_FB_DUMP_EVERY");
	if (every && atoi(every) > 0)
		SetTimer(fb_hwnd, 2, (UINT)atoi(every) * 1000, NULL);
	hostinput_test_start(fb_hwnd);
	hostdrop_start(fb_hwnd);
	MSG m;
	while (GetMessageA(&m, NULL, 0, 0) > 0) {
		TranslateMessage(&m);
		DispatchMessageA(&m);
	}
	return 0;
}

void hostfb_start(void)
{
	if (!fb_w || fb_thread)
		return;
	fb_thread = CreateThread(NULL, 0, fb_main, NULL, 0, NULL);
}

/* 画の写し。ファイルに書くのは遅い (12 MB で 150 ms ほど) ので、錠を持つのは写す間だけにする */
struct shot {
	char path[MAX_PATH * 2];
	uint32_t w, h;
	uint8_t px[];
};

static struct shot *shot_take(const char *path)
{
	AcquireSRWLockShared(&gpu_lock);
	uint32_t sw = gpu_pixels ? gpu_w : fb_w, sh = gpu_pixels ? gpu_h : fb_h;
	const void *src = fb_pixels();
	struct shot *s = src ? malloc(sizeof *s + (size_t)sw * sh * 4) : NULL;
	if (s) {
		s->w = sw;
		s->h = sh;
		memcpy(s->px, src, (size_t)sw * sh * 4);
	}
	ReleaseSRWLockShared(&gpu_lock);
	if (s)
		snprintf(s->path, sizeof s->path, "%s", path);
	return s;
}

static void shot_write(const struct shot *s)
{
	FILE *f = fopen(s->path, "wb");
	if (!f)
		return;
	uint32_t img = s->w * s->h * 4;
	BITMAPFILEHEADER fh = {0};
	BITMAPINFOHEADER ih = {0};
	fh.bfType = 0x4d42;
	fh.bfOffBits = sizeof fh + sizeof ih;
	fh.bfSize = fh.bfOffBits + img;
	ih.biSize = sizeof ih;
	ih.biWidth = (LONG)s->w;
	ih.biHeight = -(LONG)s->h;
	ih.biPlanes = 1;
	ih.biBitCount = 32;
	ih.biCompression = BI_RGB;
	fwrite(&fh, sizeof fh, 1, f);
	fwrite(&ih, sizeof ih, 1, f);
	fwrite(s->px, 1, img, f);
	fclose(f);
}

/* 画面を BMP に書く (YDK_FB_DUMP=ファイル。XNU が止まった時に ydkd-xnu が呼ぶ。画面を見ずに確かめるため) */
void hostfb_dump(void)
{
	const char *path = getenv("YDK_FB_DUMP");
	if (!fb_w || !path || !*path)
		return;
	struct shot *s = shot_take(path);
	if (s)
		shot_write(s);
	free(s);
}

static volatile LONG shot_busy;

static DWORD WINAPI shot_main(LPVOID arg)
{
	shot_write(arg);
	free(arg);
	InterlockedExchange(&shot_busy, 0);
	return 0;
}

/*
 * 途中の画面 (YDK_FB_DUMP_EVERY=秒): YDK_FB_DUMP のファイル名の .bmp の前に -<経った秒> を付けて、その秒ごとに書く
 * (起動の途中の画面を後で見るため)。窓のスレッドから呼ばれるので、書くのは別のスレッドに任せる (ここで書くと、そのたびに絵が
 * 止まって見えた)。前の分をまだ書いていれば、その回は飛ばす
 */
static void dump_periodic(unsigned sec)
{
	const char *path = getenv("YDK_FB_DUMP");
	if (!fb_w || !path || !*path)
		return;
	char p[MAX_PATH * 2];
	const char *dot = strrchr(path, '.');
	size_t base = dot ? (size_t)(dot - path) : strlen(path);
	snprintf(p, sizeof p, "%.*s-%03u.bmp", (int)base, path, sec);
	if (InterlockedCompareExchange(&shot_busy, 1, 0) != 0)
		return;
	struct shot *s = shot_take(p);
	if (!s || !QueueUserWorkItem(shot_main, s, WT_EXECUTELONGFUNCTION)) {
		free(s);
		InterlockedExchange(&shot_busy, 0);
	}
}
