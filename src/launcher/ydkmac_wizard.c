/* SPDX-License-Identifier: MIT */
/*
 * ydkmac_wizard.c: 初心者向け 新規 macOS インストールウィザード (純 Win32 ネイティブ・Per-Monitor DPI v2 対応)。
 * Python / PowerShell に依存せず ydkmac_install.c を直接駆動し、6 ステップの進捗を分かりやすく表示する。
 */
#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <commctrl.h>
#include <commdlg.h>
#include <shlobj.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include "ydkmac_core.h"
#include "ydkmac_install.h"
#include "ydkmac_wizard.h"

#ifndef WM_DPICHANGED
#define WM_DPICHANGED 0x02E0
#endif
#ifndef PBS_MARQUEE
#define PBS_MARQUEE 0x08
#endif
#ifndef PBM_SETMARQUEE
#define PBM_SETMARQUEE (WM_USER + 10)
#endif

enum {
	WIZ_W = 600,
	WIZ_H = 496,
	WIZ_HDR_H = 60,
	WM_WIZ_CATALOG = WM_APP + 1,
	WM_WIZ_PROGRESS = WM_APP + 2,
	WM_WIZ_DONE = WM_APP + 3,
};

enum { WF_NONE = 0, WF_TITLE, WF_SEC, WF_BODY, WF_BOLD, WF_SMALL, WF_BTNBOLD, WF_MONO };

enum {
	/* ページ 0: 設定 */
	WID_BANNER = 1001,
	WID_SEC1,
	WID_SRC_CAT,
	WID_CAT_CB,
	WID_CAT_RELOAD,
	WID_SRC_LOCAL,
	WID_LOCAL_EDIT,
	WID_LOCAL_BROWSE,
	WID_SEC2,
	WID_DIR_LBL,
	WID_DIR_EDIT,
	WID_DIR_BROWSE,
	WID_SIZE_LBL,
	WID_SIZE_CB,
	WID_SIZE_HINT,
	WID_SEC3,
	WID_AOT_CHK,
	WID_START_BTN,
	WID_CANCEL_BTN,
	/* ページ 1: 進捗 */
	WID_STEPS_CARD = 2001,
	WID_PROG_HEAD,
	WID_PROG_DET,
	WID_PROG_BAR,
	WID_PROG_PCT,
	WID_PROG_LOG,
	WID_STOP_BTN,
};

struct wctl {
	HWND h;
	int x, y, w, hgt;
	int fk;
	int page; /* 0: 設定, 1: 進捗 */
};

struct wiz_state {
	HINSTANCE inst;
	HWND parent, hwnd;
	UINT dpi;
	HFONT fonts[8];
	HBRUSH brBg, brWhite;
	struct wctl ctls[40];
	int nctls;
	int page;
	int done_modal;
	int installed_ok;
	wchar_t root[MAX_PATH];
	wchar_t base_dir[MAX_PATH];
	wchar_t out_image[MAX_PATH];
	int prereq_ok;
	wchar_t prereq_msg[256];
	struct ydki_catalog_item cat[YDKI_MAX_CATALOG];
	int ncat;
	int cat_loading;
	wchar_t cat_err[256];
	int user_edited_dir;
	/* 進捗 */
	volatile LONG cancel;
	HANDLE worker;
	HANDLE cat_worker;
	int cur_step;
	int failed_step;
	int cur_pct;
	int marquee;
	int finished;
	DWORD t_start;
	wchar_t headline[160];
	wchar_t detail[256];
	wchar_t final_err[512];
	int start_hot, start_down;
	int syncing;
};

static const int kDiskSizesGB[4] = {64, 80, 120, 160};
static const wchar_t *const kDiskSizeLabels[4] = {L"64 GB", L"80 GB（おすすめ）", L"120 GB", L"160 GB"};

static const wchar_t *const kStepNames[YDKI_STEP_COUNT] = {
	L"1. IPSW ファイルのダウンロード",
	L"2. システムイメージの復号",
	L"3. ARM64 ファイル展開とディスク作成",
	L"4. macOS ボリュームの初期化 (1/2)",
	L"5. 起動スナップショットの作成 (2/2)",
	L"6. 高速化キャッシュ (AOT) の作成",
};

static int WS(const struct wiz_state *s, int v) { return MulDiv(v, (int)s->dpi, 96); }

static UINT wiz_query_dpi(HWND w)
{
	typedef UINT(WINAPI * fn_t)(HWND);
	HMODULE u = GetModuleHandleW(L"user32.dll");
	fn_t fn = u ? (fn_t)(void *)GetProcAddress(u, "GetDpiForWindow") : NULL;
	if (fn && w) {
		UINT d = fn(w);
		if (d >= 96)
			return d;
	}
	return 96;
}

static BOOL wiz_adjust_rect(RECT *r, DWORD st, DWORD ex, UINT dpi)
{
	typedef BOOL(WINAPI * fn_t)(LPRECT, DWORD, BOOL, DWORD, UINT);
	HMODULE u = GetModuleHandleW(L"user32.dll");
	fn_t fn = u ? (fn_t)(void *)GetProcAddress(u, "AdjustWindowRectExForDpi") : NULL;
	if (fn)
		return fn(r, st, FALSE, ex, dpi);
	return AdjustWindowRectEx(r, st, FALSE, ex);
}

static HFONT wiz_mkfont(UINT dpi, const wchar_t *face, int pt, int wt)
{
	return CreateFontW(-MulDiv(pt, (int)dpi, 72), 0, 0, 0, wt, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
			   CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, face);
}

static void wiz_create_fonts(struct wiz_state *s, HFONT old[8])
{
	HFONT prev[8];
	memcpy(prev, s->fonts, sizeof prev);
	s->fonts[WF_NONE] = NULL;
	s->fonts[WF_TITLE] = wiz_mkfont(s->dpi, L"Yu Gothic UI", 13, FW_BOLD);
	s->fonts[WF_SEC] = wiz_mkfont(s->dpi, L"Yu Gothic UI", 10, FW_SEMIBOLD);
	s->fonts[WF_BODY] = wiz_mkfont(s->dpi, L"Yu Gothic UI", 9, FW_NORMAL);
	s->fonts[WF_BOLD] = wiz_mkfont(s->dpi, L"Yu Gothic UI", 9, FW_BOLD);
	s->fonts[WF_SMALL] = wiz_mkfont(s->dpi, L"Yu Gothic UI", 8, FW_NORMAL);
	s->fonts[WF_BTNBOLD] = wiz_mkfont(s->dpi, L"Yu Gothic UI", 10, FW_BOLD);
	s->fonts[WF_MONO] = wiz_mkfont(s->dpi, L"Consolas", 8, FW_NORMAL);
	if (old)
		memcpy(old, prev, sizeof prev);
	else
		for (int i = 1; i < 8; i++)
			if (prev[i])
				DeleteObject(prev[i]);
}

static HWND wiz_add(struct wiz_state *s, const wchar_t *cls, const wchar_t *txt, DWORD st, DWORD ex, int x, int y, int w, int hgt, int id, int fk,
		    int page)
{
	if (page == s->page)
		st |= WS_VISIBLE;
	HWND c = CreateWindowExW(ex, cls, txt, WS_CHILD | st, WS(s, x), WS(s, y), WS(s, w), WS(s, hgt), s->hwnd, (HMENU)(INT_PTR)id, s->inst, NULL);
	if (c && fk > 0 && s->fonts[fk])
		SendMessageW(c, WM_SETFONT, (WPARAM)s->fonts[fk], FALSE);
	if (c && s->nctls < (int)(sizeof s->ctls / sizeof s->ctls[0]))
		s->ctls[s->nctls++] = (struct wctl){c, x, y, w, hgt, fk, page};
	return c;
}

static void wiz_switch_page(struct wiz_state *s, int p)
{
	s->page = p;
	for (int i = 0; i < s->nctls; i++)
		ShowWindow(s->ctls[i].h, s->ctls[i].page == p ? SW_SHOW : SW_HIDE);
	InvalidateRect(s->hwnd, NULL, TRUE);
}

static void suggest_out_dir(struct wiz_state *s)
{
	if (s->user_edited_dir)
		return;
	const wchar_t *ver = L"27.3";
	if (IsDlgButtonChecked(s->hwnd, WID_SRC_CAT) == BST_CHECKED && s->ncat > 0) {
		int idx = (int)SendDlgItemMessageW(s->hwnd, WID_CAT_CB, CB_GETCURSEL, 0, 0);
		if (idx >= 0 && idx < s->ncat)
			ver = s->cat[idx].version;
	}
	wchar_t cand[MAX_PATH];
	swprintf(cand, MAX_PATH, L"%ls\\ipsw-%ls", s->base_dir, ver);
	if (GetFileAttributesW(cand) != INVALID_FILE_ATTRIBUTES) {
		for (int n = 2; n <= 99; n++) {
			swprintf(cand, MAX_PATH, L"%ls\\ipsw-%ls-%d", s->base_dir, ver, n);
			if (GetFileAttributesW(cand) == INVALID_FILE_ATTRIBUTES)
				break;
		}
	}
	s->syncing = 1;
	SetDlgItemTextW(s->hwnd, WID_DIR_EDIT, cand);
	s->syncing = 0;
}

static void update_setup_enables(struct wiz_state *s)
{
	int use_cat = IsDlgButtonChecked(s->hwnd, WID_SRC_CAT) == BST_CHECKED;
	EnableWindow(GetDlgItem(s->hwnd, WID_CAT_CB), use_cat && !s->cat_loading && s->ncat > 0);
	EnableWindow(GetDlgItem(s->hwnd, WID_CAT_RELOAD), use_cat && !s->cat_loading);
	EnableWindow(GetDlgItem(s->hwnd, WID_LOCAL_EDIT), !use_cat);
	EnableWindow(GetDlgItem(s->hwnd, WID_LOCAL_BROWSE), !use_cat);

	int src_ok = 0;
	if (use_cat) {
		src_ok = !s->cat_loading && s->ncat > 0 && SendDlgItemMessageW(s->hwnd, WID_CAT_CB, CB_GETCURSEL, 0, 0) >= 0;
	} else {
		wchar_t tmp[512];
		GetDlgItemTextW(s->hwnd, WID_LOCAL_EDIT, tmp, 512);
		src_ok = tmp[0] != 0;
	}
	wchar_t dir[MAX_PATH];
	GetDlgItemTextW(s->hwnd, WID_DIR_EDIT, dir, MAX_PATH);
	EnableWindow(GetDlgItem(s->hwnd, WID_START_BTN), s->prereq_ok && src_ok && dir[0] != 0);
}

static void append_wiz_log(HWND edit, const wchar_t *line)
{
	if (!edit || !line || !line[0])
		return;
	SYSTEMTIME st;
	GetLocalTime(&st);
	wchar_t full[600];
	swprintf(full, 600, L"[%02u:%02u:%02u] %ls\r\n", st.wHour, st.wMinute, st.wSecond, line);
	int len = GetWindowTextLengthW(edit);
	SendMessageW(edit, EM_SETSEL, (WPARAM)len, (LPARAM)len);
	SendMessageW(edit, EM_REPLACESEL, FALSE, (LPARAM)full);
	SendMessageW(edit, EM_SCROLLCARET, 0, 0);
}

/* --- 非同期ワーカー --- */

static DWORD WINAPI cat_thread(void *arg)
{
	struct wiz_state *s = arg;
	struct ydki_catalog_item tmp[YDKI_MAX_CATALOG];
	wchar_t err[256] = L"";
	int n = ydki_fetch_catalog(tmp, YDKI_MAX_CATALOG, &s->cancel, err, 256);
	if (IsWindow(s->hwnd)) {
		if (n >= 0) {
			memcpy(s->cat, tmp, sizeof(tmp[0]) * (size_t)n);
			s->ncat = n;
			s->cat_err[0] = 0;
		} else {
			s->ncat = 0;
			wcsncpy(s->cat_err, err[0] ? err : L"一覧を取得できませんでした", 255);
		}
		PostMessageW(s->hwnd, WM_WIZ_CATALOG, 0, 0);
	}
	return 0;
}

static void start_catalog_fetch(struct wiz_state *s)
{
	if (s->cat_loading)
		return;
	s->cat_loading = 1;
	HWND cb = GetDlgItem(s->hwnd, WID_CAT_CB);
	SendMessageW(cb, CB_RESETCONTENT, 0, 0);
	SendMessageW(cb, CB_ADDSTRING, 0, (LPARAM)L"Apple サーバーから一覧を取得しています...");
	SendMessageW(cb, CB_SETCURSEL, 0, 0);
	update_setup_enables(s);
	if (s->cat_worker) {
		CloseHandle(s->cat_worker);
		s->cat_worker = NULL;
	}
	s->cat_worker = CreateThread(NULL, 0, cat_thread, s, 0, NULL);
}

struct install_run_args {
	struct wiz_state *s;
	struct ydki_opts opts;
};

static void install_cb(const struct ydki_progress *p, void *ctx)
{
	struct wiz_state *s = ctx;
	if (!IsWindow(s->hwnd))
		return;
	struct ydki_progress *copy = malloc(sizeof *copy);
	if (!copy)
		return;
	*copy = *p;
	if (!PostMessageW(s->hwnd, WM_WIZ_PROGRESS, 0, (LPARAM)copy))
		free(copy);
}

static DWORD WINAPI install_thread(void *arg)
{
	struct install_run_args *a = arg;
	struct wiz_state *s = a->s;
	wchar_t img[MAX_PATH] = L"", err[512] = L"";
	int r = ydki_run_install(s->root, &a->opts, install_cb, s, &s->cancel, img, MAX_PATH, err, 512);
	if (r == 0)
		wcsncpy(s->out_image, img, MAX_PATH - 1);
	else
		wcsncpy(s->final_err, err, 511);
	if (IsWindow(s->hwnd))
		PostMessageW(s->hwnd, WM_WIZ_DONE, (WPARAM)r, 0);
	free(a);
	return 0;
}

/* --- 描画 --- */

static void draw_wiz_btn(struct wiz_state *s, const DRAWITEMSTRUCT *dis)
{
	HDC dc = dis->hDC;
	RECT r = dis->rcItem;
	int disabled = (dis->itemState & ODS_DISABLED) != 0;
	int pressed = ((dis->itemState & ODS_SELECTED) != 0) || s->start_down;

	COLORREF fill = disabled ? RGB(203, 213, 225) : pressed ? RGB(0, 82, 155) : s->start_hot ? RGB(16, 118, 206) : RGB(0, 103, 192);
	COLORREF border = disabled ? RGB(180, 192, 208) : RGB(0, 90, 170);
	COLORREF fg = disabled ? RGB(100, 116, 139) : RGB(255, 255, 255);

	FillRect(dc, &r, s->brBg);
	HBRUSH br = CreateSolidBrush(fill);
	HPEN pen = CreatePen(PS_SOLID, 1, border);
	HGDIOBJ ob = SelectObject(dc, br), op = SelectObject(dc, pen);
	RoundRect(dc, r.left, r.top, r.right, r.bottom, WS(s, 7), WS(s, 7));
	SelectObject(dc, ob);
	SelectObject(dc, op);
	DeleteObject(br);
	DeleteObject(pen);

	wchar_t txt[64];
	GetWindowTextW(dis->hwndItem, txt, 64);
	SetBkMode(dc, TRANSPARENT);
	SetTextColor(dc, fg);
	HGDIOBJ of = SelectObject(dc, s->fonts[WF_BTNBOLD]);
	DrawTextW(dc, txt, -1, &r, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
	SelectObject(dc, of);
}

static void draw_banner(struct wiz_state *s, const DRAWITEMSTRUCT *dis)
{
	HDC dc = dis->hDC;
	RECT r = dis->rcItem;
	FillRect(dc, &r, s->brBg);
	COLORREF bg = s->prereq_ok ? RGB(220, 252, 231) : RGB(254, 226, 226);
	COLORREF bd = s->prereq_ok ? RGB(134, 239, 172) : RGB(252, 165, 165);
	COLORREF fg = s->prereq_ok ? RGB(21, 128, 61) : RGB(185, 28, 28);
	HBRUSH br = CreateSolidBrush(bg);
	HPEN pen = CreatePen(PS_SOLID, 1, bd);
	HGDIOBJ ob = SelectObject(dc, br), op = SelectObject(dc, pen);
	RoundRect(dc, r.left, r.top, r.right, r.bottom, WS(s, 6), WS(s, 6));
	SelectObject(dc, ob);
	SelectObject(dc, op);
	DeleteObject(br);
	DeleteObject(pen);

	SetBkMode(dc, TRANSPARENT);
	SetTextColor(dc, fg);
	HGDIOBJ of = SelectObject(dc, s->fonts[WF_BOLD]);
	RECT tr = {r.left + WS(s, 12), r.top, r.right - WS(s, 10), r.bottom};
	wchar_t msg[300];
	if (s->prereq_ok)
		wcscpy(msg, L"✓  新規インストールの準備が整っています（Python・PowerShell 不要）");
	else
		swprintf(msg, 300, L"✗  %ls", s->prereq_msg);
	DrawTextW(dc, msg, -1, &tr, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
	SelectObject(dc, of);
}

static void draw_steps_card(struct wiz_state *s, const DRAWITEMSTRUCT *dis)
{
	HDC dc = dis->hDC;
	RECT r = dis->rcItem;
	FillRect(dc, &r, s->brBg);
	HBRUSH br = CreateSolidBrush(RGB(255, 255, 255));
	HPEN pen = CreatePen(PS_SOLID, 1, RGB(226, 232, 240));
	HGDIOBJ ob = SelectObject(dc, br), op = SelectObject(dc, pen);
	RoundRect(dc, r.left, r.top, r.right, r.bottom, WS(s, 8), WS(s, 8));
	SelectObject(dc, ob);
	SelectObject(dc, op);
	DeleteObject(br);
	DeleteObject(pen);

	SetBkMode(dc, TRANSPARENT);
	int rowH = WS(s, 25);
	int y0 = r.top + WS(s, 8);
	for (int i = 0; i < YDKI_STEP_COUNT; i++) {
		int y = y0 + i * rowH;
		const wchar_t *mark = L"○";
		COLORREF col = RGB(148, 163, 184);
		int bold = 0;
		if (s->failed_step == i) {
			mark = L"✗";
			col = RGB(220, 38, 38);
			bold = 1;
		} else if (s->finished && s->installed_ok) {
			mark = L"✓";
			col = RGB(22, 163, 74);
		} else if (i < s->cur_step) {
			mark = L"✓";
			col = RGB(22, 163, 74);
		} else if (i == s->cur_step) {
			mark = L"●";
			col = RGB(0, 103, 192);
			bold = 1;
		}
		HGDIOBJ of = SelectObject(dc, s->fonts[bold ? WF_BOLD : WF_BODY]);
		SetTextColor(dc, col);
		RECT rm = {r.left + WS(s, 14), y, r.left + WS(s, 34), y + rowH};
		DrawTextW(dc, mark, -1, &rm, DT_CENTER | DT_VCENTER | DT_SINGLELINE);

		SetTextColor(dc, bold ? RGB(15, 23, 42) : (i < s->cur_step || (s->finished && s->installed_ok)) ? RGB(51, 65, 85) : RGB(100, 116, 139));
		RECT rt = {r.left + WS(s, 38), y, r.right - WS(s, 14), y + rowH};
		DrawTextW(dc, kStepNames[i], -1, &rt, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
		SelectObject(dc, of);
	}
}

static LRESULT CALLBACK wiz_start_sub(HWND w, UINT m, WPARAM wp, LPARAM lp, UINT_PTR uid, DWORD_PTR ref)
{
	(void)uid;
	struct wiz_state *s = (struct wiz_state *)ref;
	if (m == WM_MOUSEMOVE && !s->start_hot) {
		s->start_hot = 1;
		TRACKMOUSEEVENT t = {sizeof t, TME_LEAVE, w, 0};
		TrackMouseEvent(&t);
		InvalidateRect(w, NULL, FALSE);
	} else if (m == WM_MOUSELEAVE) {
		s->start_hot = 0;
		s->start_down = 0;
		InvalidateRect(w, NULL, FALSE);
	} else if (m == WM_LBUTTONDOWN) {
		s->start_down = 1;
		InvalidateRect(w, NULL, FALSE);
	} else if (m == WM_LBUTTONUP) {
		s->start_down = 0;
		InvalidateRect(w, NULL, FALSE);
	}
	return DefSubclassProc(w, m, wp, lp);
}

static void wiz_build_controls(struct wiz_state *s)
{
	const int M = 20, W = WIZ_W - 40;
	s->nctls = 0;

	/* === ページ 0: 設定 === */
	int y = WIZ_HDR_H + 14;
	wiz_add(s, L"STATIC", L"", SS_OWNERDRAW, 0, M, y, W, 32, WID_BANNER, WF_BODY, 0);

	y += 44;
	wiz_add(s, L"STATIC", L"1. インストールする macOS", 0, 0, M, y, W, 20, WID_SEC1, WF_SEC, 0);
	y += 24;
	wiz_add(s, L"BUTTON", L"Apple サーバーからダウンロード（おすすめ）", WS_TABSTOP | WS_GROUP | BS_AUTORADIOBUTTON, 0, M + 4, y, 320, 22, WID_SRC_CAT,
		WF_BODY, 0);
	y += 26;
	wiz_add(s, L"COMBOBOX", L"", WS_TABSTOP | CBS_DROPDOWNLIST | WS_VSCROLL, 0, M + 22, y, W - 102, 200, WID_CAT_CB, WF_BODY, 0);
	wiz_add(s, L"BUTTON", L"再読込", WS_TABSTOP | BS_PUSHBUTTON, 0, M + W - 72, y - 1, 72, 26, WID_CAT_RELOAD, WF_BODY, 0);

	y += 34;
	wiz_add(s, L"BUTTON", L"手元の IPSW ファイル / URL を指定", WS_TABSTOP | BS_AUTORADIOBUTTON, 0, M + 4, y, 280, 22, WID_SRC_LOCAL, WF_BODY, 0);
	y += 26;
	wiz_add(s, L"EDIT", L"", WS_TABSTOP | ES_AUTOHSCROLL, WS_EX_CLIENTEDGE, M + 22, y, W - 102, 24, WID_LOCAL_EDIT, WF_BODY, 0);
	wiz_add(s, L"BUTTON", L"参照...", WS_TABSTOP | BS_PUSHBUTTON, 0, M + W - 72, y - 1, 72, 26, WID_LOCAL_BROWSE, WF_BODY, 0);

	y += 38;
	wiz_add(s, L"STATIC", L"2. 保存先フォルダとディスク容量", 0, 0, M, y, W, 20, WID_SEC2, WF_SEC, 0);
	y += 24;
	wiz_add(s, L"STATIC", L"保存先:", 0, 0, M + 4, y + 4, 52, 18, WID_DIR_LBL, WF_BODY, 0);
	wiz_add(s, L"EDIT", L"", WS_TABSTOP | ES_AUTOHSCROLL, WS_EX_CLIENTEDGE, M + 58, y, W - 138, 24, WID_DIR_EDIT, WF_BODY, 0);
	wiz_add(s, L"BUTTON", L"参照...", WS_TABSTOP | BS_PUSHBUTTON, 0, M + W - 72, y - 1, 72, 26, WID_DIR_BROWSE, WF_BODY, 0);

	y += 32;
	wiz_add(s, L"STATIC", L"ディスク上限:", 0, 0, M + 4, y + 4, 82, 18, WID_SIZE_LBL, WF_BODY, 0);
	HWND cbSz = wiz_add(s, L"COMBOBOX", L"", WS_TABSTOP | CBS_DROPDOWNLIST, 0, M + 90, y, 160, 140, WID_SIZE_CB, WF_BODY, 0);
	for (int i = 0; i < 4; i++)
		SendMessageW(cbSz, CB_ADDSTRING, 0, (LPARAM)kDiskSizeLabels[i]);
	SendMessageW(cbSz, CB_SETCURSEL, 1, 0); /* 80 GB */
	y += 28;
	wiz_add(s, L"STATIC", L"※ 省容量ディスクのため、実際に使用した分だけ空き容量を消費します", 0, 0, M + 4, y, W - 4, 18, WID_SIZE_HINT, WF_SMALL, 0);

	y += 28;
	wiz_add(s, L"STATIC", L"3. オプション", 0, 0, M, y, W, 20, WID_SEC3, WF_SEC, 0);
	y += 24;
	wiz_add(s, L"BUTTON", L"インストール後に高速化キャッシュ (AOT) も作成する（初回起動を高速化）", WS_TABSTOP | WS_GROUP | BS_AUTOCHECKBOX, 0, M + 4, y,
		W - 4, 22, WID_AOT_CHK, WF_BODY, 0);

	y = WIZ_H - 52;
	HWND bGo = wiz_add(s, L"BUTTON", L"インストールを開始", WS_TABSTOP | BS_OWNERDRAW, 0, M + W - 280, y, 176, 36, WID_START_BTN, WF_BTNBOLD, 0);
	SetWindowSubclass(bGo, wiz_start_sub, 1, (DWORD_PTR)s);
	wiz_add(s, L"BUTTON", L"キャンセル", WS_TABSTOP | BS_PUSHBUTTON, 0, M + W - 92, y, 92, 36, WID_CANCEL_BTN, WF_BODY, 0);

	/* === ページ 1: 進捗 === */
	y = WIZ_HDR_H + 14;
	wiz_add(s, L"STATIC", L"", SS_OWNERDRAW, 0, M, y, W, 168, WID_STEPS_CARD, WF_BODY, 1);
	y += 180;
	wiz_add(s, L"STATIC", L"インストールを準備しています...", 0, 0, M, y, W, 22, WID_PROG_HEAD, WF_SEC, 1);
	y += 22;
	wiz_add(s, L"STATIC", L"", SS_LEFTNOWORDWRAP | SS_ENDELLIPSIS, 0, M, y, W, 18, WID_PROG_DET, WF_SMALL, 1);
	y += 22;
	HWND pb = wiz_add(s, PROGRESS_CLASSW, L"", PBS_SMOOTH, 0, M, y, W - 54, 20, WID_PROG_BAR, WF_NONE, 1);
	SendMessageW(pb, PBM_SETRANGE32, 0, 1000);
	wiz_add(s, L"STATIC", L"0%", SS_RIGHT, 0, M + W - 48, y + 2, 48, 18, WID_PROG_PCT, WF_BOLD, 1);
	y += 28;
	HWND elog = wiz_add(s, L"EDIT", L"", WS_TABSTOP | ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL | WS_VSCROLL, WS_EX_CLIENTEDGE, M, y, W, 100,
			    WID_PROG_LOG, WF_MONO, 1);
	SendMessageW(elog, EM_SETLIMITTEXT, 0, 0);

	y = WIZ_H - 50;
	wiz_add(s, L"BUTTON", L"インストールを中止", WS_TABSTOP | BS_PUSHBUTTON, 0, M + W - 156, y, 156, 34, WID_STOP_BTN, WF_BODY, 1);
}

static void wiz_relayout(struct wiz_state *s, UINT new_dpi, const RECT *sug)
{
	if (new_dpi < 96)
		new_dpi = 96;
	s->dpi = new_dpi;
	HFONT old[8];
	wiz_create_fonts(s, old);
	for (int i = 0; i < s->nctls; i++)
		if (s->ctls[i].fk > 0 && s->fonts[s->ctls[i].fk])
			SendMessageW(s->ctls[i].h, WM_SETFONT, (WPARAM)s->fonts[s->ctls[i].fk], FALSE);
	HDWP dwp = BeginDeferWindowPos(s->nctls);
	for (int i = 0; i < s->nctls; i++) {
		const struct wctl *c = &s->ctls[i];
		if (dwp)
			dwp = DeferWindowPos(dwp, c->h, NULL, WS(s, c->x), WS(s, c->y), WS(s, c->w), WS(s, c->hgt), SWP_NOZORDER | SWP_NOACTIVATE);
		else
			SetWindowPos(c->h, NULL, WS(s, c->x), WS(s, c->y), WS(s, c->w), WS(s, c->hgt), SWP_NOZORDER | SWP_NOACTIVATE);
	}
	if (dwp)
		EndDeferWindowPos(dwp);
	for (int i = 1; i < 8; i++)
		if (old[i])
			DeleteObject(old[i]);

	RECT cr = {0, 0, WS(s, WIZ_W), WS(s, WIZ_H)};
	wiz_adjust_rect(&cr, (DWORD)GetWindowLongW(s->hwnd, GWL_STYLE), (DWORD)GetWindowLongW(s->hwnd, GWL_EXSTYLE), s->dpi);
	int ww = cr.right - cr.left, wh = cr.bottom - cr.top;
	if (sug)
		SetWindowPos(s->hwnd, NULL, sug->left, sug->top, ww, wh, SWP_NOZORDER | SWP_NOACTIVATE);
	else
		SetWindowPos(s->hwnd, NULL, 0, 0, ww, wh, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
	RedrawWindow(s->hwnd, NULL, NULL, RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN | RDW_UPDATENOW);
}

static void wiz_begin_install(struct wiz_state *s)
{
	struct install_run_args *a = calloc(1, sizeof *a);
	if (!a)
		return;
	a->s = s;
	if (IsDlgButtonChecked(s->hwnd, WID_SRC_CAT) == BST_CHECKED) {
		int idx = (int)SendDlgItemMessageW(s->hwnd, WID_CAT_CB, CB_GETCURSEL, 0, 0);
		if (idx >= 0 && idx < s->ncat)
			wcsncpy(a->opts.source, s->cat[idx].url, 511);
	} else {
		GetDlgItemTextW(s->hwnd, WID_LOCAL_EDIT, a->opts.source, 512);
	}
	GetDlgItemTextW(s->hwnd, WID_DIR_EDIT, a->opts.out_dir, MAX_PATH);
	int szIdx = (int)SendDlgItemMessageW(s->hwnd, WID_SIZE_CB, CB_GETCURSEL, 0, 0);
	a->opts.size_gb = (szIdx >= 0 && szIdx < 4) ? kDiskSizesGB[szIdx] : 80;
	a->opts.build_aot = IsDlgButtonChecked(s->hwnd, WID_AOT_CHK) == BST_CHECKED;
	a->opts.cpus = 6;

	if (wcschr(a->opts.out_dir, L' ')) {
		free(a);
		MessageBoxW(s->hwnd, L"保存先フォルダのパスにスペースを含めないでください。", L"保存先の確認", MB_OK | MB_ICONWARNING);
		return;
	}

	InterlockedExchange(&s->cancel, 0);
	s->cur_step = 0;
	s->failed_step = -1;
	s->cur_pct = 0;
	s->finished = 0;
	s->installed_ok = 0;
	s->t_start = GetTickCount();
	wcscpy(s->headline, L"インストールを開始しています...");
	s->detail[0] = 0;
	SetDlgItemTextW(s->hwnd, WID_PROG_LOG, L"");
	SetDlgItemTextW(s->hwnd, WID_STOP_BTN, L"インストールを中止");
	wiz_switch_page(s, 1);
	SetTimer(s->hwnd, 2, 1000, NULL);
	s->worker = CreateThread(NULL, 0, install_thread, a, 0, NULL);
}

static LRESULT CALLBACK wiz_proc(HWND w, UINT m, WPARAM wp, LPARAM lp)
{
	struct wiz_state *s = (struct wiz_state *)(LONG_PTR)GetWindowLongPtrW(w, GWLP_USERDATA);
	if (m == WM_NCCREATE) {
		const CREATESTRUCTW *cs = (const CREATESTRUCTW *)lp;
		s = cs->lpCreateParams;
		SetWindowLongPtrW(w, GWLP_USERDATA, (LONG_PTR)s);
		s->hwnd = w;
		return TRUE;
	}
	if (!s)
		return DefWindowProcW(w, m, wp, lp);

	switch (m) {
	case WM_CREATE: {
		s->dpi = wiz_query_dpi(w);
		s->brBg = CreateSolidBrush(RGB(248, 250, 252));
		s->brWhite = CreateSolidBrush(RGB(255, 255, 255));
		wiz_create_fonts(s, NULL);
		s->prereq_ok = ydki_check_prereqs(s->root, s->prereq_msg, 256);
		s->syncing = 1;
		wiz_build_controls(s);
		CheckDlgButton(w, WID_SRC_CAT, BST_CHECKED);
		CheckDlgButton(w, WID_AOT_CHK, BST_CHECKED);
		s->syncing = 0;
		suggest_out_dir(s);
		update_setup_enables(s);
		RECT cr = {0, 0, WS(s, WIZ_W), WS(s, WIZ_H)};
		wiz_adjust_rect(&cr, (DWORD)GetWindowLongW(w, GWL_STYLE), (DWORD)GetWindowLongW(w, GWL_EXSTYLE), s->dpi);
		RECT pr;
		GetWindowRect(s->parent, &pr);
		int ww = cr.right - cr.left, wh = cr.bottom - cr.top;
		int x = pr.left + ((pr.right - pr.left) - ww) / 2;
		int y = pr.top + ((pr.bottom - pr.top) - wh) / 2;
		SetWindowPos(w, NULL, x, y, ww, wh, SWP_NOZORDER);
		start_catalog_fetch(s);
		return 0;
	}
	case WM_DPICHANGED:
		wiz_relayout(s, HIWORD(wp), (const RECT *)lp);
		return 0;
	case WM_PAINT: {
		PAINTSTRUCT ps;
		HDC dc = BeginPaint(w, &ps);
		RECT cr;
		GetClientRect(w, &cr);
		FillRect(dc, &cr, s->brBg);
		RECT hdr = {0, 0, cr.right, WS(s, WIZ_HDR_H)};
		FillRect(dc, &hdr, s->brWhite);
		HPEN p = CreatePen(PS_SOLID, 1, RGB(226, 232, 240));
		HGDIOBJ op = SelectObject(dc, p);
		MoveToEx(dc, 0, hdr.bottom - 1, NULL);
		LineTo(dc, cr.right, hdr.bottom - 1);
		SelectObject(dc, op);
		DeleteObject(p);
		SetBkMode(dc, TRANSPARENT);
		HGDIOBJ of = SelectObject(dc, s->fonts[WF_TITLE]);
		SetTextColor(dc, RGB(15, 23, 42));
		RECT rt = {WS(s, 20), WS(s, 10), cr.right - WS(s, 20), WS(s, 36)};
		DrawTextW(dc, L"新規 macOS をインストール", -1, &rt, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
		SelectObject(dc, s->fonts[WF_SMALL]);
		SetTextColor(dc, RGB(100, 116, 139));
		RECT rs = {WS(s, 20), WS(s, 35), cr.right - WS(s, 20), WS(s, 54)};
		DrawTextW(dc, L"Apple Silicon (ARM64e) 向け IPSW から新しい macOS 環境を自動作成します", -1, &rs, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
		SelectObject(dc, of);
		EndPaint(w, &ps);
		return 0;
	}
	case WM_CTLCOLORSTATIC:
	case WM_CTLCOLORBTN: {
		HDC dc = (HDC)wp;
		int id = GetDlgCtrlID((HWND)lp);
		SetBkMode(dc, TRANSPARENT);
		if (id == WID_SIZE_HINT || id == WID_PROG_DET)
			SetTextColor(dc, RGB(100, 116, 139));
		else
			SetTextColor(dc, RGB(15, 23, 42));
		return (LRESULT)s->brBg;
	}
	case WM_DRAWITEM: {
		const DRAWITEMSTRUCT *dis = (const DRAWITEMSTRUCT *)lp;
		if (dis->CtlID == WID_START_BTN) {
			draw_wiz_btn(s, dis);
			return TRUE;
		}
		if (dis->CtlID == WID_BANNER) {
			draw_banner(s, dis);
			return TRUE;
		}
		if (dis->CtlID == WID_STEPS_CARD) {
			draw_steps_card(s, dis);
			return TRUE;
		}
		break;
	}
	case WM_WIZ_CATALOG: {
		s->cat_loading = 0;
		HWND cb = GetDlgItem(w, WID_CAT_CB);
		SendMessageW(cb, CB_RESETCONTENT, 0, 0);
		if (s->ncat > 0) {
			for (int i = 0; i < s->ncat; i++) {
				wchar_t line[160];
				swprintf(line, 160, L"macOS %ls  (%ls)  —  %.1f GB%ls", s->cat[i].version, s->cat[i].build,
					 (double)s->cat[i].filesize / 1e9, s->cat[i].signed_ok ? L"  [署名あり]" : L"");
				SendMessageW(cb, CB_ADDSTRING, 0, (LPARAM)line);
			}
			SendMessageW(cb, CB_SETCURSEL, 0, 0);
			suggest_out_dir(s);
		} else {
			wchar_t msg[300];
			swprintf(msg, 300, L"取得できませんでした（%ls）", s->cat_err[0] ? s->cat_err : L"ネットワークを確認");
			SendMessageW(cb, CB_ADDSTRING, 0, (LPARAM)msg);
			SendMessageW(cb, CB_SETCURSEL, 0, 0);
		}
		update_setup_enables(s);
		return 0;
	}
	case WM_WIZ_PROGRESS: {
		struct ydki_progress *p = (struct ydki_progress *)lp;
		if (p) {
			s->cur_step = p->step;
			s->cur_pct = p->pct;
			wcsncpy(s->headline, p->headline, 159);
			wcsncpy(s->detail, p->detail, 255);
			SetDlgItemTextW(w, WID_PROG_HEAD, s->headline);
			DWORD el = (GetTickCount() - s->t_start) / 1000;
			wchar_t det[320];
			if (s->detail[0])
				swprintf(det, 320, L"%ls    （経過 %lu:%02lu）", s->detail, (unsigned long)(el / 60), (unsigned long)(el % 60));
			else
				swprintf(det, 320, L"経過 %lu:%02lu", (unsigned long)(el / 60), (unsigned long)(el % 60));
			SetDlgItemTextW(w, WID_PROG_DET, det);

			HWND pb = GetDlgItem(w, WID_PROG_BAR);
			if (p->pct < 0) {
				if (!s->marquee) {
					SetWindowLongW(pb, GWL_STYLE, GetWindowLongW(pb, GWL_STYLE) | PBS_MARQUEE);
					SendMessageW(pb, PBM_SETMARQUEE, TRUE, 40);
					s->marquee = 1;
				}
				SetDlgItemTextW(w, WID_PROG_PCT, L"処理中");
			} else {
				if (s->marquee) {
					SendMessageW(pb, PBM_SETMARQUEE, FALSE, 0);
					SetWindowLongW(pb, GWL_STYLE, GetWindowLongW(pb, GWL_STYLE) & ~PBS_MARQUEE);
					s->marquee = 0;
				}
				SendMessageW(pb, PBM_SETPOS, (WPARAM)p->pct, 0);
				wchar_t pt[16];
				swprintf(pt, 16, L"%d%%", p->pct / 10);
				SetDlgItemTextW(w, WID_PROG_PCT, pt);
			}
			if (p->log_line[0])
				append_wiz_log(GetDlgItem(w, WID_PROG_LOG), p->log_line);
			InvalidateRect(GetDlgItem(w, WID_STEPS_CARD), NULL, FALSE);
			free(p);
		}
		return 0;
	}
	case WM_WIZ_DONE: {
		int r = (int)wp;
		KillTimer(w, 2);
		s->finished = 1;
		HWND pb = GetDlgItem(w, WID_PROG_BAR);
		if (s->marquee) {
			SendMessageW(pb, PBM_SETMARQUEE, FALSE, 0);
			SetWindowLongW(pb, GWL_STYLE, GetWindowLongW(pb, GWL_STYLE) & ~PBS_MARQUEE);
			s->marquee = 0;
		}
		if (r == 0) {
			s->installed_ok = 1;
			SendMessageW(pb, PBM_SETPOS, 1000, 0);
			SetDlgItemTextW(w, WID_PROG_PCT, L"100%");
			SetDlgItemTextW(w, WID_PROG_HEAD, L"インストールが完了しました！");
			SetDlgItemTextW(w, WID_PROG_DET, L"「完了して閉じる」を押すと、メイン画面からすぐに起動できます。");
			append_wiz_log(GetDlgItem(w, WID_PROG_LOG), L"すべての工程が正常に完了しました。");
			SetDlgItemTextW(w, WID_STOP_BTN, L"完了して閉じる");
		} else if (r == 1) {
			s->failed_step = s->cur_step;
			SetDlgItemTextW(w, WID_PROG_HEAD, L"インストールを中止しました");
			SetDlgItemTextW(w, WID_PROG_DET, L"途中までダウンロードしたファイルは次回再開できます。");
			append_wiz_log(GetDlgItem(w, WID_PROG_LOG), L"ユーザーの操作により中止されました。");
			SetDlgItemTextW(w, WID_STOP_BTN, L"閉じる");
		} else {
			s->failed_step = s->cur_step;
			SetDlgItemTextW(w, WID_PROG_HEAD, L"インストール中にエラーが発生しました");
			SetDlgItemTextW(w, WID_PROG_DET, s->final_err);
			append_wiz_log(GetDlgItem(w, WID_PROG_LOG), s->final_err);
			SetDlgItemTextW(w, WID_STOP_BTN, L"閉じる");
			MessageBoxW(w, s->final_err, L"インストールエラー", MB_OK | MB_ICONERROR);
		}
		InvalidateRect(GetDlgItem(w, WID_STEPS_CARD), NULL, FALSE);
		return 0;
	}
	case WM_TIMER:
		if (wp == 2 && s->page == 1 && !s->finished) {
			DWORD el = (GetTickCount() - s->t_start) / 1000;
			wchar_t det[320];
			if (s->detail[0])
				swprintf(det, 320, L"%ls    （経過 %lu:%02lu）", s->detail, (unsigned long)(el / 60), (unsigned long)(el % 60));
			else
				swprintf(det, 320, L"経過 %lu:%02lu", (unsigned long)(el / 60), (unsigned long)(el % 60));
			SetDlgItemTextW(w, WID_PROG_DET, det);
		}
		return 0;
	case WM_COMMAND: {
		int id = LOWORD(wp), code = HIWORD(wp);
		if (s->syncing)
			return 0;
		switch (id) {
		case WID_SRC_CAT:
		case WID_SRC_LOCAL:
			update_setup_enables(s);
			suggest_out_dir(s);
			return 0;
		case WID_CAT_CB:
			if (code == CBN_SELCHANGE) {
				suggest_out_dir(s);
				update_setup_enables(s);
			}
			return 0;
		case WID_CAT_RELOAD:
			start_catalog_fetch(s);
			return 0;
		case WID_LOCAL_EDIT:
			if (code == EN_CHANGE)
				update_setup_enables(s);
			return 0;
		case WID_DIR_EDIT:
			if (code == EN_CHANGE) {
				s->user_edited_dir = 1;
				update_setup_enables(s);
			}
			return 0;
		case WID_LOCAL_BROWSE: {
			wchar_t p[MAX_PATH] = L"";
			OPENFILENAMEW ofn = {
				.lStructSize = sizeof ofn,
				.hwndOwner = w,
				.lpstrFilter = L"macOS IPSW ファイル (*.ipsw)\0*.ipsw\0すべてのファイル (*.*)\0*.*\0",
				.lpstrFile = p,
				.nMaxFile = MAX_PATH,
				.lpstrTitle = L"IPSW ファイルを選択",
				.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR,
			};
			if (GetOpenFileNameW(&ofn)) {
				SetDlgItemTextW(w, WID_LOCAL_EDIT, p);
				update_setup_enables(s);
			}
			return 0;
		}
		case WID_DIR_BROWSE: {
			BROWSEINFOW bi = {
				.hwndOwner = w,
				.lpszTitle = L"新しい macOS 環境の保存先フォルダを選択",
				.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE,
			};
			PIDLIST_ABSOLUTE pid = SHBrowseForFolderW(&bi);
			if (pid) {
				wchar_t p[MAX_PATH];
				if (SHGetPathFromIDListW(pid, p)) {
					s->user_edited_dir = 1;
					SetDlgItemTextW(w, WID_DIR_EDIT, p);
					update_setup_enables(s);
				}
				CoTaskMemFree(pid);
			}
			return 0;
		}
		case WID_START_BTN:
			wiz_begin_install(s);
			return 0;
		case WID_CANCEL_BTN:
			SendMessageW(w, WM_CLOSE, 0, 0);
			return 0;
		case WID_STOP_BTN:
			if (s->finished) {
				s->done_modal = 1;
				DestroyWindow(w);
			} else if (MessageBoxW(w, L"実行中のインストールを中止しますか？", L"中止の確認", MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2) ==
				   IDYES) {
				InterlockedExchange(&s->cancel, 1);
				EnableWindow(GetDlgItem(w, WID_STOP_BTN), FALSE);
				SetDlgItemTextW(w, WID_PROG_HEAD, L"中止処理を行っています...");
			}
			return 0;
		}
		break;
	}
	case WM_CLOSE:
		if (s->page == 1 && !s->finished) {
			if (MessageBoxW(w, L"インストールが実行中です。中止して閉じますか？", L"中止の確認", MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) !=
			    IDYES)
				return 0;
			InterlockedExchange(&s->cancel, 1);
			if (s->worker)
				WaitForSingleObject(s->worker, 8000);
		} else {
			InterlockedExchange(&s->cancel, 1);
		}
		s->done_modal = 1;
		DestroyWindow(w);
		return 0;
	case WM_DESTROY:
		KillTimer(w, 2);
		for (int i = 1; i < 8; i++)
			if (s->fonts[i])
				DeleteObject(s->fonts[i]);
		if (s->brBg)
			DeleteObject(s->brBg);
		if (s->brWhite)
			DeleteObject(s->brWhite);
		return 0;
	}
	return DefWindowProcW(w, m, wp, lp);
}

int ydk_show_install_wizard(HWND parent, HINSTANCE inst, const wchar_t *root, const wchar_t *default_base_dir, wchar_t *out_image,
			    size_t out_image_cap)
{
	static int reg = 0;
	if (!reg) {
		WNDCLASSEXW wc = {
			.cbSize = sizeof wc,
			.style = CS_HREDRAW | CS_VREDRAW,
			.lpfnWndProc = wiz_proc,
			.hInstance = inst,
			.hIcon = LoadIconW(NULL, IDI_APPLICATION),
			.hCursor = LoadCursorW(NULL, IDC_ARROW),
			.lpszClassName = L"YdkMacInstallWizWnd",
		};
		RegisterClassExW(&wc);
		reg = 1;
	}

	struct wiz_state *s = calloc(1, sizeof *s);
	if (!s)
		return 0;
	s->inst = inst;
	s->parent = parent;
	s->failed_step = -1;
	wcsncpy(s->root, root, MAX_PATH - 1);
	if (default_base_dir && default_base_dir[0])
		wcsncpy(s->base_dir, default_base_dir, MAX_PATH - 1);
	else
		swprintf(s->base_dir, MAX_PATH, L"%ls\\download", root);

	DWORD st = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU;
	HWND w = CreateWindowExW(0, L"YdkMacInstallWizWnd", L"新規 macOS をインストール", st, CW_USEDEFAULT, CW_USEDEFAULT, 600, 500,
				 parent, NULL, inst, s);
	if (!w) {
		free(s);
		return 0;
	}

	EnableWindow(parent, FALSE);
	ShowWindow(w, SW_SHOW);
	UpdateWindow(w);

	MSG msg;
	while (!s->done_modal && GetMessageW(&msg, NULL, 0, 0) > 0) {
		if (!IsWindow(w))
			break;
		if (!IsDialogMessageW(w, &msg)) {
			TranslateMessage(&msg);
			DispatchMessageW(&msg);
		}
	}

	EnableWindow(parent, TRUE);
	SetForegroundWindow(parent);

	if (s->cat_worker) {
		WaitForSingleObject(s->cat_worker, 3000);
		CloseHandle(s->cat_worker);
	}
	if (s->worker) {
		WaitForSingleObject(s->worker, 5000);
		CloseHandle(s->worker);
	}
	int ok = s->installed_ok;
	if (ok && out_image && out_image_cap > 0) {
		wcsncpy(out_image, s->out_image, out_image_cap - 1);
		out_image[out_image_cap - 1] = 0;
	}
	free(s);
	return ok;
}

/* ============================================================================
 * 高速化キャッシュ (AOT) 後付け作成モーダルダイアログ (Per-Monitor DPI v2 対応)
 * ============================================================================ */

enum {
	AOT_W = 540,
	AOT_H = 300,
	AOT_HDR_H = 56,
	WM_AOT_PROG = WM_APP + 11,
	WM_AOT_DONE = WM_APP + 12,
	AID_HEAD = 3001,
	AID_DET,
	AID_BAR,
	AID_LOG,
	AID_STOP,
};

struct aot_dlg {
	HINSTANCE inst;
	HWND parent, hwnd;
	UINT dpi;
	HFONT fonts[8];
	HBRUSH brBg, brWhite;
	struct wctl ctls[12];
	int nctls;
	wchar_t root[MAX_PATH];
	wchar_t ipsw_dir[MAX_PATH];
	wchar_t version[32];
	wchar_t label[128];
	int force_rebuild;
	volatile LONG cancel;
	HANDLE worker;
	int finished, ok, done_modal;
	wchar_t out_root[MAX_PATH];
	wchar_t err[512];
};

static int AS(const struct aot_dlg *d, int v) { return MulDiv(v, (int)d->dpi, 96); }

static void aot_make_fonts(struct aot_dlg *d, HFONT old[8])
{
	HFONT prev[8];
	memcpy(prev, d->fonts, sizeof prev);
	d->fonts[WF_NONE] = NULL;
	d->fonts[WF_TITLE] = wiz_mkfont(d->dpi, L"Yu Gothic UI", 12, FW_BOLD);
	d->fonts[WF_SEC] = wiz_mkfont(d->dpi, L"Yu Gothic UI", 10, FW_SEMIBOLD);
	d->fonts[WF_BODY] = wiz_mkfont(d->dpi, L"Yu Gothic UI", 9, FW_NORMAL);
	d->fonts[WF_BOLD] = wiz_mkfont(d->dpi, L"Yu Gothic UI", 9, FW_BOLD);
	d->fonts[WF_SMALL] = wiz_mkfont(d->dpi, L"Yu Gothic UI", 8, FW_NORMAL);
	d->fonts[WF_BTNBOLD] = wiz_mkfont(d->dpi, L"Yu Gothic UI", 10, FW_BOLD);
	d->fonts[WF_MONO] = wiz_mkfont(d->dpi, L"Consolas", 8, FW_NORMAL);
	if (old)
		memcpy(old, prev, sizeof prev);
	else
		for (int i = 1; i < 8; i++)
			if (prev[i])
				DeleteObject(prev[i]);
}

static HWND aot_add(struct aot_dlg *d, const wchar_t *cls, const wchar_t *txt, DWORD st, DWORD ex, int x, int y, int w, int h, int id, int fk)
{
	HWND c = CreateWindowExW(ex, cls, txt, WS_CHILD | WS_VISIBLE | st, AS(d, x), AS(d, y), AS(d, w), AS(d, h), d->hwnd, (HMENU)(INT_PTR)id,
				 d->inst, NULL);
	if (c && fk > 0 && d->fonts[fk])
		SendMessageW(c, WM_SETFONT, (WPARAM)d->fonts[fk], FALSE);
	if (c && d->nctls < (int)(sizeof d->ctls / sizeof d->ctls[0]))
		d->ctls[d->nctls++] = (struct wctl){c, x, y, w, h, fk, 0};
	return c;
}

static void aot_cb(const struct ydki_progress *p, void *ctx)
{
	struct aot_dlg *d = ctx;
	if (!d || !IsWindow(d->hwnd))
		return;
	struct ydki_progress *cp = malloc(sizeof *cp);
	if (!cp)
		return;
	*cp = *p;
	if (!PostMessageW(d->hwnd, WM_AOT_PROG, 0, (LPARAM)cp))
		free(cp);
}

static DWORD WINAPI aot_thread(void *arg)
{
	struct aot_dlg *d = arg;
	int r = ydki_build_aot(d->root, d->ipsw_dir, d->version, d->force_rebuild, aot_cb, d, &d->cancel, d->out_root, MAX_PATH, d->err, 512);
	if (IsWindow(d->hwnd))
		PostMessageW(d->hwnd, WM_AOT_DONE, (WPARAM)r, 0);
	return 0;
}

static void aot_relayout(HWND w, struct aot_dlg *d, UINT dpi, const RECT *sug)
{
	d->dpi = dpi >= 96 ? dpi : 96;
	HFONT old[8];
	aot_make_fonts(d, old);
	for (int i = 0; i < d->nctls; i++)
		if (d->ctls[i].fk > 0 && d->fonts[d->ctls[i].fk])
			SendMessageW(d->ctls[i].h, WM_SETFONT, (WPARAM)d->fonts[d->ctls[i].fk], FALSE);
	HDWP dwp = BeginDeferWindowPos(d->nctls);
	for (int i = 0; i < d->nctls; i++) {
		const struct wctl *c = &d->ctls[i];
		if (dwp)
			dwp = DeferWindowPos(dwp, c->h, NULL, AS(d, c->x), AS(d, c->y), AS(d, c->w), AS(d, c->hgt), SWP_NOZORDER | SWP_NOACTIVATE);
		else
			SetWindowPos(c->h, NULL, AS(d, c->x), AS(d, c->y), AS(d, c->w), AS(d, c->hgt), SWP_NOZORDER | SWP_NOACTIVATE);
	}
	if (dwp)
		EndDeferWindowPos(dwp);
	for (int i = 1; i < 8; i++)
		if (old[i])
			DeleteObject(old[i]);
	RECT cr = {0, 0, AS(d, AOT_W), AS(d, AOT_H)};
	wiz_adjust_rect(&cr, (DWORD)GetWindowLongW(w, GWL_STYLE), (DWORD)GetWindowLongW(w, GWL_EXSTYLE), d->dpi);
	int ww = cr.right - cr.left, wh = cr.bottom - cr.top;
	if (sug)
		SetWindowPos(w, NULL, sug->left, sug->top, ww, wh, SWP_NOZORDER | SWP_NOACTIVATE);
	else
		SetWindowPos(w, NULL, 0, 0, ww, wh, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
	RedrawWindow(w, NULL, NULL, RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN | RDW_UPDATENOW);
}

static LRESULT CALLBACK aot_proc(HWND w, UINT m, WPARAM wp, LPARAM lp)
{
	struct aot_dlg *d = (struct aot_dlg *)(LONG_PTR)GetWindowLongPtrW(w, GWLP_USERDATA);
	switch (m) {
	case WM_CREATE: {
		CREATESTRUCTW *cs = (CREATESTRUCTW *)lp;
		d = cs->lpCreateParams;
		SetWindowLongPtrW(w, GWLP_USERDATA, (LONG_PTR)d);
		d->hwnd = w;
		d->dpi = wiz_query_dpi(w);
		d->brBg = CreateSolidBrush(RGB(248, 250, 252));
		d->brWhite = CreateSolidBrush(RGB(255, 255, 255));
		aot_make_fonts(d, NULL);

		int x = 20, cw = AOT_W - 40;
		aot_add(d, L"STATIC", L"高速化キャッシュ (AOT) を準備しています...", SS_LEFTNOWORDWRAP | SS_ENDELLIPSIS, 0, x, AOT_HDR_H + 14, cw, 20,
			AID_HEAD, WF_BOLD);
		aot_add(d, L"STATIC", L"共有キャッシュを事前変換しています（数分かかります）...", SS_LEFTNOWORDWRAP | SS_ENDELLIPSIS, 0, x,
			AOT_HDR_H + 36, cw, 18, AID_DET, WF_SMALL);
		HWND pb = aot_add(d, PROGRESS_CLASSW, L"", PBS_SMOOTH | PBS_MARQUEE, 0, x, AOT_HDR_H + 58, cw, 18, AID_BAR, WF_NONE);
		SendMessageW(pb, PBM_SETRANGE32, 0, 1000);
		SendMessageW(pb, PBM_SETMARQUEE, TRUE, 30);
		HWND lg = aot_add(d, L"EDIT", L"", WS_TABSTOP | ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL | WS_VSCROLL, WS_EX_CLIENTEDGE, x,
				  AOT_HDR_H + 86, cw, 104, AID_LOG, WF_MONO);
		SendMessageW(lg, EM_SETLIMITTEXT, 0, 0);
		aot_add(d, L"BUTTON", L"中止", WS_TABSTOP | BS_PUSHBUTTON, 0, AOT_W - 124, AOT_H - 40, 104, 28, AID_STOP, WF_BODY);

		RECT cr = {0, 0, AS(d, AOT_W), AS(d, AOT_H)};
		wiz_adjust_rect(&cr, (DWORD)GetWindowLongW(w, GWL_STYLE), (DWORD)GetWindowLongW(w, GWL_EXSTYLE), d->dpi);
		int ww = cr.right - cr.left, wh = cr.bottom - cr.top;
		RECT pr;
		GetWindowRect(d->parent, &pr);
		int px = pr.left + ((pr.right - pr.left) - ww) / 2;
		int py = pr.top + ((pr.bottom - pr.top) - wh) / 2;
		SetWindowPos(w, NULL, px, py, ww, wh, SWP_NOZORDER);
		d->worker = CreateThread(NULL, 0, aot_thread, d, 0, NULL);
		return 0;
	}
	case WM_DPICHANGED:
		if (d)
			aot_relayout(w, d, HIWORD(wp), (const RECT *)lp);
		return 0;
	case WM_PAINT: {
		PAINTSTRUCT ps;
		HDC dc = BeginPaint(w, &ps);
		if (d) {
			RECT cr;
			GetClientRect(w, &cr);
			RECT rh = {0, 0, cr.right, AS(d, AOT_HDR_H)};
			RECT rb = {0, AS(d, AOT_HDR_H), cr.right, cr.bottom};
			FillRect(dc, &rh, d->brWhite);
			FillRect(dc, &rb, d->brBg);
			HPEN pl = CreatePen(PS_SOLID, 1, RGB(226, 232, 240));
			HGDIOBJ op = SelectObject(dc, pl);
			MoveToEx(dc, 0, AS(d, AOT_HDR_H) - 1, NULL);
			LineTo(dc, cr.right, AS(d, AOT_HDR_H) - 1);
			SelectObject(dc, op);
			DeleteObject(pl);

			SetBkMode(dc, TRANSPARENT);
			HGDIOBJ of = SelectObject(dc, d->fonts[WF_TITLE]);
			SetTextColor(dc, RGB(15, 23, 42));
			RECT r1 = {AS(d, 20), AS(d, 8), cr.right - AS(d, 20), AS(d, 32)};
			DrawTextW(dc, L"高速化キャッシュ (AOT) の作成", -1, &r1, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
			SelectObject(dc, d->fonts[WF_SMALL]);
			SetTextColor(dc, RGB(100, 116, 139));
			wchar_t sub[MAX_PATH + 160];
			swprintf(sub, sizeof sub / sizeof sub[0], L"%ls  •  %ls", d->label[0] ? d->label : L"macOS", d->ipsw_dir);
			RECT r2 = {AS(d, 20), AS(d, 32), cr.right - AS(d, 20), AS(d, 50)};
			DrawTextW(dc, sub, -1, &r2, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_PATH_ELLIPSIS);
			SelectObject(dc, of);
		}
		EndPaint(w, &ps);
		return 0;
	}
	case WM_CTLCOLORSTATIC:
	case WM_CTLCOLORBTN: {
		HDC dc = (HDC)wp;
		int id = GetDlgCtrlID((HWND)lp);
		SetBkMode(dc, TRANSPARENT);
		SetTextColor(dc, id == AID_DET ? RGB(100, 116, 139) : RGB(15, 23, 42));
		return (LRESULT)(d ? d->brBg : GetStockObject(WHITE_BRUSH));
	}
	case WM_AOT_PROG: {
		struct ydki_progress *p = (struct ydki_progress *)lp;
		if (d && p) {
			if (p->headline[0])
				SetDlgItemTextW(w, AID_HEAD, p->headline);
			if (p->detail[0])
				SetDlgItemTextW(w, AID_DET, p->detail);
			if (p->log_line[0])
				append_wiz_log(GetDlgItem(w, AID_LOG), p->log_line);
		}
		free(p);
		return 0;
	}
	case WM_AOT_DONE: {
		int r = (int)wp;
		if (d) {
			d->finished = 1;
			HWND pb = GetDlgItem(w, AID_BAR);
			SendMessageW(pb, PBM_SETMARQUEE, FALSE, 0);
			SetWindowLongPtrW(pb, GWL_STYLE, GetWindowLongPtrW(pb, GWL_STYLE) & ~PBS_MARQUEE);
			if (r == 0) {
				d->ok = 1;
				SendMessageW(pb, PBM_SETPOS, 1000, 0);
				SetDlgItemTextW(w, AID_HEAD, L"高速化キャッシュ (AOT) の作成が完了しました！");
				SetDlgItemTextW(w, AID_DET, d->out_root[0] ? d->out_root : L"次回起動から自動で有効になります");
				append_wiz_log(GetDlgItem(w, AID_LOG), L"完了しました。次回起動から高速 AOT が有効になります。");
			} else if (r == 1) {
				SetDlgItemTextW(w, AID_HEAD, L"AOT 作成を中止しました");
				SetDlgItemTextW(w, AID_DET, L"いつでも後から再実行できます");
				append_wiz_log(GetDlgItem(w, AID_LOG), L"ユーザーにより中止されました。");
			} else {
				SetDlgItemTextW(w, AID_HEAD, L"AOT 作成でエラーが発生しました");
				SetDlgItemTextW(w, AID_DET, d->err[0] ? d->err : L"詳細はログを確認してください");
				append_wiz_log(GetDlgItem(w, AID_LOG), d->err[0] ? d->err : L"エラーが発生しました。");
			}
			SetDlgItemTextW(w, AID_STOP, L"閉じる");
			EnableWindow(GetDlgItem(w, AID_STOP), TRUE);
		}
		return 0;
	}
	case WM_COMMAND:
		if (d && LOWORD(wp) == AID_STOP) {
			if (d->finished) {
				d->done_modal = 1;
				DestroyWindow(w);
			} else if (MessageBoxW(w, L"AOT キャッシュの作成を中止しますか？", L"中止の確認", MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) == IDYES) {
				InterlockedExchange(&d->cancel, 1);
				EnableWindow(GetDlgItem(w, AID_STOP), FALSE);
				SetDlgItemTextW(w, AID_HEAD, L"中止しています...");
			}
			return 0;
		}
		break;
	case WM_CLOSE:
		if (d && !d->finished) {
			if (MessageBoxW(w, L"AOT キャッシュの作成中です。中止して閉じますか？", L"中止の確認", MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) != IDYES)
				return 0;
			InterlockedExchange(&d->cancel, 1);
			if (d->worker)
				WaitForSingleObject(d->worker, 5000);
		}
		if (d)
			d->done_modal = 1;
		DestroyWindow(w);
		return 0;
	case WM_DESTROY:
		if (d) {
			for (int i = 1; i < 8; i++)
				if (d->fonts[i])
					DeleteObject(d->fonts[i]);
			if (d->brBg)
				DeleteObject(d->brBg);
			if (d->brWhite)
				DeleteObject(d->brWhite);
		}
		return 0;
	}
	return DefWindowProcW(w, m, wp, lp);
}

int ydk_show_aot_dialog(HWND parent, HINSTANCE inst, const wchar_t *root, const wchar_t *ipsw_dir, const wchar_t *version,
			const wchar_t *label, int force_rebuild)
{
	static int reg = 0;
	if (!reg) {
		WNDCLASSEXW wc = {
			.cbSize = sizeof wc,
			.style = CS_HREDRAW | CS_VREDRAW,
			.lpfnWndProc = aot_proc,
			.hInstance = inst,
			.hIcon = LoadIconW(NULL, IDI_APPLICATION),
			.hCursor = LoadCursorW(NULL, IDC_ARROW),
			.lpszClassName = L"YdkMacAotBuildWnd",
		};
		RegisterClassExW(&wc);
		reg = 1;
	}
	struct aot_dlg *d = calloc(1, sizeof *d);
	if (!d)
		return 0;
	d->inst = inst;
	d->parent = parent;
	d->force_rebuild = force_rebuild;
	wcsncpy(d->root, root, MAX_PATH - 1);
	wcsncpy(d->ipsw_dir, ipsw_dir, MAX_PATH - 1);
	if (version)
		wcsncpy(d->version, version, 31);
	if (label)
		wcsncpy(d->label, label, 127);

	DWORD st = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU;
	HWND w = CreateWindowExW(0, L"YdkMacAotBuildWnd", L"高速化キャッシュ (AOT) の作成", st, CW_USEDEFAULT, CW_USEDEFAULT, 540, 300, parent,
				 NULL, inst, d);
	if (!w) {
		free(d);
		return 0;
	}
	EnableWindow(parent, FALSE);
	ShowWindow(w, SW_SHOW);
	UpdateWindow(w);

	MSG msg;
	while (!d->done_modal && GetMessageW(&msg, NULL, 0, 0) > 0) {
		if (!IsWindow(w))
			break;
		if (!IsDialogMessageW(w, &msg)) {
			TranslateMessage(&msg);
			DispatchMessageW(&msg);
		}
	}
	EnableWindow(parent, TRUE);
	SetForegroundWindow(parent);
	if (d->worker) {
		WaitForSingleObject(d->worker, 5000);
		CloseHandle(d->worker);
	}
	int ok = d->ok;
	free(d);
	return ok;
}

/* ============================================================================
 * 初心者向け 初回セットアップガイド (smc-keys / smbios / amfikeys)
 * ============================================================================ */

enum {
	SG_W = 600,
	SG_H = 492,
	SG_HDR_H = 60,
	SGID_IMP_SMC = 4001,
	SGID_IMP_SMBIOS,
	SGID_IMP_AMFI,
	SGID_OPEN_DL,
	SGID_CLOSE,
};

struct sg_dlg {
	HINSTANCE inst;
	HWND parent, hwnd;
	UINT dpi;
	HFONT fonts[8];
	HBRUSH brBg, brWhite;
	struct wctl ctls[10];
	int nctls;
	wchar_t root[MAX_PATH];
	int has_smc, has_smbios, has_amfi;
	int changed, done_modal;
};

static int SGS(const struct sg_dlg *g, int v) { return MulDiv(v, (int)g->dpi, 96); }

static int sg_exists(const wchar_t *p)
{
	DWORD a = GetFileAttributesW(p);
	return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}

static void sg_refresh_status(struct sg_dlg *g)
{
	wchar_t p[MAX_PATH + 64], p2[MAX_PATH + 64];
	swprintf(p, sizeof p / sizeof p[0], L"%ls\\download\\smc-keys.txt", g->root);
	g->has_smc = sg_exists(p);
	swprintf(p, sizeof p / sizeof p[0], L"%ls\\download\\smbios.txt", g->root);
	g->has_smbios = sg_exists(p);
	swprintf(p, sizeof p / sizeof p[0], L"%ls\\download\\amfi-key\\amfikeys.txt", g->root);
	swprintf(p2, sizeof p2 / sizeof p2[0], L"%ls\\download\\amfi-key\\AMFITrustedKeys.xml", g->root);
	g->has_amfi = sg_exists(p) && sg_exists(p2);
	if (g->hwnd)
		InvalidateRect(g->hwnd, NULL, FALSE);
}

static void sg_make_fonts(struct sg_dlg *g, HFONT old[8])
{
	HFONT prev[8];
	memcpy(prev, g->fonts, sizeof prev);
	g->fonts[WF_NONE] = NULL;
	g->fonts[WF_TITLE] = wiz_mkfont(g->dpi, L"Yu Gothic UI", 13, FW_BOLD);
	g->fonts[WF_SEC] = wiz_mkfont(g->dpi, L"Yu Gothic UI", 10, FW_SEMIBOLD);
	g->fonts[WF_BODY] = wiz_mkfont(g->dpi, L"Yu Gothic UI", 9, FW_NORMAL);
	g->fonts[WF_BOLD] = wiz_mkfont(g->dpi, L"Yu Gothic UI", 9, FW_BOLD);
	g->fonts[WF_SMALL] = wiz_mkfont(g->dpi, L"Yu Gothic UI", 8, FW_NORMAL);
	g->fonts[WF_BTNBOLD] = wiz_mkfont(g->dpi, L"Yu Gothic UI", 10, FW_BOLD);
	g->fonts[WF_MONO] = wiz_mkfont(g->dpi, L"Consolas", 8, FW_NORMAL);
	if (old)
		memcpy(old, prev, sizeof prev);
	else
		for (int i = 1; i < 8; i++)
			if (prev[i])
				DeleteObject(prev[i]);
}

static HWND sg_add(struct sg_dlg *g, const wchar_t *cls, const wchar_t *txt, DWORD st, int x, int y, int w, int h, int id, int fk)
{
	HWND c = CreateWindowExW(0, cls, txt, WS_CHILD | WS_VISIBLE | st, SGS(g, x), SGS(g, y), SGS(g, w), SGS(g, h), g->hwnd, (HMENU)(INT_PTR)id,
				 g->inst, NULL);
	if (c && fk > 0 && g->fonts[fk])
		SendMessageW(c, WM_SETFONT, (WPARAM)g->fonts[fk], FALSE);
	if (c && g->nctls < (int)(sizeof g->ctls / sizeof g->ctls[0]))
		g->ctls[g->nctls++] = (struct wctl){c, x, y, w, h, fk, 0};
	return c;
}

static void sg_paint_card(HDC dc, const struct sg_dlg *g, int y_log, int ok, int req, const wchar_t *title, const wchar_t *desc,
			  const wchar_t *how)
{
	RECT c = {SGS(g, 18), SGS(g, y_log), SGS(g, SG_W - 18), SGS(g, y_log + 114)};
	HBRUSH br = CreateSolidBrush(RGB(255, 255, 255));
	HPEN pen = CreatePen(PS_SOLID, 1, ok ? RGB(187, 247, 208) : (req ? RGB(254, 202, 202) : RGB(226, 232, 240)));
	HGDIOBJ ob = SelectObject(dc, br), op = SelectObject(dc, pen);
	RoundRect(dc, c.left, c.top, c.right, c.bottom, SGS(g, 8), SGS(g, 8));
	SelectObject(dc, ob);
	SelectObject(dc, op);
	DeleteObject(br);
	DeleteObject(pen);

	COLORREF pbg = ok ? RGB(220, 252, 231) : (req ? RGB(254, 226, 226) : RGB(254, 243, 199));
	COLORREF pfg = ok ? RGB(21, 128, 61) : (req ? RGB(185, 28, 28) : RGB(180, 83, 9));
	const wchar_t *ptxt = ok ? L"準備OK" : (req ? L"必須・不足" : L"推奨・未配置");
	RECT pill = {c.left + SGS(g, 12), c.top + SGS(g, 11), c.left + SGS(g, 92), c.top + SGS(g, 31)};
	HBRUSH pb = CreateSolidBrush(pbg);
	HPEN pp = CreatePen(PS_SOLID, 1, pbg);
	ob = SelectObject(dc, pb);
	op = SelectObject(dc, pp);
	RoundRect(dc, pill.left, pill.top, pill.right, pill.bottom, SGS(g, 10), SGS(g, 10));
	SelectObject(dc, ob);
	SelectObject(dc, op);
	DeleteObject(pb);
	DeleteObject(pp);

	SetBkMode(dc, TRANSPARENT);
	HGDIOBJ of = SelectObject(dc, g->fonts[WF_SMALL]);
	SetTextColor(dc, pfg);
	DrawTextW(dc, ptxt, -1, &pill, DT_CENTER | DT_VCENTER | DT_SINGLELINE);

	SelectObject(dc, g->fonts[WF_SEC]);
	SetTextColor(dc, RGB(15, 23, 42));
	RECT rt = {pill.right + SGS(g, 10), c.top + SGS(g, 9), c.right - SGS(g, 14), c.top + SGS(g, 33)};
	DrawTextW(dc, title, -1, &rt, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);

	SelectObject(dc, g->fonts[WF_BODY]);
	SetTextColor(dc, RGB(51, 65, 85));
	RECT rd = {c.left + SGS(g, 14), c.top + SGS(g, 38), c.right - SGS(g, 14), c.top + SGS(g, 58)};
	DrawTextW(dc, desc, -1, &rd, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);

	SelectObject(dc, g->fonts[WF_SMALL]);
	SetTextColor(dc, RGB(100, 116, 139));
	RECT rh = {c.left + SGS(g, 14), c.top + SGS(g, 59), c.right - SGS(g, 14), c.top + SGS(g, 77)};
	DrawTextW(dc, how, -1, &rh, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
	SelectObject(dc, of);
}

static void sg_relayout(HWND w, struct sg_dlg *g, UINT dpi, const RECT *sug)
{
	g->dpi = dpi >= 96 ? dpi : 96;
	HFONT old[8];
	sg_make_fonts(g, old);
	for (int i = 0; i < g->nctls; i++)
		if (g->ctls[i].fk > 0 && g->fonts[g->ctls[i].fk])
			SendMessageW(g->ctls[i].h, WM_SETFONT, (WPARAM)g->fonts[g->ctls[i].fk], FALSE);
	HDWP dwp = BeginDeferWindowPos(g->nctls);
	for (int i = 0; i < g->nctls; i++) {
		const struct wctl *c = &g->ctls[i];
		if (dwp)
			dwp = DeferWindowPos(dwp, c->h, NULL, SGS(g, c->x), SGS(g, c->y), SGS(g, c->w), SGS(g, c->hgt), SWP_NOZORDER | SWP_NOACTIVATE);
		else
			SetWindowPos(c->h, NULL, SGS(g, c->x), SGS(g, c->y), SGS(g, c->w), SGS(g, c->hgt), SWP_NOZORDER | SWP_NOACTIVATE);
	}
	if (dwp)
		EndDeferWindowPos(dwp);
	for (int i = 1; i < 8; i++)
		if (old[i])
			DeleteObject(old[i]);
	RECT cr = {0, 0, SGS(g, SG_W), SGS(g, SG_H)};
	wiz_adjust_rect(&cr, (DWORD)GetWindowLongW(w, GWL_STYLE), (DWORD)GetWindowLongW(w, GWL_EXSTYLE), g->dpi);
	int ww = cr.right - cr.left, wh = cr.bottom - cr.top;
	if (sug)
		SetWindowPos(w, NULL, sug->left, sug->top, ww, wh, SWP_NOZORDER | SWP_NOACTIVATE);
	else
		SetWindowPos(w, NULL, 0, 0, ww, wh, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
	RedrawWindow(w, NULL, NULL, RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN | RDW_UPDATENOW);
}

static void sg_pick_and_import(struct sg_dlg *g, int kind)
{
	wchar_t path[MAX_PATH] = L"";
	const wchar_t *title = kind == 0 ? L"実機 Mac の smc-keys.txt を選択"
			     : kind == 1 ? L"実機 Mac の smbios.txt を選択"
					 : L"AMFI 署名鍵 (amfikeys.txt または AMFITrustedKeys.xml) を選択";
	const wchar_t *filter = kind == 2 ? L"AMFI 署名鍵 (*.txt;*.xml)\0*.txt;*.xml\0すべてのファイル (*.*)\0*.*\0"
					  : L"テキストファイル (*.txt)\0*.txt\0すべてのファイル (*.*)\0*.*\0";
	OPENFILENAMEW ofn = {
		.lStructSize = sizeof ofn,
		.hwndOwner = g->hwnd,
		.lpstrFilter = filter,
		.lpstrFile = path,
		.nMaxFile = MAX_PATH,
		.lpstrTitle = title,
		.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR,
	};
	if (!GetOpenFileNameW(&ofn))
		return;
	wchar_t err[320] = L"";
	int r = kind == 0 ? ydkc_import_download(path, L"smc-keys.txt", err, 320)
	      : kind == 1 ? ydkc_import_download(path, L"smbios.txt", err, 320)
			  : ydkc_import_amfikeys(path, err, 320);
	if (r < 0) {
		MessageBoxW(g->hwnd, err, L"導入できませんでした", MB_OK | MB_ICONERROR);
		return;
	}
	g->changed = 1;
	sg_refresh_status(g);
	const wchar_t *ok_msg = kind == 0 ? L"download\\smc-keys.txt に配置しました。"
			      : kind == 1 ? L"download\\smbios.txt に配置しました。"
					  : L"download\\amfi-key\\amfikeys.txt と AMFITrustedKeys.xml を配置しました。";
	MessageBoxW(g->hwnd, ok_msg, L"導入完了", MB_OK | MB_ICONINFORMATION);
}

static LRESULT CALLBACK sg_proc(HWND w, UINT m, WPARAM wp, LPARAM lp)
{
	struct sg_dlg *g = (struct sg_dlg *)(LONG_PTR)GetWindowLongPtrW(w, GWLP_USERDATA);
	switch (m) {
	case WM_CREATE: {
		CREATESTRUCTW *cs = (CREATESTRUCTW *)lp;
		g = cs->lpCreateParams;
		SetWindowLongPtrW(w, GWLP_USERDATA, (LONG_PTR)g);
		g->hwnd = w;
		g->dpi = wiz_query_dpi(w);
		g->brBg = CreateSolidBrush(RGB(248, 250, 252));
		g->brWhite = CreateSolidBrush(RGB(255, 255, 255));
		sg_make_fonts(g, NULL);
		sg_refresh_status(g);

		int bx = 32, bw = 228;
		sg_add(g, L"BUTTON", L"smc-keys.txt を選択して導入...", WS_TABSTOP | BS_PUSHBUTTON, bx, 72 + 80, bw, 26, SGID_IMP_SMC, WF_BODY);
		sg_add(g, L"BUTTON", L"smbios.txt を選択して導入...", WS_TABSTOP | BS_PUSHBUTTON, bx, 198 + 80, bw, 26, SGID_IMP_SMBIOS, WF_BODY);
		sg_add(g, L"BUTTON", L"amfikeys.txt / XML を導入...", WS_TABSTOP | BS_PUSHBUTTON, bx, 324 + 80, bw, 26, SGID_IMP_AMFI, WF_BODY);

		sg_add(g, L"BUTTON", L"download フォルダを開く", WS_TABSTOP | BS_PUSHBUTTON, 18, SG_H - 42, 178, 28, SGID_OPEN_DL, WF_BODY);
		sg_add(g, L"BUTTON", L"閉じる", WS_TABSTOP | BS_DEFPUSHBUTTON, SG_W - 118, SG_H - 42, 100, 28, SGID_CLOSE, WF_BOLD);

		RECT cr = {0, 0, SGS(g, SG_W), SGS(g, SG_H)};
		wiz_adjust_rect(&cr, (DWORD)GetWindowLongW(w, GWL_STYLE), (DWORD)GetWindowLongW(w, GWL_EXSTYLE), g->dpi);
		int ww = cr.right - cr.left, wh = cr.bottom - cr.top;
		RECT pr;
		GetWindowRect(g->parent, &pr);
		SetWindowPos(w, NULL, pr.left + ((pr.right - pr.left) - ww) / 2, pr.top + ((pr.bottom - pr.top) - wh) / 2, ww, wh, SWP_NOZORDER);
		return 0;
	}
	case WM_DPICHANGED:
		if (g)
			sg_relayout(w, g, HIWORD(wp), (const RECT *)lp);
		return 0;
	case WM_PAINT: {
		PAINTSTRUCT ps;
		HDC dc = BeginPaint(w, &ps);
		if (g) {
			RECT cr;
			GetClientRect(w, &cr);
			RECT rh = {0, 0, cr.right, SGS(g, SG_HDR_H)};
			RECT rb = {0, SGS(g, SG_HDR_H), cr.right, cr.bottom};
			FillRect(dc, &rh, g->brWhite);
			FillRect(dc, &rb, g->brBg);
			HPEN pl = CreatePen(PS_SOLID, 1, RGB(226, 232, 240));
			HGDIOBJ op = SelectObject(dc, pl);
			MoveToEx(dc, 0, SGS(g, SG_HDR_H) - 1, NULL);
			LineTo(dc, cr.right, SGS(g, SG_HDR_H) - 1);
			SelectObject(dc, op);
			DeleteObject(pl);

			SetBkMode(dc, TRANSPARENT);
			HGDIOBJ of = SelectObject(dc, g->fonts[WF_TITLE]);
			SetTextColor(dc, RGB(15, 23, 42));
			RECT r1 = {SGS(g, 20), SGS(g, 8), cr.right - SGS(g, 20), SGS(g, 34)};
			DrawTextW(dc, L"初回セットアップ ガイド", -1, &r1, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
			SelectObject(dc, g->fonts[WF_SMALL]);
			SetTextColor(dc, RGB(100, 116, 139));
			RECT r2 = {SGS(g, 20), SGS(g, 35), cr.right - SGS(g, 20), SGS(g, 53)};
			DrawTextW(dc, L"macOS の起動・Apple Account・Metal GPU に使う 3 つの鍵ファイルをここから導入できます", -1, &r2,
				  DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
			SelectObject(dc, of);

			sg_paint_card(dc, g, 72, g->has_smc, 1, L"1. smc-keys.txt（必須 — macOS の起動に必要）",
				      L"実機 Mac の SMC 鍵（OSK0 / OSK1）。無いと起動時に DSMOS で止まります。",
				      L"配置先: download\\smc-keys.txt  （実機 Mac から取得したファイルを指定）");
			sg_paint_card(dc, g, 198, g->has_smbios, 0, L"2. smbios.txt（推奨 — Apple Account / App Store に必要）",
				      L"実機 Mac の機種情報（シリアル・MLB・ROM 等）。起動自体は無くても可能です。",
				      L"配置先: download\\smbios.txt  （実機 Mac から取得したファイルを指定）");
			sg_paint_card(dc, g, 324, g->has_amfi, 0, L"3. amfikeys.txt（推奨 — 正規 AMFI で Metal GPU に必要）",
				      L"GPU バンドルを正規 AMFI + Sandbox に通す鍵。新規作成時に NVRAM へ自動登録されます。",
				      L"配置先: download\\amfi-key\\amfikeys.txt  （生成: bash tools/mkamfikey.sh download/amfi-key）");
		}
		EndPaint(w, &ps);
		return 0;
	}
	case WM_COMMAND:
		if (g) {
			switch (LOWORD(wp)) {
			case SGID_IMP_SMC:
				sg_pick_and_import(g, 0);
				return 0;
			case SGID_IMP_SMBIOS:
				sg_pick_and_import(g, 1);
				return 0;
			case SGID_IMP_AMFI:
				sg_pick_and_import(g, 2);
				return 0;
			case SGID_OPEN_DL: {
				wchar_t dl[MAX_PATH];
				swprintf(dl, MAX_PATH, L"%ls\\download", g->root);
				ydkc_open_dir(dl);
				return 0;
			}
			case SGID_CLOSE:
				g->done_modal = 1;
				DestroyWindow(w);
				return 0;
			}
		}
		break;
	case WM_CLOSE:
		if (g)
			g->done_modal = 1;
		DestroyWindow(w);
		return 0;
	case WM_DESTROY:
		if (g) {
			for (int i = 1; i < 8; i++)
				if (g->fonts[i])
					DeleteObject(g->fonts[i]);
			if (g->brBg)
				DeleteObject(g->brBg);
			if (g->brWhite)
				DeleteObject(g->brWhite);
		}
		return 0;
	}
	return DefWindowProcW(w, m, wp, lp);
}

int ydk_show_setup_guide(HWND parent, HINSTANCE inst, const wchar_t *root)
{
	static int reg = 0;
	if (!reg) {
		WNDCLASSEXW wc = {
			.cbSize = sizeof wc,
			.style = CS_HREDRAW | CS_VREDRAW,
			.lpfnWndProc = sg_proc,
			.hInstance = inst,
			.hIcon = LoadIconW(NULL, IDI_APPLICATION),
			.hCursor = LoadCursorW(NULL, IDC_ARROW),
			.lpszClassName = L"YdkMacSetupGuideWnd",
		};
		RegisterClassExW(&wc);
		reg = 1;
	}
	struct sg_dlg *g = calloc(1, sizeof *g);
	if (!g)
		return 0;
	g->inst = inst;
	g->parent = parent;
	wcsncpy(g->root, root, MAX_PATH - 1);

	DWORD st = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU;
	HWND w = CreateWindowExW(0, L"YdkMacSetupGuideWnd", L"初回セットアップ ガイド", st, CW_USEDEFAULT, CW_USEDEFAULT, SG_W, SG_H, parent, NULL,
				 inst, g);
	if (!w) {
		free(g);
		return 0;
	}
	EnableWindow(parent, FALSE);
	ShowWindow(w, SW_SHOW);
	UpdateWindow(w);

	MSG msg;
	while (!g->done_modal && GetMessageW(&msg, NULL, 0, 0) > 0) {
		if (!IsWindow(w))
			break;
		if (!IsDialogMessageW(w, &msg)) {
			TranslateMessage(&msg);
			DispatchMessageW(&msg);
		}
	}
	EnableWindow(parent, TRUE);
	SetForegroundWindow(parent);
	int ch = g->changed;
	free(g);
	return ch;
}
