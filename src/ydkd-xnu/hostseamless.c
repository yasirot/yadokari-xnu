/*
 * SPDX-License-Identifier: MIT
 *
 * ydkd-xnu: シームレスモード (YDK_SEAMLESS=1)。
 * macOS をバックグラウンド (headless マルチディスプレイ GPU) で動かし、ゲストの ydkclip が報告する
 * 個別ウィンドウ矩形を各ディスプレイの GPU フレームバッファから切り出して Windows のネイティブウィンドウ
 * として直接表示する (Parallels Coherence / WSLg 方式)。
 *
 * - マルチモニタ & Per-Monitor HiDPI 対応:
 *   Windows の各モニタ (例: 4K 150% HiDPI + WQHD 100% 等倍) を検出し、ゲストへ MONITORS コマンドで
 *   物理解像度・DPI・相対配置を通知して macOS 側の各ディスプレイを最適解像度 (HiDPI / 等倍) に自動設定する。
 *   各モニタに macOS メニューバーを出し、モニタを跨いだウィンドウ移動・ドラッグ・入力も完全連動する。
 */
#include <windows.h>
#include <windowsx.h>
#include <shellapi.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include "hostseamless.h"
#include "seamless_proto.h"
#include "hostfb.h"
#include "hostinput.h"
#include "elog.h"

#define WM_SEAMLESS_SNAP   (WM_APP + 10)
#define WM_SEAMLESS_FRAME  (WM_APP + 11)
#define WM_SEAMLESS_CURSOR (WM_APP + 12)
#define WM_SEAMLESS_TRAY   (WM_APP + 13)
#define WM_SEAMLESS_QUIT   (WM_APP + 14)

#define TRAY_UID 0x5944

enum {
	IDM_OPEN_SAFARI = 1001,
	IDM_OPEN_TERMINAL,
	IDM_OPEN_FINDER,
	IDM_OPEN_XCODE,
	IDM_OPEN_APPSTORE,
	IDM_OPEN_SETTINGS,
	IDM_SYNC_MONITORS,
	IDM_TOGGLE_MENUBAR,
	IDM_TOGGLE_MODE,
	IDM_SHUTDOWN,
};

struct host_mon {
	int      x, y, w, h;     /* 物理解像度フル矩形 (Per-Monitor DPI v2) */
	int      wx, wy, ww, wh; /* 作業領域 (タスクバー除く) */
	uint32_t dpi;            /* モニタ DPI (96=100%, 144=150%, 192=200%) */
	int      primary;
};

struct swin_slot {
	uint32_t wid;
	int32_t  pid;
	int32_t  layer;
	uint32_t flags;
	int32_t  gx, gy, gw, gh; /* ゲスト論理グローバル座標 */
	int      wx, wy, ww, wh; /* Windows 物理スクリーン座標 */
	int      mon_idx;        /* 主所属モニタ index */
	uint32_t disp_mask;      /* 交差している macOS ディスプレイのビットマスク */
	HWND     hwnd;
	char     owner[48];
	char     title[80];
	int      seen;
};

static int g_enabled = -1;
static volatile LONG g_active;
static volatile LONG g_guest_seen;
static volatile LONG g_frame_pend;
static volatile LONG g_dirty_disp_mask;
static volatile LONG g_app_disp_mask;
static volatile LONG g_bar_disp_mask;
static volatile LONG g_snap_gen;
static volatile LONG g_snap_pend;
static volatile LONG g_guest_cursor_disp = -1;
static uint64_t g_last_warp_ms;

static SRWLOCK g_snap_lock = SRWLOCK_INIT;
static struct ydk_seamless_snap g_snap;

/* ホスト → ゲストのコマンドキュー */
#define CMD_Q_MAX 32
static SRWLOCK g_cmd_lock = SRWLOCK_INIT;
static char g_cmd_q[CMD_Q_MAX][YDK_SEAMLESS_CMD_MAX];
static unsigned g_cmd_head, g_cmd_n;

static HANDLE g_thread;
static volatile HWND g_ctrl_hwnd;
static NOTIFYICONDATAW g_nid;
static int g_tray_added;

/* UI スレッド専用状態 */
static struct host_mon g_mons[YDK_SEAMLESS_MAX_DISP];
static int g_nmons;
static struct ydk_seamless_disp g_disps[YDK_SEAMLESS_MAX_DISP];
static int g_ndisps;
static int32_t g_vmin_x, g_vmin_y, g_vmax_x = 1280, g_vmax_y = 800; /* 全 macOS ディスプレイの論理包含矩形 */

static struct swin_slot g_slots[YDK_SEAMLESS_MAX_WIN];
static int g_nslots;
static HWND g_menubar_hwnd[YDK_SEAMLESS_MAX_DISP];
static RECT g_menubar_rc[YDK_SEAMLESS_MAX_DISP];
static HWND g_last_order[YDK_SEAMLESS_MAX_WIN];
static int g_last_n_order;
static int g_show_menubar = 1;
static int g_mode_seamless = 1;
static uint32_t g_mouse_buttons;
static int32_t g_front_pid;

/* Windows 11 DWM 角丸 & shcore GetDpiForMonitor (動的ロード) */
typedef HRESULT(WINAPI *pfn_DwmSetWindowAttribute)(HWND, DWORD, LPCVOID, DWORD);
typedef HRESULT(WINAPI *pfn_GetDpiForMonitor)(HMONITOR, int, UINT *, UINT *);
static pfn_DwmSetWindowAttribute g_dwm_set_attr;
static pfn_GetDpiForMonitor g_get_mon_dpi;

static void init_dyn_apis(void)
{
	HMODULE dwm = LoadLibraryA("dwmapi.dll");
	if (dwm)
		g_dwm_set_attr = (pfn_DwmSetWindowAttribute)(void *)GetProcAddress(dwm, "DwmSetWindowAttribute");
	HMODULE shc = LoadLibraryA("shcore.dll");
	if (shc)
		g_get_mon_dpi = (pfn_GetDpiForMonitor)(void *)GetProcAddress(shc, "GetDpiForMonitor");
}

static void apply_rounded_corners(HWND hw, int ww, int wh, int normal, double scale)
{
	if (!normal)
		return;
	if (g_dwm_set_attr) {
		DWORD pref = 2; /* DWMWCP_ROUND */
		if (SUCCEEDED(g_dwm_set_attr(hw, 33 /* DWMWA_WINDOW_CORNER_PREFERENCE */, &pref, sizeof pref)))
			return; /* Win11 のハードウェア DWM 角丸が使えた場合は重い SetWindowRgn を呼ばない */
	}
	int r = (int)(20.0 * scale + 0.5);
	if (r < 12)
		r = 12;
	if (r > 36)
		r = 36;
	HRGN rgn = CreateRoundRectRgn(0, 0, ww + 1, wh + 1, r, r);
	if (rgn)
		SetWindowRgn(hw, rgn, TRUE);
}

int hostseamless_enabled(void)
{
	if (g_enabled < 0) {
		const char *e = getenv("YDK_SEAMLESS");
		g_enabled = e && *e == '1';
	}
	return g_enabled;
}

int hostseamless_active(void)
{
	return __atomic_load_n(&g_active, __ATOMIC_ACQUIRE) != 0;
}

static void push_cmd(const char *cmd)
{
	if (!cmd || !*cmd)
		return;
	AcquireSRWLockExclusive(&g_cmd_lock);
	if (g_cmd_n >= CMD_Q_MAX) {
		g_cmd_head = (g_cmd_head + 1) % CMD_Q_MAX;
		g_cmd_n--;
	}
	unsigned idx = (g_cmd_head + g_cmd_n) % CMD_Q_MAX;
	snprintf(g_cmd_q[idx], sizeof g_cmd_q[idx], "%s", cmd);
	g_cmd_n++;
	ReleaseSRWLockExclusive(&g_cmd_lock);
}

int64_t hostseamless_pop_cmd(char *buf, uint64_t cap)
{
	if (!hostseamless_enabled())
		return -1;
	if (!buf || cap == 0)
		return 0;
	buf[0] = 0;
	AcquireSRWLockExclusive(&g_cmd_lock);
	if (g_cmd_n == 0) {
		ReleaseSRWLockExclusive(&g_cmd_lock);
		return 0;
	}
	snprintf(buf, (size_t)cap, "%s", g_cmd_q[g_cmd_head]);
	g_cmd_head = (g_cmd_head + 1) % CMD_Q_MAX;
	g_cmd_n--;
	ReleaseSRWLockExclusive(&g_cmd_lock);
	return 1;
}

static void push_monitors_cmd(void)
{
	if (g_nmons <= 0)
		return;
	char cmd[YDK_SEAMLESS_CMD_MAX];
	int n = snprintf(cmd, sizeof cmd, "MONITORS %d", g_nmons);
	for (int i = 0; i < g_nmons && n > 0 && n < (int)sizeof cmd - 40; i++) {
		n += snprintf(cmd + n, sizeof cmd - (size_t)n, " %d:%dx%d@%u:%d,%d",
			      i, g_mons[i].w, g_mons[i].h, g_mons[i].dpi, g_mons[i].x, g_mons[i].y);
	}
	push_cmd(cmd);
	eprintf("ydkd-xnu: シームレス: ゲストへモニタ構成を通知 (%s)\n", cmd);
}

int64_t hostseamless_update(const void *buf, uint64_t len)
{
	if (!hostseamless_enabled() || !buf)
		return -1;
	const size_t hdr_sz = offsetof(struct ydk_seamless_snap, wins);
	if (len < hdr_sz)
		return -1;
	const struct ydk_seamless_snap *in = (const struct ydk_seamless_snap *)buf;
	if (in->magic != YDK_SEAMLESS_MAGIC || in->version != YDK_SEAMLESS_VERSION)
		return -1;
	uint32_t cnt = in->count;
	if (cnt > YDK_SEAMLESS_MAX_WIN)
		cnt = YDK_SEAMLESS_MAX_WIN;
	if (len < hdr_sz + (size_t)cnt * sizeof(struct ydk_seamless_win))
		return -1;

	AcquireSRWLockExclusive(&g_snap_lock);
	memcpy(&g_snap, in, hdr_sz);
	g_snap.count = cnt;
	if (cnt)
		memcpy(g_snap.wins, in->wins, (size_t)cnt * sizeof(struct ydk_seamless_win));
	ReleaseSRWLockExclusive(&g_snap_lock);

	if (InterlockedExchange(&g_guest_seen, 1) == 0) {
		eprintf("ydkd-xnu: シームレス: ゲストの Aqua セッションに接続 (ディスプレイ %u 画面、ウィンドウ %u 個)\n",
			in->disp_count ? in->disp_count : 1, cnt);
		push_monitors_cmd();
	}
	if (InterlockedExchange(&g_snap_pend, 1) == 0 && g_ctrl_hwnd)
		PostMessageW(g_ctrl_hwnd, WM_SEAMLESS_SNAP, 0, 0);
	return 0;
}

void hostseamless_on_frame_disp(uint32_t disp)
{
	if (!hostseamless_active() || !g_ctrl_hwnd || disp >= YDK_SEAMLESS_MAX_DISP)
		return;
	InterlockedOr(&g_dirty_disp_mask, (LONG)(1u << disp));
	if (InterlockedExchange(&g_frame_pend, 1) == 0)
		PostMessageW(g_ctrl_hwnd, WM_SEAMLESS_FRAME, 0, 0);
}

void hostseamless_on_frame(void)
{
	if (!hostseamless_active() || !g_ctrl_hwnd)
		return;
	InterlockedOr(&g_dirty_disp_mask, 0x0f);
	if (InterlockedExchange(&g_frame_pend, 1) == 0)
		PostMessageW(g_ctrl_hwnd, WM_SEAMLESS_FRAME, 0, 0);
}

uint32_t hostseamless_disp_mask(void)
{
	return (uint32_t)__atomic_load_n(&g_app_disp_mask, __ATOMIC_ACQUIRE);
}

uint32_t hostseamless_bar_mask(void)
{
	return (uint32_t)__atomic_load_n(&g_bar_disp_mask, __ATOMIC_ACQUIRE);
}

uint32_t hostseamless_snap_gen(void)
{
	return (uint32_t)__atomic_load_n(&g_snap_gen, __ATOMIC_ACQUIRE);
}

void hostseamless_on_cursor(void)
{
	if (!hostseamless_active() || !g_ctrl_hwnd)
		return;
	PostMessageW(g_ctrl_hwnd, WM_SEAMLESS_CURSOR, 0, 0);
}

void hostseamless_set_guest_cursor_disp(uint32_t disp)
{
	if (disp < YDK_SEAMLESS_MAX_DISP)
		__atomic_store_n(&g_guest_cursor_disp, (LONG)disp, __ATOMIC_RELEASE);
}

static BOOL CALLBACK enum_mon_cb(HMONITOR hm, HDC hdc, LPRECT r, LPARAM data)
{
	(void)hdc;
	(void)r;
	(void)data;
	if (g_nmons >= YDK_SEAMLESS_MAX_DISP)
		return FALSE;
	MONITORINFO mi = {.cbSize = sizeof mi};
	if (!GetMonitorInfoW(hm, &mi))
		return TRUE;
	UINT dx = 96, dy = 96;
	if (g_get_mon_dpi)
		g_get_mon_dpi(hm, 0 /* MDT_EFFECTIVE_DPI */, &dx, &dy);
	if (dx < 96)
		dx = 96;
	struct host_mon *m = &g_mons[g_nmons++];
	m->x = mi.rcMonitor.left;
	m->y = mi.rcMonitor.top;
	m->w = mi.rcMonitor.right - mi.rcMonitor.left;
	m->h = mi.rcMonitor.bottom - mi.rcMonitor.top;
	m->wx = mi.rcWork.left;
	m->wy = mi.rcWork.top;
	m->ww = mi.rcWork.right - mi.rcWork.left;
	m->wh = mi.rcWork.bottom - mi.rcWork.top;
	m->dpi = dx;
	m->primary = (mi.dwFlags & MONITORINFOF_PRIMARY) != 0;
	return TRUE;
}

static void refresh_host_monitors(void)
{
	g_nmons = 0;
	EnumDisplayMonitors(NULL, NULL, enum_mon_cb, 0);
	if (g_nmons == 0) {
		g_nmons = 1;
		g_mons[0].x = 0;
		g_mons[0].y = 0;
		g_mons[0].w = GetSystemMetrics(SM_CXSCREEN);
		g_mons[0].h = GetSystemMetrics(SM_CYSCREEN);
		g_mons[0].wx = 0;
		g_mons[0].wy = 0;
		g_mons[0].ww = g_mons[0].w;
		g_mons[0].wh = g_mons[0].h;
		g_mons[0].dpi = 96;
		g_mons[0].primary = 1;
	}
	/* プライマリモニタを必ず index 0 にし、残りを左→右 (x 昇順) に並べる */
	for (int i = 1; i < g_nmons; i++) {
		if (g_mons[i].primary) {
			struct host_mon tmp = g_mons[0];
			g_mons[0] = g_mons[i];
			g_mons[i] = tmp;
			break;
		}
	}
	for (int i = 1; i < g_nmons; i++) {
		for (int j = i + 1; j < g_nmons; j++) {
			if (g_mons[j].x < g_mons[i].x || (g_mons[j].x == g_mons[i].x && g_mons[j].y < g_mons[i].y)) {
				struct host_mon tmp = g_mons[i];
				g_mons[i] = g_mons[j];
				g_mons[j] = tmp;
			}
		}
	}
}

static void sync_guest_displays(const struct ydk_seamless_snap *snap)
{
	struct ydk_seamless_disp prev_d[YDK_SEAMLESS_MAX_DISP];
	int prev_n = g_ndisps;
	memcpy(prev_d, g_disps, sizeof prev_d);

	int nd = (int)snap->disp_count;
	if (nd < 1)
		nd = 1;
	if (nd > YDK_SEAMLESS_MAX_DISP)
		nd = YDK_SEAMLESS_MAX_DISP;
	if (snap->disp_count >= 1 && snap->disps[0].gw >= 320 && snap->disps[0].gh >= 200) {
		g_ndisps = nd;
		for (int i = 0; i < nd; i++)
			g_disps[i] = snap->disps[i];
	} else {
		g_ndisps = 1;
		g_disps[0].gx = 0;
		g_disps[0].gy = 0;
		g_disps[0].gw = snap->disp_w >= 320 ? snap->disp_w : 1280;
		g_disps[0].gh = snap->disp_h >= 200 ? snap->disp_h : 800;
		g_disps[0].pw = g_disps[0].gw;
		g_disps[0].ph = g_disps[0].gh;
	}
	if (prev_n != g_ndisps || memcmp(prev_d, g_disps, (size_t)g_ndisps * sizeof g_disps[0]) != 0) {
		eprintf("ydkd-xnu: シームレス: ゲスト画面構成 (%d 台):", g_ndisps);
		for (int i = 0; i < g_ndisps; i++)
			eprintf(" [%d] (%d,%d %ux%u px=%ux%u)", i, g_disps[i].gx, g_disps[i].gy,
				g_disps[i].gw, g_disps[i].gh, g_disps[i].pw, g_disps[i].ph);
		eprintf("\n");
		InterlockedIncrement(&g_snap_gen);
	}
	g_vmin_x = g_disps[0].gx;
	g_vmin_y = g_disps[0].gy;
	g_vmax_x = g_disps[0].gx + (int32_t)g_disps[0].gw;
	g_vmax_y = g_disps[0].gy + (int32_t)g_disps[0].gh;
	for (int i = 1; i < g_ndisps; i++) {
		if (g_disps[i].gw < 320 || g_disps[i].gh < 200)
			continue;
		if (g_disps[i].gx < g_vmin_x)
			g_vmin_x = g_disps[i].gx;
		if (g_disps[i].gy < g_vmin_y)
			g_vmin_y = g_disps[i].gy;
		if (g_disps[i].gx + (int32_t)g_disps[i].gw > g_vmax_x)
			g_vmax_x = g_disps[i].gx + (int32_t)g_disps[i].gw;
		if (g_disps[i].gy + (int32_t)g_disps[i].gh > g_vmax_y)
			g_vmax_y = g_disps[i].gy + (int32_t)g_disps[i].gh;
	}
}

/* モニタ m の macOS 論理 → Windows 物理の横・縦スケール */
static void disp_scale(int m, double *sx, double *sy)
{
	if (m < 0 || m >= g_ndisps || m >= g_nmons || !g_disps[m].gw || !g_disps[m].gh) {
		*sx = 1.0;
		*sy = 1.0;
		return;
	}
	*sx = (double)g_mons[m].w / (double)g_disps[m].gw;
	*sy = (double)g_mons[m].h / (double)g_disps[m].gh;
}

/* ゲスト論理点 (gx, gy) が属する macOS ディスプレイ index (最も近いもの) */
static int find_guest_disp(int gx, int gy)
{
	int best = 0;
	int64_t best_d2 = INT64_MAX;
	int n = g_ndisps < g_nmons ? g_ndisps : g_nmons;
	if (n < 1)
		n = 1;
	for (int i = 0; i < n; i++) {
		int x0 = g_disps[i].gx, y0 = g_disps[i].gy;
		int x1 = x0 + (int)g_disps[i].gw, y1 = y0 + (int)g_disps[i].gh;
		if (gx >= x0 && gx < x1 && gy >= y0 && gy < y1)
			return i;
		int dx = gx < x0 ? (x0 - gx) : (gx >= x1 ? (gx - x1 + 1) : 0);
		int dy = gy < y0 ? (y0 - gy) : (gy >= y1 ? (gy - y1 + 1) : 0);
		int64_t d2 = (int64_t)dx * dx + (int64_t)dy * dy;
		if (d2 < best_d2) {
			best_d2 = d2;
			best = i;
		}
	}
	return best;
}

/* Windows 物理点 (wx, wy) が属するホストモニタ index (最も近いもの) */
static int find_host_mon(int wx, int wy)
{
	int best = 0;
	int64_t best_d2 = INT64_MAX;
	int n = g_ndisps < g_nmons ? g_ndisps : g_nmons;
	if (n < 1)
		n = 1;
	for (int i = 0; i < n; i++) {
		int x0 = g_mons[i].x, y0 = g_mons[i].y;
		int x1 = x0 + g_mons[i].w, y1 = y0 + g_mons[i].h;
		if (wx >= x0 && wx < x1 && wy >= y0 && wy < y1)
			return i;
		int dx = wx < x0 ? (x0 - wx) : (wx >= x1 ? (wx - x1 + 1) : 0);
		int dy = wy < y0 ? (y0 - wy) : (wy >= y1 ? (wy - y1 + 1) : 0);
		int64_t d2 = (int64_t)dx * dx + (int64_t)dy * dy;
		if (d2 < best_d2) {
			best_d2 = d2;
			best = i;
		}
	}
	return best;
}

/* ゲスト論理点 (gx, gy) を指定モニタ m の基準で Windows 物理座標へ変換 */
static void guest_to_win_on(int m, int gx, int gy, int *wx, int *wy)
{
	double sx, sy;
	disp_scale(m, &sx, &sy);
	*wx = g_mons[m].x + (int)floor((double)(gx - g_disps[m].gx) * sx + 0.5);
	*wy = g_mons[m].y + (int)floor((double)(gy - g_disps[m].gy) * sy + 0.5);
}

static struct swin_slot *slot_from_hwnd(HWND hw)
{
	for (int i = 0; i < g_nslots; i++)
		if (g_slots[i].hwnd == hw)
			return &g_slots[i];
	return NULL;
}

static int menubar_idx_from_hwnd(HWND hw)
{
	for (int i = 0; i < YDK_SEAMLESS_MAX_DISP; i++)
		if (g_menubar_hwnd[i] == hw)
			return i;
	return -1;
}

/*
 * Windows 座標を macOS ポインタへ送る。
 * 重要: macOS は 1 本の USB タブレットの絶対座標 (0..32767) を「現在カーソルが載っている単一ディスプレイ」の
 * [0, gw) x [0, gh) に写す (全ディスプレイの包含矩形ではない — ReimsGraphicsPointer.cpp で実測済み)。
 * そのため:
 * 1) 同一ディスプレイ内は、そのディスプレイローカルの (lx, ly) / (gw, gh) をそのまま送る (誤差 0 px)。
 * 2) 別ディスプレイへ跨いだ時だけゲストの ydkclip へ WARP を送ってカーソルを移動先ディスプレイへ移す。
 */
static void send_pointer_for(HWND hw, int cx, int cy, uint32_t buttons)
{
	POINT pt;
	if (GetCapture() == hw) {
		if (!GetCursorPos(&pt))
			return;
	} else {
		pt.x = cx;
		pt.y = cy;
		if (!ClientToScreen(hw, &pt))
			return;
	}
	int nd = g_ndisps < g_nmons ? g_ndisps : g_nmons;
	if (nd < 1)
		nd = 1;
	int m = find_host_mon(pt.x, pt.y);
	if (m < 0 || m >= nd)
		m = 0;
	double sx = 1.0, sy = 1.0;
	disp_scale(m, &sx, &sy);
	if (sx <= 0.01)
		sx = 1.0;
	if (sy <= 0.01)
		sy = 1.0;
	int dw = (int)g_disps[m].gw;
	int dh = (int)g_disps[m].gh;
	if (dw < 2)
		dw = 1280;
	if (dh < 2)
		dh = 800;
	int lx = (int)floor((double)(pt.x - g_mons[m].x) / sx + 0.5);
	int ly = (int)floor((double)(pt.y - g_mons[m].y) / sy + 0.5);
	if (lx < 0)
		lx = 0;
	if (ly < 0)
		ly = 0;
	if (lx >= dw)
		lx = dw - 1;
	if (ly >= dh)
		ly = dh - 1;

	/* 別ディスプレイへ跨いだ時はゲスト側でカーソルを対象ディスプレイへワープさせる */
	LONG cur_d = __atomic_load_n(&g_guest_cursor_disp, __ATOMIC_ACQUIRE);
	if (nd > 1 && cur_d >= 0 && cur_d != m) {
		uint64_t now = GetTickCount64();
		if (now - g_last_warp_ms >= 35) {
			g_last_warp_ms = now;
			char cmd[64];
			snprintf(cmd, sizeof cmd, "WARP %d %d", g_disps[m].gx + lx, g_disps[m].gy + ly);
			push_cmd(cmd);
		}
		if (buttons == 0)
			return; /* 移動中に旧ディスプレイへ誤ってタブレット座標を送らない */
	}

	hostinput_ext_pointer((uint32_t)lx, (uint32_t)ly, (uint32_t)dw, (uint32_t)dh, buttons);
}

static void make_title_w(const struct ydk_seamless_win *w, wchar_t *out, size_t cap)
{
	char utf8[160];
	if (w->title[0] && w->owner[0] && strcmp(w->title, w->owner) != 0)
		snprintf(utf8, sizeof utf8, "%s — %s", w->title, w->owner);
	else if (w->owner[0])
		snprintf(utf8, sizeof utf8, "%s — macOS", w->owner);
	else
		snprintf(utf8, sizeof utf8, "macOS アプリ");
	int n = MultiByteToWideChar(CP_UTF8, 0, utf8, -1, out, (int)cap);
	if (n <= 0)
		wcsncpy(out, L"macOS", cap - 1), out[cap - 1] = 0;
}

static double cursor_scale_for_hwnd(HWND hw)
{
	int m = menubar_idx_from_hwnd(hw);
	if (m < 0) {
		struct swin_slot *s = slot_from_hwnd(hw);
		if (s)
			m = s->mon_idx;
	}
	if (m < 0 || m >= g_nmons)
		m = 0;
	/* macOS のカーソルグリフは実フレームバッファ画素 (pw) 基準で届くため、Windows 物理解像度 / pw を倍率にする */
	if (m < g_ndisps && g_disps[m].pw > 0 && g_mons[m].w > 0) {
		double sc = (double)g_mons[m].w / (double)g_disps[m].pw;
		if (sc >= 0.25 && sc <= 4.0)
			return sc;
	}
	return 1.0;
}

static LRESULT CALLBACK swin_proc(HWND hw, UINT msg, WPARAM wp, LPARAM lp)
{
	switch (msg) {
	case WM_ERASEBKGND:
		return 1;
	case WM_PAINT: {
		PAINTSTRUCT ps;
		HDC dc = BeginPaint(hw, &ps);
		RECT rc;
		GetClientRect(hw, &rc);
		int mi = menubar_idx_from_hwnd(hw);
		if (mi >= 0 && mi < g_ndisps) {
			hostfb_blit_crop_display((uint32_t)mi, dc, 0, 0, rc.right, rc.bottom,
						 0, 0, (int)g_disps[mi].gw, 30,
						 g_disps[mi].gw, g_disps[mi].gh);
		} else {
			struct swin_slot *s = slot_from_hwnd(hw);
			if (s && s->gw > 0 && s->gh > 0) {
				int nd = g_ndisps < g_nmons ? g_ndisps : g_nmons;
				for (int m = 0; m < nd; m++) {
					int dx0 = g_disps[m].gx, dy0 = g_disps[m].gy;
					int dx1 = dx0 + (int)g_disps[m].gw, dy1 = dy0 + (int)g_disps[m].gh;
					int ix0 = s->gx > dx0 ? s->gx : dx0;
					int iy0 = s->gy > dy0 ? s->gy : dy0;
					int ix1 = (s->gx + s->gw) < dx1 ? (s->gx + s->gw) : dx1;
					int iy1 = (s->gy + s->gh) < dy1 ? (s->gy + s->gh) : dy1;
					if (ix1 <= ix0 || iy1 <= iy0)
						continue;
					int dst_x = (int)((int64_t)(ix0 - s->gx) * rc.right / s->gw);
					int dst_y = (int)((int64_t)(iy0 - s->gy) * rc.bottom / s->gh);
					int dst_x2 = (int)((int64_t)(ix1 - s->gx) * rc.right / s->gw);
					int dst_y2 = (int)((int64_t)(iy1 - s->gy) * rc.bottom / s->gh);
					hostfb_blit_crop_display((uint32_t)m, dc,
								 dst_x, dst_y, dst_x2 - dst_x, dst_y2 - dst_y,
								 ix0 - dx0, iy0 - dy0, ix1 - ix0, iy1 - iy0,
								 g_disps[m].gw, g_disps[m].gh);
				}
			}
		}
		EndPaint(hw, &ps);
		return 0;
	}
	case WM_SETCURSOR:
		if (LOWORD(lp) == HTCLIENT) {
			if (hostfb_apply_host_cursor(cursor_scale_for_hwnd(hw)))
				return TRUE;
		}
		break;
	case WM_MOUSEMOVE:
		send_pointer_for(hw, GET_X_LPARAM(lp), GET_Y_LPARAM(lp), g_mouse_buttons);
		return 0;
	case WM_LBUTTONDOWN: {
		struct swin_slot *s = slot_from_hwnd(hw);
		if (s && (s->flags & YDK_SWIN_NORMAL))
			SetFocus(hw);
		g_mouse_buttons |= 1u;
		SetCapture(hw);
		send_pointer_for(hw, GET_X_LPARAM(lp), GET_Y_LPARAM(lp), g_mouse_buttons);
		return 0;
	}
	case WM_LBUTTONUP:
		g_mouse_buttons &= ~1u;
		send_pointer_for(hw, GET_X_LPARAM(lp), GET_Y_LPARAM(lp), g_mouse_buttons);
		if (!g_mouse_buttons && GetCapture() == hw)
			ReleaseCapture();
		return 0;
	case WM_RBUTTONDOWN: {
		struct swin_slot *s = slot_from_hwnd(hw);
		if (s && (s->flags & YDK_SWIN_NORMAL))
			SetFocus(hw);
		g_mouse_buttons |= 2u;
		SetCapture(hw);
		send_pointer_for(hw, GET_X_LPARAM(lp), GET_Y_LPARAM(lp), g_mouse_buttons);
		return 0;
	}
	case WM_RBUTTONUP:
		g_mouse_buttons &= ~2u;
		send_pointer_for(hw, GET_X_LPARAM(lp), GET_Y_LPARAM(lp), g_mouse_buttons);
		if (!g_mouse_buttons && GetCapture() == hw)
			ReleaseCapture();
		return 0;
	case WM_MBUTTONDOWN:
		g_mouse_buttons |= 4u;
		SetCapture(hw);
		send_pointer_for(hw, GET_X_LPARAM(lp), GET_Y_LPARAM(lp), g_mouse_buttons);
		return 0;
	case WM_MBUTTONUP:
		g_mouse_buttons &= ~4u;
		send_pointer_for(hw, GET_X_LPARAM(lp), GET_Y_LPARAM(lp), g_mouse_buttons);
		if (!g_mouse_buttons && GetCapture() == hw)
			ReleaseCapture();
		return 0;
	case WM_CAPTURECHANGED:
		g_mouse_buttons = 0;
		return 0;
	case WM_MOUSEWHEEL: {
		int d = GET_WHEEL_DELTA_WPARAM(wp);
		int steps = d / WHEEL_DELTA;
		if (!steps && d)
			steps = d > 0 ? 1 : -1;
		hostinput_ext_wheel(steps, 0);
		return 0;
	}
	case WM_MOUSEHWHEEL: {
		int d = GET_WHEEL_DELTA_WPARAM(wp);
		int steps = d / WHEEL_DELTA;
		if (!steps && d)
			steps = d > 0 ? 1 : -1;
		hostinput_ext_wheel(0, -steps);
		return 0;
	}
	case WM_ACTIVATE: {
		WORD state = LOWORD(wp);
		if (state == WA_ACTIVE || state == WA_CLICKACTIVE) {
			struct swin_slot *s = slot_from_hwnd(hw);
			if (s && (s->flags & YDK_SWIN_NORMAL) && s->pid > 0 && s->pid != g_front_pid) {
				char cmd[64];
				snprintf(cmd, sizeof cmd, "ACTIVATE %d", s->pid);
				push_cmd(cmd);
			}
		}
		return 0;
	}
	case WM_CLOSE: {
		struct swin_slot *s = slot_from_hwnd(hw);
		if (s && s->pid > 0) {
			char cmd[64];
			snprintf(cmd, sizeof cmd, "CLOSE %d", s->pid);
			push_cmd(cmd);
		}
		return 0;
	}
	case WM_KEYDOWN:
	case WM_KEYUP:
	case WM_SYSKEYDOWN:
	case WM_SYSKEYUP:
	case WM_CHAR:
	case WM_IME_STARTCOMPOSITION:
	case WM_IME_COMPOSITION:
	case WM_IME_ENDCOMPOSITION:
	case WM_KILLFOCUS:
		if (hostinput_message(hw, msg, wp, lp))
			return 0;
		break;
	}
	return DefWindowProcW(hw, msg, wp, lp);
}

static void ensure_menubars(int show)
{
	int nd = g_ndisps < g_nmons ? g_ndisps : g_nmons;
	uint32_t bmask = 0;
	for (int m = 0; m < YDK_SEAMLESS_MAX_DISP; m++) {
		if (!show || !g_mode_seamless || !g_guest_seen || m >= nd) {
			if (g_menubar_hwnd[m]) {
				DestroyWindow(g_menubar_hwnd[m]);
				g_menubar_hwnd[m] = NULL;
				memset(&g_menubar_rc[m], 0, sizeof g_menubar_rc[m]);
			}
			continue;
		}
		bmask |= (1u << m);
		double sx, sy;
		disp_scale(m, &sx, &sy);
		int mw = g_mons[m].w;
		int mh = (int)(30.0 * sy + 0.5);
		if (mh < 24)
			mh = 24;
		RECT want = {g_mons[m].x, g_mons[m].y, g_mons[m].x + mw, g_mons[m].y + mh};
		if (!g_menubar_hwnd[m]) {
			g_menubar_hwnd[m] = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TOPMOST,
							    L"ydk_seamless_win", L"macOS メニューバー",
							    WS_POPUP | WS_VISIBLE, g_mons[m].x, g_mons[m].y, mw, mh,
							    NULL, NULL, GetModuleHandleW(NULL), NULL);
			g_menubar_rc[m] = want;
		} else if (memcmp(&g_menubar_rc[m], &want, sizeof want) != 0) {
			/* 位置・サイズが変わった時だけ SetWindowPos する (毎フレーム呼ぶと DWM が重くなる) */
			SetWindowPos(g_menubar_hwnd[m], HWND_TOPMOST, g_mons[m].x, g_mons[m].y, mw, mh,
				     SWP_NOACTIVATE | SWP_SHOWWINDOW);
			g_menubar_rc[m] = want;
		}
	}
	__atomic_store_n(&g_bar_disp_mask, (LONG)bmask, __ATOMIC_RELEASE);
}

static void destroy_all_swins(void)
{
	for (int i = 0; i < g_nslots; i++) {
		if (g_slots[i].hwnd)
			DestroyWindow(g_slots[i].hwnd);
	}
	g_nslots = 0;
	g_last_n_order = 0;
	__atomic_store_n(&g_app_disp_mask, 0, __ATOMIC_RELEASE);
	__atomic_store_n(&g_bar_disp_mask, 0, __ATOMIC_RELEASE);
	for (int m = 0; m < YDK_SEAMLESS_MAX_DISP; m++) {
		if (g_menubar_hwnd[m]) {
			DestroyWindow(g_menubar_hwnd[m]);
			g_menubar_hwnd[m] = NULL;
			memset(&g_menubar_rc[m], 0, sizeof g_menubar_rc[m]);
		}
	}
}

static void apply_snapshot(void)
{
	struct ydk_seamless_snap snap;
	AcquireSRWLockShared(&g_snap_lock);
	snap = g_snap;
	ReleaseSRWLockShared(&g_snap_lock);

	sync_guest_displays(&snap);

	if (!g_mode_seamless) {
		destroy_all_swins();
		__atomic_store_n(&g_active, 0, __ATOMIC_RELEASE);
		hostfb_show_desktop(1);
		return;
	}

	if (__atomic_exchange_n(&g_active, 1, __ATOMIC_ACQ_REL) == 0)
		hostfb_show_desktop(0);

	ensure_menubars(g_show_menubar);

	g_front_pid = 0;
	for (uint32_t i = 0; i < snap.count; i++) {
		if (snap.wins[i].flags & YDK_SWIN_NORMAL) {
			g_front_pid = snap.wins[i].pid;
			break;
		}
	}

	for (int i = 0; i < g_nslots; i++)
		g_slots[i].seen = 0;

	HWND order_normal[YDK_SEAMLESS_MAX_WIN];
	int n_normal = 0;
	int nd = g_ndisps < g_nmons ? g_ndisps : g_nmons;
	uint32_t app_mask = 0;
	int list_changed = 0;

	for (uint32_t i = 0; i < snap.count; i++) {
		const struct ydk_seamless_win *w = &snap.wins[i];
		/* 全 macOS ディスプレイの包含矩形にクリップ (画面外への左端・下端はみ出しを防止) */
		int gx = w->x, gy = w->y, gw = w->w, gh = w->h;
		if (gx < g_vmin_x) {
			gw -= (g_vmin_x - gx);
			gx = g_vmin_x;
		}
		if (gy < g_vmin_y) {
			gh -= (g_vmin_y - gy);
			gy = g_vmin_y;
		}
		if (gx + gw > g_vmax_x)
			gw = g_vmax_x - gx;
		if (gy + gh > g_vmax_y)
			gh = g_vmax_y - gy;
		if (gw < 8 || gh < 8)
			continue;

		/* ウィンドウ中心が属するディスプレイを主モニタとする */
		int m = find_guest_disp(gx + gw / 2, gy + gh / 2);
		if (m >= nd)
			m = 0;
		/* 交差しているディスプレイのビットマスクを計算 */
		int hits = 0;
		uint32_t dmask = 0;
		for (int d = 0; d < nd; d++) {
			int dx0 = g_disps[d].gx, dy0 = g_disps[d].gy;
			int dx1 = dx0 + (int)g_disps[d].gw, dy1 = dy0 + (int)g_disps[d].gh;
			if (gx < dx1 && gx + gw > dx0 && gy < dy1 && gy + gh > dy0) {
				hits++;
				dmask |= (1u << d);
			}
		}
		if (hits == 1) {
			int dx0 = g_disps[m].gx, dy0 = g_disps[m].gy;
			int dx1 = dx0 + (int)g_disps[m].gw, dy1 = dy0 + (int)g_disps[m].gh;
			if (gx < dx0) { gw -= (dx0 - gx); gx = dx0; }
			if (gy < dy0) { gh -= (dy0 - gy); gy = dy0; }
			if (gx + gw > dx1) gw = dx1 - gx;
			if (gy + gh > dy1) gh = dy1 - gy;
			if (gw < 8 || gh < 8)
				continue;
		}
		if (!dmask)
			dmask = (1u << m);
		app_mask |= dmask;

		int wx0 = 0, wy0 = 0, wx1 = 0, wy1 = 0;
		guest_to_win_on(m, gx, gy, &wx0, &wy0);
		guest_to_win_on(m, gx + gw, gy + gh, &wx1, &wy1);
		int ww = wx1 - wx0;
		int wh = wy1 - wy0;
		if (ww < 8 || wh < 8)
			continue;
		int normal = (w->flags & YDK_SWIN_NORMAL) != 0;
		double sx = 1.0, sy = 1.0;
		disp_scale(m, &sx, &sy);

		int found = -1;
		for (int j = 0; j < g_nslots; j++) {
			if (g_slots[j].wid == w->wid) {
				found = j;
				break;
			}
		}
		if (found >= 0) {
			struct swin_slot *s = &g_slots[found];
			s->seen = 1;
			s->pid = w->pid;
			s->layer = w->layer;
			s->flags = w->flags;
			s->mon_idx = m;
			s->disp_mask = dmask;
			int moved = (s->wx != wx0 || s->wy != wy0 || s->ww != ww || s->wh != wh);
			int resized = (s->ww != ww || s->wh != wh);
			s->gx = gx;
			s->gy = gy;
			s->gw = gw;
			s->gh = gh;
			s->wx = wx0;
			s->wy = wy0;
			s->ww = ww;
			s->wh = wh;
			if (moved && s->hwnd) {
				SetWindowPos(s->hwnd, normal ? NULL : HWND_TOPMOST, wx0, wy0, ww, wh,
					     SWP_NOACTIVATE | (normal ? SWP_NOZORDER : 0));
				if (resized && normal)
					apply_rounded_corners(s->hwnd, ww, wh, 1, sx);
				InvalidateRect(s->hwnd, NULL, FALSE);
				InterlockedIncrement(&g_snap_gen);
			}
			if (strcmp(s->title, w->title) != 0 || strcmp(s->owner, w->owner) != 0) {
				memcpy(s->owner, w->owner, sizeof s->owner);
				memcpy(s->title, w->title, sizeof s->title);
				if (normal && s->hwnd) {
					wchar_t tw[192];
					make_title_w(w, tw, 192);
					SetWindowTextW(s->hwnd, tw);
				}
			}
			if (normal && s->hwnd && n_normal < YDK_SEAMLESS_MAX_WIN)
				order_normal[n_normal++] = s->hwnd;
		} else if (g_nslots < YDK_SEAMLESS_MAX_WIN) {
			struct swin_slot *s = &g_slots[g_nslots++];
			memset(s, 0, sizeof *s);
			s->wid = w->wid;
			s->pid = w->pid;
			s->layer = w->layer;
			s->flags = w->flags;
			s->mon_idx = m;
			s->disp_mask = dmask;
			s->gx = gx;
			s->gy = gy;
			s->gw = gw;
			s->gh = gh;
			s->wx = wx0;
			s->wy = wy0;
			s->ww = ww;
			s->wh = wh;
			memcpy(s->owner, w->owner, sizeof s->owner);
			memcpy(s->title, w->title, sizeof s->title);
			s->seen = 1;
			list_changed = 1;

			wchar_t tw[192];
			make_title_w(w, tw, 192);
			DWORD ex = normal ? WS_EX_APPWINDOW : (WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TOPMOST);
			s->hwnd = CreateWindowExW(ex, L"ydk_seamless_win", normal ? tw : L"",
						  WS_POPUP | WS_VISIBLE, wx0, wy0, ww, wh,
						  NULL, NULL, GetModuleHandleW(NULL), NULL);
			if (s->hwnd) {
				if (normal)
					apply_rounded_corners(s->hwnd, ww, wh, 1, sx);
				InvalidateRect(s->hwnd, NULL, FALSE);
				if (normal && n_normal < YDK_SEAMLESS_MAX_WIN)
					order_normal[n_normal++] = s->hwnd;
			}
		}
	}

	int dst = 0;
	for (int i = 0; i < g_nslots; i++) {
		if (!g_slots[i].seen) {
			list_changed = 1;
			if (g_slots[i].hwnd)
				DestroyWindow(g_slots[i].hwnd);
		} else {
			if (dst != i)
				g_slots[dst] = g_slots[i];
			dst++;
		}
	}
	g_nslots = dst;
	__atomic_store_n(&g_app_disp_mask, (LONG)app_mask, __ATOMIC_RELEASE);

	if (list_changed) {
		InterlockedIncrement(&g_snap_gen);
		eprintf("ydkd-xnu: シームレス: ウィンドウ一覧 (%d 個):", g_nslots);
		for (int i = 0; i < g_nslots && i < 8; i++)
			eprintf(" [%u %s d=%d g=(%d,%d %dx%d) w=(%d,%d %dx%d)]",
				g_slots[i].wid, g_slots[i].owner[0] ? g_slots[i].owner : "?", g_slots[i].mon_idx,
				g_slots[i].gx, g_slots[i].gy, g_slots[i].gw, g_slots[i].gh,
				g_slots[i].wx, g_slots[i].wy, g_slots[i].ww, g_slots[i].wh);
		eprintf("\n");
	}

	/* Z オーダーが実際に変わった時だけ SetWindowPos する (毎スナップショット呼ぶと DWM がもっさりする) */
	if (n_normal != g_last_n_order ||
	    (n_normal > 0 && memcmp(order_normal, g_last_order, (size_t)n_normal * sizeof(HWND)) != 0)) {
		for (int i = 1; i < n_normal; i++) {
			SetWindowPos(order_normal[i], order_normal[i - 1], 0, 0, 0, 0,
				     SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
		}
		g_last_n_order = n_normal;
		if (n_normal > 0)
			memcpy(g_last_order, order_normal, (size_t)n_normal * sizeof(HWND));
	}
}

static void show_tray_menu(HWND hw)
{
	HMENU m = CreatePopupMenu();
	if (!m)
		return;
	AppendMenuW(m, MF_STRING, IDM_OPEN_SAFARI, L"Safari を開く");
	AppendMenuW(m, MF_STRING, IDM_OPEN_TERMINAL, L"ターミナルを開く");
	AppendMenuW(m, MF_STRING, IDM_OPEN_FINDER, L"Finder を開く");
	AppendMenuW(m, MF_STRING, IDM_OPEN_XCODE, L"Xcode を開く");
	AppendMenuW(m, MF_STRING, IDM_OPEN_APPSTORE, L"App Store を開く");
	AppendMenuW(m, MF_STRING, IDM_OPEN_SETTINGS, L"システム設定を開く");
	AppendMenuW(m, MF_SEPARATOR, 0, NULL);
	AppendMenuW(m, MF_STRING, IDM_SYNC_MONITORS, L"ディスプレイ解像度・配置を再同期");
	AppendMenuW(m, MF_STRING | (g_show_menubar ? MF_CHECKED : 0), IDM_TOGGLE_MENUBAR, L"macOS メニューバーを表示");
	AppendMenuW(m, MF_STRING, IDM_TOGGLE_MODE,
		    g_mode_seamless ? L"デスクトップ画面に切り替え" : L"シームレスモードに戻す");
	AppendMenuW(m, MF_SEPARATOR, 0, NULL);
	AppendMenuW(m, MF_STRING, IDM_SHUTDOWN, L"macOS をシステム終了");

	POINT pt;
	GetCursorPos(&pt);
	SetForegroundWindow(hw);
	TrackPopupMenu(m, TPM_RIGHTBUTTON | TPM_BOTTOMALIGN, pt.x, pt.y, 0, hw, NULL);
	PostMessageW(hw, WM_NULL, 0, 0);
	DestroyMenu(m);
}

static LRESULT CALLBACK ctrl_proc(HWND hw, UINT msg, WPARAM wp, LPARAM lp)
{
	switch (msg) {
	case WM_SEAMLESS_SNAP:
		InterlockedExchange(&g_snap_pend, 0);
		apply_snapshot();
		return 0;
	case WM_SEAMLESS_FRAME: {
		InterlockedExchange(&g_frame_pend, 0);
		uint32_t dirty = (uint32_t)InterlockedExchange(&g_dirty_disp_mask, 0);
		if (g_mode_seamless && hostseamless_active() && dirty) {
			for (int i = 0; i < g_nslots; i++)
				if (g_slots[i].hwnd && (g_slots[i].disp_mask & dirty))
					InvalidateRect(g_slots[i].hwnd, NULL, FALSE);
			for (int m = 0; m < YDK_SEAMLESS_MAX_DISP; m++)
				if (g_menubar_hwnd[m] && (dirty & (1u << m)))
					InvalidateRect(g_menubar_hwnd[m], NULL, FALSE);
		}
		return 0;
	}
	case WM_SEAMLESS_CURSOR: {
		POINT p;
		if (GetCursorPos(&p)) {
			HWND under = WindowFromPoint(p);
			if (under && (menubar_idx_from_hwnd(under) >= 0 || slot_from_hwnd(under) != NULL))
				hostfb_apply_host_cursor(cursor_scale_for_hwnd(under));
		}
		return 0;
	}
	case WM_SEAMLESS_TRAY:
		if (LOWORD(lp) == WM_RBUTTONUP || LOWORD(lp) == WM_LBUTTONUP || LOWORD(lp) == WM_CONTEXTMENU)
			show_tray_menu(hw);
		return 0;
	case WM_DISPLAYCHANGE:
		refresh_host_monitors();
		if (g_guest_seen) {
			push_monitors_cmd();
			apply_snapshot();
		}
		return 0;
	case WM_SETTINGCHANGE:
		if (wp == SPI_SETWORKAREA) {
			refresh_host_monitors();
			if (g_guest_seen)
				apply_snapshot();
		}
		return 0;
	case WM_COMMAND:
		switch (LOWORD(wp)) {
		case IDM_OPEN_SAFARI:   push_cmd("OPEN Safari"); break;
		case IDM_OPEN_TERMINAL: push_cmd("OPEN Terminal"); break;
		case IDM_OPEN_FINDER:   push_cmd("OPEN Finder"); break;
		case IDM_OPEN_XCODE:    push_cmd("OPEN Xcode"); break;
		case IDM_OPEN_APPSTORE: push_cmd("OPEN App Store"); break;
		case IDM_OPEN_SETTINGS: push_cmd("OPEN System Settings"); break;
		case IDM_SYNC_MONITORS:
			refresh_host_monitors();
			push_monitors_cmd();
			break;
		case IDM_TOGGLE_MENUBAR:
			g_show_menubar = !g_show_menubar;
			ensure_menubars(g_show_menubar);
			break;
		case IDM_TOGGLE_MODE:
			g_mode_seamless = !g_mode_seamless;
			apply_snapshot();
			break;
		case IDM_SHUTDOWN:
			hostinput_request_shutdown();
			break;
		}
		return 0;
	case WM_SEAMLESS_QUIT:
		destroy_all_swins();
		if (g_tray_added) {
			Shell_NotifyIconW(NIM_DELETE, &g_nid);
			g_tray_added = 0;
		}
		PostQuitMessage(0);
		return 0;
	}
	return DefWindowProcW(hw, msg, wp, lp);
}

static DWORD WINAPI seamless_main(LPVOID arg)
{
	(void)arg;
	HMODULE u32 = GetModuleHandleA("user32.dll");
	if (u32) {
		typedef void *(WINAPI *pfn_dpi)(void *);
		pfn_dpi fn = (pfn_dpi)(void *)GetProcAddress(u32, "SetThreadDpiAwarenessContext");
		if (fn)
			fn((void *)(intptr_t)-4 /* DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2 */);
	}
	init_dyn_apis();
	refresh_host_monitors();

	HINSTANCE inst = GetModuleHandleW(NULL);
	WNDCLASSW wc = {0};
	wc.lpfnWndProc = swin_proc;
	wc.hInstance = inst;
	wc.lpszClassName = L"ydk_seamless_win";
	wc.hCursor = LoadCursorA(NULL, IDC_ARROW);
	RegisterClassW(&wc);

	WNDCLASSW cc = {0};
	cc.lpfnWndProc = ctrl_proc;
	cc.hInstance = inst;
	cc.lpszClassName = L"ydk_seamless_ctrl";
	RegisterClassW(&cc);

	HWND hw = CreateWindowExW(0, L"ydk_seamless_ctrl", L"yadokari-xnu seamless", 0,
				  0, 0, 0, 0, NULL, NULL, inst, NULL);
	if (!hw)
		return 1;
	g_ctrl_hwnd = hw;

	memset(&g_nid, 0, sizeof g_nid);
	g_nid.cbSize = sizeof g_nid;
	g_nid.hWnd = hw;
	g_nid.uID = TRAY_UID;
	g_nid.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
	g_nid.uCallbackMessage = WM_SEAMLESS_TRAY;
	g_nid.hIcon = LoadIconA(NULL, IDI_APPLICATION);
	wcsncpy(g_nid.szTip, L"yadokari-xnu (シームレスモード)", 127);
	if (Shell_NotifyIconW(NIM_ADD, &g_nid))
		g_tray_added = 1;

	hostinput_win_hook_start();
	eprintf("ydkd-xnu: シームレスモード待機中 (モニタ %d 台検出:", g_nmons);
	for (int i = 0; i < g_nmons; i++)
		eprintf(" [%d] %dx%d@%u%%(%d,%d)", i, g_mons[i].w, g_mons[i].h,
			(unsigned)(g_mons[i].dpi * 100 / 96), g_mons[i].x, g_mons[i].y);
	eprintf(")\n");

	MSG m;
	while (GetMessageW(&m, NULL, 0, 0) > 0) {
		TranslateMessage(&m);
		DispatchMessageW(&m);
	}
	g_ctrl_hwnd = NULL;
	return 0;
}

void hostseamless_start(void)
{
	if (!hostseamless_enabled() || g_thread)
		return;
	g_thread = CreateThread(NULL, 0, seamless_main, NULL, 0, NULL);
}

void hostseamless_shutdown(void)
{
	HWND hw = g_ctrl_hwnd;
	if (hw)
		PostMessageW(hw, WM_SEAMLESS_QUIT, 0, 0);
	if (g_thread) {
		WaitForSingleObject(g_thread, 1500);
		CloseHandle(g_thread);
		g_thread = NULL;
	}
}
