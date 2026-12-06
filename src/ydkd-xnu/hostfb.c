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

void hostfb_set_source_sized(const uint8_t *pixels, uint32_t w, uint32_t h)
{
	AcquireSRWLockExclusive(&gpu_lock);
	gpu_pixels = pixels;
	gpu_w = w;
	gpu_h = h;
	ReleaseSRWLockExclusive(&gpu_lock);
	InterlockedIncrement(&gpu_frames);
	if (pixels && fb_hwnd && gpu_hires())
		InvalidateRect(fb_hwnd, NULL, FALSE);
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

/* ---- YDK_HOST_CURSOR=1: ゲストのカーソルを Windows のカーソルとして出す (hostfb.h) ---- */
static SRWLOCK hc_lock = SRWLOCK_INIT;
static uint8_t *hc_rgba; /* 届いた形 (RGBA) */
static uint32_t hc_w, hc_h, hc_hx, hc_hy;
static volatile LONG hc_shown = 1, hc_dirty;
static HCURSOR hc_cur;  /* 窓のスレッドだけが触る */
static double hc_scale; /* 作った時の倍率 */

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
	if (fb_hwnd)
		PostMessageA(fb_hwnd, WM_YDK_CURSOR, 0, 0);
}

void hostfb_cursor_show(int show)
{
	if (!hostfb_host_cursor())
		return;
	InterlockedExchange(&hc_shown, show ? 1 : 0);
	if (fb_hwnd)
		PostMessageA(fb_hwnd, WM_YDK_CURSOR, 0, 0);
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

static LRESULT CALLBACK fb_proc(HWND hw, UINT msg, WPARAM wp, LPARAM lp)
{
	if (hostinput_message(hw, msg, wp, lp))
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
		{
			/*
			 * 16 ms ごと。GPU の画面は新しい画が来た時だけ描き直す (同じ画を描かない)。起動の画面 (物理メモリの fb) は
			 * 変わったかが分からないので、2 回に 1 回 (約 30 回/秒。前と同じ)
			 */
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
		/* GPU の画はその大きさ (ゲストのモード) で、起動の画面は fb_w x fb_h で描く */
		AcquireSRWLockShared(&gpu_lock);
		const void *src = fb_pixels();
		uint32_t sw = gpu_pixels ? gpu_w : fb_w, sh = gpu_pixels ? gpu_h : fb_h;
		BITMAPINFO bi = {0};
		bi.bmiHeader.biSize = sizeof bi.bmiHeader;
		bi.bmiHeader.biWidth = (LONG)sw;
		bi.bmiHeader.biHeight = -(LONG)sh; /* 上から下へ */
		bi.bmiHeader.biPlanes = 1;
		bi.bmiHeader.biBitCount = 32;
		bi.bmiHeader.biCompression = BI_RGB;
		RECT rc;
		GetClientRect(hw, &rc);
		if (rc.right == (LONG)sw && rc.bottom == (LONG)sh) {
			/* 等倍: 拡大縮小なしで写す (HALFTONE は CPU で重い) */
			SetDIBitsToDevice(dc, 0, 0, sw, sh, 0, 0, 0, sh, src, &bi, DIB_RGB_COLORS);
		} else {
			/* 縮める時だけ HALFTONE (間引きで文字が潰れないように)。広げる時は COLORONCOLOR で足りる */
			int shrink = rc.right < (LONG)sw || rc.bottom < (LONG)sh;
			SetStretchBltMode(dc, shrink ? HALFTONE : COLORONCOLOR);
			if (shrink)
				SetBrushOrgEx(dc, 0, 0, NULL);
			StretchDIBits(dc, 0, 0, rc.right, rc.bottom, 0, 0, (int)sw, (int)sh, src, &bi, DIB_RGB_COLORS, SRCCOPY);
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
	RECT r = {0, 0, (LONG)fb_w, (LONG)fb_h};
	AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, FALSE);
	/* YDK_FB_MINIMIZED=1: 最小化して前に出さずに開く (試験の起動が利用者の画面を邪魔しないように。入力は YDK_INPUT_FILE で) */
	const char *minimized = getenv("YDK_FB_MINIMIZED");
	int min = minimized && atoi(minimized) > 0;
	HWND hw = CreateWindowExA(0, "ydkfb", "yadokari-xnu", WS_OVERLAPPEDWINDOW | (min ? 0 : WS_VISIBLE), CW_USEDEFAULT,
				  CW_USEDEFAULT, r.right - r.left, r.bottom - r.top, NULL, NULL, wc.hInstance, NULL);
	if (!hw)
		return 1;
	fb_hwnd = hw;
	if (min)
		ShowWindow(hw, SW_SHOWMINNOACTIVE);
	SetTimer(hw, 1, 16, NULL);
	const char *every = getenv("YDK_FB_DUMP_EVERY");
	if (every && atoi(every) > 0)
		SetTimer(hw, 2, (UINT)atoi(every) * 1000, NULL);
	hostinput_test_start(hw);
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

static void dump_to(const char *path)
{
	FILE *f = fopen(path, "wb");
	if (!f)
		return;
	AcquireSRWLockShared(&gpu_lock);
	uint32_t sw = gpu_pixels ? gpu_w : fb_w, sh = gpu_pixels ? gpu_h : fb_h;
	uint32_t img = sw * sh * 4;
	BITMAPFILEHEADER fh = {0};
	BITMAPINFOHEADER ih = {0};
	fh.bfType = 0x4d42;
	fh.bfOffBits = sizeof fh + sizeof ih;
	fh.bfSize = fh.bfOffBits + img;
	ih.biSize = sizeof ih;
	ih.biWidth = (LONG)sw;
	ih.biHeight = -(LONG)sh;
	ih.biPlanes = 1;
	ih.biBitCount = 32;
	ih.biCompression = BI_RGB;
	fwrite(&fh, sizeof fh, 1, f);
	fwrite(&ih, sizeof ih, 1, f);
	fwrite(fb_pixels(), 1, img, f);
	ReleaseSRWLockShared(&gpu_lock);
	fclose(f);
}

/* 画面を BMP に書く (YDK_FB_DUMP=ファイル。XNU が止まった時に ydkd-xnu が呼ぶ。画面を見ずに確かめるため) */
void hostfb_dump(void)
{
	const char *path = getenv("YDK_FB_DUMP");
	if (!fb_w || !path || !*path)
		return;
	dump_to(path);
}

/*
 * 途中の画面 (YDK_FB_DUMP_EVERY=秒): YDK_FB_DUMP のファイル名の .bmp の前に -<経った秒> を付けて、その秒ごとに書く
 * (起動の途中の画面を後で見るため)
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
	dump_to(p);
}
