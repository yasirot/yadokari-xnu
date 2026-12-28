/* SPDX-License-Identifier: MIT */
/*
 * ydkmac_gui.c: yadokari-xnu 初心者向けネイティブ Win32 GUI ランチャー。
 * UTM / VirtualBuddy / VirtualBox / 86Box Manager / PCSX2 等の定番 UX を反映した
 * Master-Detail 2 ペイン構成 + タブ整理 + 必須ファイル環境チェック + Per-Monitor DPI v2 完全対応。
 * 芯 (設定読み書き・IPSW 27+ 自動判定・起動・終了・ログ・環境検査) は ydkmac.c (-DYDKMAC_CORE) を呼ぶ。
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
#include <shellapi.h>
#include <shlobj.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include "ydkmac_core.h"
#include "ydkmac_wizard.h"

#ifndef WM_DPICHANGED
#define WM_DPICHANGED 0x02E0
#endif

/* 論理サイズ (96 DPI 基準) */
enum {
	WIN_W = 792,
	WIN_H = 544,
	SIDE_W = 240,
	HERO_H = 124,
	STATUS_H = 26,
};

/* フォント種別 (DPI 変更時の再適用用) */
enum { FONT_NONE = 0, FONT_TITLE, FONT_HERO, FONT_SEC, FONT_BODY, FONT_BOLD, FONT_SMALL, FONT_BTNBOLD, FONT_MONO };

/* コントロール ID */
enum {
	/* 左サイドバー */
	ID_LIST = 101,
	ID_NEW_INSTALL,
	ID_ADD_IMG,
	ID_RESCAN,
	/* 右ヒーローバー */
	ID_START = 120,
	ID_SHUTDOWN,
	ID_KILL,
	ID_TAB,
	/* タブ 0: 概要・設定 */
	ID_SUMMARY_CARD = 200,
	ID_T0_PRE_SEC,
	ID_PRE_LIGHT,
	ID_PRE_STD,
	ID_PRE_DEV,
	ID_PRE_INFO,
	ID_T0_BASIC_SEC,
	ID_GPU,
	ID_AUDIO,
	ID_MIC,
	ID_CLIP,
	ID_SEAMLESS,
	ID_SHARE_ON,
	ID_SHARE_LBL,
	ID_SHARE_PATH,
	ID_SHARE_BROWSE,
	ID_BTN_AOT,
	ID_BTN_CLEANUP,
	ID_BTN_OPEN_DIR,
	/* タブ 1: 詳細設定 */
	ID_T1_HW_SEC = 300,
	ID_ADV_CPU_LBL,
	ID_ADV_CPU,
	ID_ADV_MEM_LBL,
	ID_ADV_MEM,
	ID_ADV_FB_LBL,
	ID_ADV_FB,
	ID_ADV_ARM_LBL,
	ID_ADV_ARM,
	ID_ADV_ARM_HINT,
	ID_T1_SH_SEC,
	ID_ADV_SNAME_LBL,
	ID_ADV_SNAME,
	ID_ADV_SWRITE,
	ID_ADV_DRIVES,
	ID_ADV_SNET,
	ID_ADV_NORESTART,
	ID_OPEN_INI_DIR,
	/* タブ 2: 環境チェック */
	ID_T2_SEC = 400,
	ID_SETUP_GUIDE,
	ID_ENV_LIST,
	ID_ENV_GUIDE,
	ID_IMP_SMC,
	ID_IMP_SMBIOS,
	ID_IMP_AMFI,
	ID_OPEN_DL,
	ID_RECHECK,
	/* タブ 3: 起動ログ */
	ID_T3_SEC = 500,
	ID_LOGS,
	ID_ADV_LOG,
	/* 右クリックメニュー */
	IDM_CTX_START = 900,
	IDM_CTX_BUILD_AOT,
	IDM_CTX_CLEANUP,
	IDM_CTX_OPEN_DIR,
	IDM_CTX_OPEN_LOGS,
	IDM_CTX_RESCAN,
};

struct ctl_item {
	HWND hwnd;
	int x, y, w, h;
	int font_kind;
	int tab; /* -1: 常時表示, 0..3: 各タブ内 */
};

static const wchar_t *const kFbChoices[] = {
	L"1280x800", L"1440x900", L"1600x900", L"1920x1080", L"1920x1200", L"2560x1440",
};

static const wchar_t *const kArmChoices[] = {
	L"自動 (IPSW は ARM64e / その他は x86_64)",
	L"x86_64 のみ",
	L"アプリのみ ARM64 (macOS 26)",
	L"フル ARM64 (launchd〜アプリ全体)",
};

/* 状態 */
static HINSTANCE g_inst;
static HWND g_hwnd;
static UINT g_dpi = 96;
static HFONT g_fonts[9];
static HBRUSH g_brSide, g_brBg, g_brWhite, g_brTab;
static struct ctl_item g_ctls[96];
static int g_nctls;
static int g_curTab;
static struct cfg g_cfg;
static struct ydkc_target g_items[MAX_TARGETS + 4];
static int g_nitems;
static struct ydkc_env_item g_env[MAX_ENV_ITEMS];
static int g_nenv;
static int g_missingReq;
static struct ydkc_cleanup_info g_cleanup;
static int g_syncing;
static int g_startHot, g_startDown;
static wchar_t g_statusText[160] = L"停止中";
static COLORREF g_statusColor = RGB(107, 114, 128);
static wchar_t g_barText[256] = L"準備完了";
static int g_barWarn;
static int g_prevOwn;

static int S(int v)
{
	return MulDiv(v, (int)g_dpi, 96);
}

static UINT query_dpi(HWND w)
{
	typedef UINT(WINAPI * fn_t)(HWND);
	HMODULE u = GetModuleHandleW(L"user32.dll");
	fn_t fn = u ? (fn_t)(void *)GetProcAddress(u, "GetDpiForWindow") : NULL;
	if (fn && w) {
		UINT d = fn(w);
		if (d >= 96)
			return d;
	}
	HDC dc = GetDC(NULL);
	UINT d = dc ? (UINT)GetDeviceCaps(dc, LOGPIXELSX) : 96;
	if (dc)
		ReleaseDC(NULL, dc);
	return d >= 96 ? d : 96;
}

static BOOL adjust_rect_for_dpi(RECT *r, DWORD style, DWORD ex, UINT dpi)
{
	typedef BOOL(WINAPI * fn_t)(LPRECT, DWORD, BOOL, DWORD, UINT);
	HMODULE u = GetModuleHandleW(L"user32.dll");
	fn_t fn = u ? (fn_t)(void *)GetProcAddress(u, "AdjustWindowRectExForDpi") : NULL;
	if (fn)
		return fn(r, style, FALSE, ex, dpi);
	return AdjustWindowRectEx(r, style, FALSE, ex);
}

static HFONT make_font(const wchar_t *face, int pt, int weight)
{
	return CreateFontW(-MulDiv(pt, (int)g_dpi, 72), 0, 0, 0, weight, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
			   CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, face);
}

static void destroy_fonts(HFONT old[9])
{
	for (int i = 1; i < 9; i++)
		if (old[i])
			DeleteObject(old[i]);
}

static void create_fonts(HFONT prev_out[9])
{
	HFONT old[9];
	memcpy(old, g_fonts, sizeof old);
	g_fonts[FONT_NONE] = NULL;
	g_fonts[FONT_TITLE] = make_font(L"Yu Gothic UI", 13, FW_BOLD);
	g_fonts[FONT_HERO] = make_font(L"Yu Gothic UI", 14, FW_BOLD);
	g_fonts[FONT_SEC] = make_font(L"Yu Gothic UI", 10, FW_SEMIBOLD);
	g_fonts[FONT_BODY] = make_font(L"Yu Gothic UI", 9, FW_NORMAL);
	g_fonts[FONT_BOLD] = make_font(L"Yu Gothic UI", 9, FW_BOLD);
	g_fonts[FONT_SMALL] = make_font(L"Yu Gothic UI", 8, FW_NORMAL);
	g_fonts[FONT_BTNBOLD] = make_font(L"Yu Gothic UI", 10, FW_BOLD);
	g_fonts[FONT_MONO] = make_font(L"Consolas", 8, FW_NORMAL);
	if (prev_out)
		memcpy(prev_out, old, sizeof old);
	else
		destroy_fonts(old);
}

static HWND add_ctl(const wchar_t *cls, const wchar_t *txt, DWORD style, DWORD ex, int x, int y, int w, int h, int id, int font_kind, int tab)
{
	if (tab < 0 || tab == g_curTab)
		style |= WS_VISIBLE;
	HWND c = CreateWindowExW(ex, cls, txt, WS_CHILD | style, S(x), S(y), S(w), S(h), g_hwnd, (HMENU)(INT_PTR)id, g_inst, NULL);
	if (c && font_kind > 0 && g_fonts[font_kind])
		SendMessageW(c, WM_SETFONT, (WPARAM)g_fonts[font_kind], FALSE);
	if (c && g_nctls < (int)(sizeof g_ctls / sizeof g_ctls[0]))
		g_ctls[g_nctls++] = (struct ctl_item){c, x, y, w, h, font_kind, tab};
	return c;
}

static int find_ctl_tab(HWND h)
{
	for (int i = 0; i < g_nctls; i++)
		if (g_ctls[i].hwnd == h)
			return g_ctls[i].tab;
	return -1;
}

static void fmt_gb(ULONGLONG bytes, wchar_t *out, size_t cap)
{
	double gb = (double)bytes / (1024.0 * 1024.0 * 1024.0);
	if (gb >= 100.0)
		swprintf(out, cap, L"%.0f GB", gb);
	else
		swprintf(out, cap, L"%.1f GB", gb);
}

static void fmt_size_auto(ULONGLONG bytes, wchar_t *out, size_t cap)
{
	if (bytes >= (1ull << 30))
		swprintf(out, cap, L"%.1f GB", (double)bytes / (double)(1ull << 30));
	else if (bytes >= (1ull << 20))
		swprintf(out, cap, L"%.0f MB", (double)bytes / (double)(1ull << 20));
	else if (bytes >= (1ull << 10))
		swprintf(out, cap, L"%.0f KB", (double)bytes / (double)(1ull << 10));
	else
		swprintf(out, cap, L"%llu B", (unsigned long long)bytes);
}

static const struct ydkc_target *selected_target(void)
{
	int idx = (int)SendDlgItemMessageW(g_hwnd, ID_LIST, LB_GETCURSEL, 0, 0);
	if (idx >= 0 && idx < g_nitems)
		return &g_items[idx];
	return NULL;
}

static int current_is_arm(void)
{
	const struct ydkc_target *t = selected_target();
	if (t && t->is_ipsw)
		return 1;
	int ai = (int)SendDlgItemMessageW(g_hwnd, ID_ADV_ARM, CB_GETCURSEL, 0, 0);
	return ai == 2 || ai == 3;
}

static void invalidate_chrome(void)
{
	RECT hr = {S(SIDE_W), 0, S(WIN_W), S(HERO_H)};
	InvalidateRect(g_hwnd, &hr, FALSE);
	RECT sb = {0, S(WIN_H - STATUS_H), S(WIN_W), S(WIN_H)};
	InvalidateRect(g_hwnd, &sb, FALSE);
	HWND card = GetDlgItem(g_hwnd, ID_SUMMARY_CARD);
	if (card && IsWindowVisible(card))
		InvalidateRect(card, NULL, FALSE);
}

static void switch_tab(int idx)
{
	if (idx < 0 || idx > 3)
		return;
	g_curTab = idx;
	TabCtrl_SetCurSel(GetDlgItem(g_hwnd, ID_TAB), idx);
	for (int i = 0; i < g_nctls; i++) {
		if (g_ctls[i].tab >= 0)
			ShowWindow(g_ctls[i].hwnd, g_ctls[i].tab == idx ? SW_SHOW : SW_HIDE);
	}
	InvalidateRect(GetDlgItem(g_hwnd, ID_TAB), NULL, TRUE);
	invalidate_chrome();
}

static void update_env_guide_text(void)
{
	HWND lb = GetDlgItem(g_hwnd, ID_ENV_LIST);
	HWND ed = GetDlgItem(g_hwnd, ID_ENV_GUIDE);
	if (!lb || !ed)
		return;
	int sel = (int)SendMessageW(lb, LB_GETCURSEL, 0, 0);
	if (sel >= 0 && sel < g_nenv) {
		SetWindowTextW(ed, g_env[sel].guide);
	} else {
		SetWindowTextW(ed, L"上の項目をクリックすると、各ファイルの役割と準備方法が表示されます。");
	}
}

static void refresh_env_check(void)
{
	g_nenv = ydkc_check_env(g_env, MAX_ENV_ITEMS, &g_missingReq);
	HWND lb = GetDlgItem(g_hwnd, ID_ENV_LIST);
	if (lb) {
		int prev = (int)SendMessageW(lb, LB_GETCURSEL, 0, 0);
		SendMessageW(lb, LB_RESETCONTENT, 0, 0);
		int first_issue = -1;
		for (int i = 0; i < g_nenv; i++) {
			SendMessageW(lb, LB_ADDSTRING, 0, (LPARAM)g_env[i].name);
			if (first_issue < 0 && g_env[i].status == YDK_ENV_MISSING)
				first_issue = i;
		}
		if (first_issue < 0) {
			for (int i = 0; i < g_nenv; i++)
				if (g_env[i].status == YDK_ENV_OPTIONAL) {
					first_issue = i;
					break;
				}
		}
		SendMessageW(lb, LB_SETITEMHEIGHT, 0, (LPARAM)S(34));
		if (prev >= 0 && prev < g_nenv)
			SendMessageW(lb, LB_SETCURSEL, (WPARAM)prev, 0);
		else if (first_issue >= 0)
			SendMessageW(lb, LB_SETCURSEL, (WPARAM)first_issue, 0);
		else if (g_nenv > 0)
			SendMessageW(lb, LB_SETCURSEL, 0, 0);
	}
	update_env_guide_text();
	/* 環境チェックタブ見出しに不足バッジを表示 */
	HWND tab = GetDlgItem(g_hwnd, ID_TAB);
	if (tab) {
		TCITEMW ti = {.mask = TCIF_TEXT};
		wchar_t txt[48];
		if (g_missingReq > 0)
			swprintf(txt, 48, L"環境チェック (%d 件不足)", g_missingReq);
		else
			wcscpy(txt, L"環境チェック");
		ti.pszText = txt;
		TabCtrl_SetItem(tab, 2, &ti);
	}
	invalidate_chrome();
}

/* 選択中プリセットの数値を詳細設定の CPU/メモリ欄へ反映し、サマリーを更新 */
static void update_preset_summary(int apply_numbers)
{
	int is_arm = current_is_arm();
	int cpus = (int)GetDlgItemInt(g_hwnd, ID_ADV_CPU, NULL, FALSE);
	int mem = (int)GetDlgItemInt(g_hwnd, ID_ADV_MEM, NULL, FALSE);
	if (apply_numbers && g_cfg.preset != YDK_PRESET_CUSTOM) {
		ydkc_preset_spec(g_cfg.preset, is_arm, &cpus, &mem);
		g_syncing = 1;
		SetDlgItemInt(g_hwnd, ID_ADV_CPU, (UINT)cpus, FALSE);
		SetDlgItemInt(g_hwnd, ID_ADV_MEM, (UINT)mem, FALSE);
		g_syncing = 0;
	}
	if (cpus <= 0 || mem <= 0)
		ydkc_preset_spec(YDK_PRESET_STD, is_arm, &cpus, &mem);
	int hc = 0, hgb = 0;
	ydkc_host_info(&hc, &hgb);
	wchar_t fb[32] = L"1280x800";
	GetDlgItemTextW(g_hwnd, ID_ADV_FB, fb, 32);
	if (!fb[0])
		wcscpy(fb, L"1280x800");
	wchar_t line[256];
	const wchar_t *tag = g_cfg.preset == YDK_PRESET_CUSTOM ? L"カスタム割当" : L"自動割当";
	swprintf(line, 256, L"%ls: CPU %d コア / メモリ %.1f GB / 画面 %ls", tag, cpus, (double)mem / 1024.0, fb);
	SetDlgItemTextW(g_hwnd, ID_PRE_INFO, line);
	invalidate_chrome();
}

static void update_maint_buttons(int running)
{
	const struct ydkc_target *t = selected_target();
	HWND bAot = GetDlgItem(g_hwnd, ID_BTN_AOT);
	HWND bCln = GetDlgItem(g_hwnd, ID_BTN_CLEANUP);
	HWND bDir = GetDlgItem(g_hwnd, ID_BTN_OPEN_DIR);
	if (bAot) {
		if (t && t->is_ipsw) {
			SetWindowTextW(bAot, t->has_aot ? L"高速 AOT を再作成..." : L"高速 AOT を作成...");
			EnableWindow(bAot, !running);
		} else {
			SetWindowTextW(bAot, L"高速 AOT (IPSW 用)");
			EnableWindow(bAot, FALSE);
		}
	}
	if (bCln) {
		if (t && t->is_ipsw && g_cleanup.nfiles > 0) {
			wchar_t sz[24], txt[80];
			fmt_size_auto(g_cleanup.total_bytes, sz, 24);
			swprintf(txt, 80, L"不要ファイルを掃除 (%ls)...", sz);
			SetWindowTextW(bCln, txt);
			EnableWindow(bCln, !running && g_cleanup.safe_ok);
		} else if (t && t->is_ipsw) {
			SetWindowTextW(bCln, L"不要ファイルなし");
			EnableWindow(bCln, FALSE);
		} else {
			SetWindowTextW(bCln, L"不要ファイルを掃除");
			EnableWindow(bCln, FALSE);
		}
	}
	if (bDir)
		EnableWindow(bDir, t != NULL && t->image[0] != 0);
}

static void update_target_info(void)
{
	const struct ydkc_target *t = selected_target();
	HWND cbArm = GetDlgItem(g_hwnd, ID_ADV_ARM);
	HWND hint = GetDlgItem(g_hwnd, ID_ADV_ARM_HINT);
	if (t && t->is_ipsw) {
		g_syncing = 1;
		SendMessageW(cbArm, CB_SETCURSEL, 0, 0);
		g_syncing = 0;
		EnableWindow(cbArm, FALSE);
		if (hint)
			SetWindowTextW(hint, L"※ IPSW イメージのためフル ARM64e（高速 AOT）が自動選択されます");
		ydkc_scan_cleanup(t->ipsw_dir, &g_cleanup);
	} else {
		memset(&g_cleanup, 0, sizeof g_cleanup);
		EnableWindow(cbArm, ydkc_arm_ready());
		if (hint)
			SetWindowTextW(hint, ydkc_arm_ready() ? L"※ 通常イメージでは x86_64 / ARM64 を切替できます" :
								L"※ ARM64 実行環境が未構築のため x86_64 固定です");
	}
	struct ydkc_state st;
	ydkc_state(&st);
	update_maint_buttons(st.running);
	update_preset_summary(g_cfg.preset != YDK_PRESET_CUSTOM);
	invalidate_chrome();
}

static void update_enables(void)
{
	int sh = IsDlgButtonChecked(g_hwnd, ID_SHARE_ON) == BST_CHECKED;
	EnableWindow(GetDlgItem(g_hwnd, ID_SHARE_LBL), sh);
	EnableWindow(GetDlgItem(g_hwnd, ID_SHARE_PATH), sh);
	EnableWindow(GetDlgItem(g_hwnd, ID_SHARE_BROWSE), sh);
	EnableWindow(GetDlgItem(g_hwnd, ID_ADV_SNAME_LBL), sh);
	EnableWindow(GetDlgItem(g_hwnd, ID_ADV_SNAME), sh);
	EnableWindow(GetDlgItem(g_hwnd, ID_ADV_SWRITE), sh);
	int dr = IsDlgButtonChecked(g_hwnd, ID_ADV_DRIVES) == BST_CHECKED;
	EnableWindow(GetDlgItem(g_hwnd, ID_ADV_SNET), sh || dr);
	invalidate_chrome();
}

static void populate_targets(const wchar_t *select_image)
{
	g_nitems = 0;
	int nt = ydkc_ntargets();
	for (int i = 0; i < nt && g_nitems < MAX_TARGETS; i++)
		g_items[g_nitems++] = *ydkc_target(i);

	int sel = 0;
	if (select_image && select_image[0]) {
		int found = -1;
		for (int i = 0; i < g_nitems; i++)
			if (!_wcsicmp(g_items[i].image, select_image)) {
				found = i;
				break;
			}
		if (found < 0 && g_nitems < MAX_TARGETS + 4) {
			struct ydkc_target t = {0};
			if (!ydkc_probe_ipsw(select_image, &t)) {
				wcsncpy(t.image, select_image, MAX_PATH - 1);
				const wchar_t *bn = wcsrchr(select_image, L'\\');
				wcsncpy(t.short_name, bn ? bn + 1 : select_image, 95);
				wcscpy(t.badge, L"カスタムイメージ");
				swprintf(t.label, 160, L"%ls  [カスタムイメージ]", t.short_name);
				ydkc_fill_target_stats(&t);
			}
			found = g_nitems;
			g_items[g_nitems++] = t;
		}
		if (found >= 0)
			sel = found;
	}

	HWND lb = GetDlgItem(g_hwnd, ID_LIST);
	SendMessageW(lb, LB_RESETCONTENT, 0, 0);
	for (int i = 0; i < g_nitems; i++)
		SendMessageW(lb, LB_ADDSTRING, 0, (LPARAM)g_items[i].short_name);
	SendMessageW(lb, LB_SETITEMHEIGHT, 0, (LPARAM)S(56));
	if (g_nitems > 0)
		SendMessageW(lb, LB_SETCURSEL, (WPARAM)sel, 0);
}

static void cfg_to_ui(const struct cfg *c)
{
	g_syncing = 1;
	populate_targets(c->image);

	int pr = c->preset;
	CheckDlgButton(g_hwnd, ID_PRE_LIGHT, pr == YDK_PRESET_LIGHT ? BST_CHECKED : BST_UNCHECKED);
	CheckDlgButton(g_hwnd, ID_PRE_STD, pr == YDK_PRESET_STD ? BST_CHECKED : BST_UNCHECKED);
	CheckDlgButton(g_hwnd, ID_PRE_DEV, pr == YDK_PRESET_DEV ? BST_CHECKED : BST_UNCHECKED);

	CheckDlgButton(g_hwnd, ID_GPU, c->gpu ? BST_CHECKED : BST_UNCHECKED);
	CheckDlgButton(g_hwnd, ID_AUDIO, c->audio ? BST_CHECKED : BST_UNCHECKED);
	CheckDlgButton(g_hwnd, ID_MIC, c->mic ? BST_CHECKED : BST_UNCHECKED);
	CheckDlgButton(g_hwnd, ID_CLIP, c->clipboard ? BST_CHECKED : BST_UNCHECKED);
	CheckDlgButton(g_hwnd, ID_SEAMLESS, c->seamless ? BST_CHECKED : BST_UNCHECKED);
	CheckDlgButton(g_hwnd, ID_SHARE_ON, c->share_on ? BST_CHECKED : BST_UNCHECKED);
	SetDlgItemTextW(g_hwnd, ID_SHARE_PATH, c->share);

	if (c->cpus > 0)
		SetDlgItemInt(g_hwnd, ID_ADV_CPU, (UINT)c->cpus, FALSE);
	if (c->mem > 0)
		SetDlgItemInt(g_hwnd, ID_ADV_MEM, (UINT)c->mem, FALSE);
	HWND cbFb = GetDlgItem(g_hwnd, ID_ADV_FB);
	int fbSel = 0;
	for (size_t i = 0; i < sizeof kFbChoices / sizeof kFbChoices[0]; i++)
		if (!_wcsicmp(c->fb, kFbChoices[i]))
			fbSel = (int)i;
	SendMessageW(cbFb, CB_SETCURSEL, (WPARAM)fbSel, 0);

	HWND cbArm = GetDlgItem(g_hwnd, ID_ADV_ARM);
	int armSel = c->ipsw_auto ? 0 : (c->arm == 2 ? 3 : c->arm == 1 ? 2 : 1);
	SendMessageW(cbArm, CB_SETCURSEL, (WPARAM)armSel, 0);

	SetDlgItemTextW(g_hwnd, ID_ADV_SNAME, c->share_name);
	CheckDlgButton(g_hwnd, ID_ADV_SWRITE, c->share_write ? BST_CHECKED : BST_UNCHECKED);
	CheckDlgButton(g_hwnd, ID_ADV_DRIVES, c->drives_on ? BST_CHECKED : BST_UNCHECKED);
	CheckDlgButton(g_hwnd, ID_ADV_SNET, c->share_net ? BST_CHECKED : BST_UNCHECKED);
	CheckDlgButton(g_hwnd, ID_ADV_NORESTART, c->no_restart ? BST_CHECKED : BST_UNCHECKED);

	g_syncing = 0;
	update_target_info();
	update_enables();
}

static void ui_to_cfg(struct cfg *c)
{
	const struct ydkc_target *t = selected_target();
	if (t)
		wcsncpy(c->image, t->image, MAX_PATH - 1);

	if (IsDlgButtonChecked(g_hwnd, ID_PRE_LIGHT) == BST_CHECKED)
		c->preset = YDK_PRESET_LIGHT;
	else if (IsDlgButtonChecked(g_hwnd, ID_PRE_STD) == BST_CHECKED)
		c->preset = YDK_PRESET_STD;
	else if (IsDlgButtonChecked(g_hwnd, ID_PRE_DEV) == BST_CHECKED)
		c->preset = YDK_PRESET_DEV;
	else
		c->preset = YDK_PRESET_CUSTOM;

	c->gpu = IsDlgButtonChecked(g_hwnd, ID_GPU) == BST_CHECKED;
	c->audio = IsDlgButtonChecked(g_hwnd, ID_AUDIO) == BST_CHECKED;
	c->mic = IsDlgButtonChecked(g_hwnd, ID_MIC) == BST_CHECKED;
	c->clipboard = IsDlgButtonChecked(g_hwnd, ID_CLIP) == BST_CHECKED;
	c->seamless = IsDlgButtonChecked(g_hwnd, ID_SEAMLESS) == BST_CHECKED;
	if (c->seamless)
		c->clipboard = 1;
	c->share_on = IsDlgButtonChecked(g_hwnd, ID_SHARE_ON) == BST_CHECKED;
	GetDlgItemTextW(g_hwnd, ID_SHARE_PATH, c->share, MAX_PATH);

	int cpus = (int)GetDlgItemInt(g_hwnd, ID_ADV_CPU, NULL, FALSE);
	int mem = (int)GetDlgItemInt(g_hwnd, ID_ADV_MEM, NULL, FALSE);
	if (cpus >= 1 && cpus <= 64)
		c->cpus = cpus;
	if (mem >= 2048 && mem <= 131072)
		c->mem = mem;
	GetDlgItemTextW(g_hwnd, ID_ADV_FB, c->fb, 32);

	int armSel = (int)SendDlgItemMessageW(g_hwnd, ID_ADV_ARM, CB_GETCURSEL, 0, 0);
	if (t && t->is_ipsw) {
		c->ipsw_auto = 1;
		c->arm = 2;
	} else if (armSel == 0) {
		c->ipsw_auto = 1;
		c->arm = 0;
	} else {
		c->ipsw_auto = 0;
		c->arm = armSel == 3 ? 2 : armSel == 2 ? 1 : 0;
	}

	GetDlgItemTextW(g_hwnd, ID_ADV_SNAME, c->share_name, 64);
	c->share_write = IsDlgButtonChecked(g_hwnd, ID_ADV_SWRITE) == BST_CHECKED;
	c->drives_on = IsDlgButtonChecked(g_hwnd, ID_ADV_DRIVES) == BST_CHECKED;
	c->share_net = IsDlgButtonChecked(g_hwnd, ID_ADV_SNET) == BST_CHECKED;
	c->no_restart = IsDlgButtonChecked(g_hwnd, ID_ADV_NORESTART) == BST_CHECKED;

	/* 初心者向け最速既定値 */
	c->real_amfi = 1;
	c->real_sbx = 1;
	c->perf = 0;
}

static void refresh_log(void)
{
	int dirty = 0;
	const wchar_t *txt = ydkc_log(&dirty);
	if (!dirty)
		return;
	HWND e = GetDlgItem(g_hwnd, ID_ADV_LOG);
	if (!e)
		return;
	SetWindowTextW(e, txt);
	int len = GetWindowTextLengthW(e);
	SendMessageW(e, EM_SETSEL, (WPARAM)len, (LPARAM)len);
	SendMessageW(e, EM_SCROLLCARET, 0, 0);
}

static void update_status(void)
{
	ydkc_poll();
	struct ydkc_state st;
	ydkc_state(&st);

	wchar_t ns[160], nb[256];
	COLORREF nc = RGB(100, 116, 139);
	int warn = 0;
	const struct ydkc_target *t = selected_target();

	if (st.own) {
		DWORD sec = (GetTickCount() - st.t_start) / 1000;
		if (st.shutdown_t0) {
			swprintf(ns, 160, L"終了処理中...");
			swprintf(nb, 256, L"macOS へシステム終了を要求しました...");
			nc = RGB(217, 119, 6);
		} else {
			swprintf(ns, 160, L"起動中 (%lu:%02lu)", (unsigned long)(sec / 60), (unsigned long)(sec % 60));
			swprintf(nb, 256, L"起動中 — %ls%ls", st.real_amfi ? L"正規 AMFI" : L"簡易 AMFI",
				 st.real_sbx ? L" + Sandbox" : L"");
			nc = RGB(22, 163, 74);
		}
	} else if (st.running) {
		wcscpy(ns, L"別のプロセスで起動中");
		wcscpy(nb, L"別の ydkd-xnu プロセスが動作中です");
		nc = RGB(217, 119, 6);
	} else if (st.launched && st.last_exit != 0) {
		swprintf(ns, 160, L"終了 (コード %lld)", st.last_exit);
		swprintf(nb, 256, L"前回の終了コード: %lld（「起動ログ」タブで詳細を確認）", st.last_exit);
		nc = RGB(220, 38, 38);
		warn = 1;
	} else {
		wcscpy(ns, L"停止中");
		if (g_missingReq > 0) {
			swprintf(nb, 256, L"必須ファイルが %d 件不足しています（「環境チェック」タブで確認）", g_missingReq);
			warn = 1;
		} else if (t && t->is_ipsw && t->has_aot) {
			swprintf(nb, 256, L"準備完了 — %ls（高速 AOT キャッシュ有効）", t->short_name);
		} else if (t) {
			swprintf(nb, 256, L"準備完了 — %ls", t->short_name);
		} else {
			wcscpy(nb, L"ディスクイメージを追加してください（「＋ イメージを追加...」）");
			warn = 1;
		}
	}

	int changed = wcscmp(ns, g_statusText) || nc != g_statusColor || wcscmp(nb, g_barText) || warn != g_barWarn;
	if (changed) {
		wcscpy(g_statusText, ns);
		g_statusColor = nc;
		wcscpy(g_barText, nb);
		g_barWarn = warn;
		invalidate_chrome();
		InvalidateRect(GetDlgItem(g_hwnd, ID_LIST), NULL, FALSE);
	}

	int can_start = !st.running && g_nitems > 0;
	EnableWindow(GetDlgItem(g_hwnd, ID_START), can_start);
	EnableWindow(GetDlgItem(g_hwnd, ID_SHUTDOWN), st.own && !st.shutdown_t0);
	EnableWindow(GetDlgItem(g_hwnd, ID_KILL), st.running);
	update_maint_buttons(st.running);

	if (g_prevOwn && !st.own && st.last_exit != 0)
		switch_tab(3);
	g_prevOwn = st.own;
	refresh_log();
}

static void browse_image(void)
{
	wchar_t path[MAX_PATH] = L"";
	const struct ydkc_target *t = selected_target();
	if (t)
		wcsncpy(path, t->image, MAX_PATH - 1);
	OPENFILENAMEW ofn = {
		.lStructSize = sizeof ofn,
		.hwndOwner = g_hwnd,
		.lpstrFilter = L"macOS ディスクイメージ (*.img;*.dmg)\0*.img;*.dmg\0すべてのファイル (*.*)\0*.*\0",
		.lpstrFile = path,
		.nMaxFile = MAX_PATH,
		.lpstrTitle = L"起動する macOS ディスクイメージを追加",
		.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR,
	};
	if (GetOpenFileNameW(&ofn)) {
		populate_targets(path);
		update_target_info();
		update_status();
	}
}

static void browse_share(void)
{
	BROWSEINFOW bi = {
		.hwndOwner = g_hwnd,
		.lpszTitle = L"macOS と共有する Windows フォルダを選択",
		.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE,
	};
	PIDLIST_ABSOLUTE id = SHBrowseForFolderW(&bi);
	if (!id)
		return;
	wchar_t path[MAX_PATH];
	if (SHGetPathFromIDListW(id, path)) {
		SetDlgItemTextW(g_hwnd, ID_SHARE_PATH, path);
		CheckDlgButton(g_hwnd, ID_SHARE_ON, BST_CHECKED);
		update_enables();
	}
	CoTaskMemFree(id);
}

static void import_key_file(const wchar_t *rel_dst, const wchar_t *title, const wchar_t *filter)
{
	wchar_t path[MAX_PATH] = L"";
	OPENFILENAMEW ofn = {
		.lStructSize = sizeof ofn,
		.hwndOwner = g_hwnd,
		.lpstrFilter = filter,
		.lpstrFile = path,
		.nMaxFile = MAX_PATH,
		.lpstrTitle = title,
		.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR,
	};
	if (!GetOpenFileNameW(&ofn))
		return;
	wchar_t err[256];
	if (ydkc_import_download(path, rel_dst, err, 256) < 0) {
		MessageBoxW(g_hwnd, err, L"インポート失敗", MB_OK | MB_ICONERROR);
	} else {
		refresh_env_check();
		update_status();
		wchar_t ok[256];
		swprintf(ok, 256, L"download\\%ls に配置しました。", rel_dst);
		MessageBoxW(g_hwnd, ok, L"インポート完了", MB_OK | MB_ICONINFORMATION);
	}
}

static void import_amfi_file(void)
{
	wchar_t path[MAX_PATH] = L"";
	OPENFILENAMEW ofn = {
		.lStructSize = sizeof ofn,
		.hwndOwner = g_hwnd,
		.lpstrFilter = L"AMFI 署名鍵 (*.txt;*.xml)\0*.txt;*.xml\0すべてのファイル (*.*)\0*.*\0",
		.lpstrFile = path,
		.nMaxFile = MAX_PATH,
		.lpstrTitle = L"AMFI 署名鍵 (amfikeys.txt または AMFITrustedKeys.xml) を選択",
		.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR,
	};
	if (!GetOpenFileNameW(&ofn))
		return;
	wchar_t err[320];
	if (ydkc_import_amfikeys(path, err, 320) < 0) {
		MessageBoxW(g_hwnd, err, L"インポート失敗", MB_OK | MB_ICONERROR);
	} else {
		refresh_env_check();
		update_status();
		MessageBoxW(g_hwnd, L"download\\amfi-key\\amfikeys.txt と AMFITrustedKeys.xml を配置しました。", L"インポート完了",
			    MB_OK | MB_ICONINFORMATION);
	}
}

static void open_setup_guide(void)
{
	if (ydk_show_setup_guide(g_hwnd, g_inst, ydkc_root())) {
		refresh_env_check();
		update_status();
	}
}

static void do_build_aot(void)
{
	struct ydkc_state st;
	ydkc_state(&st);
	if (st.running) {
		MessageBoxW(g_hwnd, L"macOS が起動中です。AOT キャッシュを作成する前にシステム終了してください。", L"高速化キャッシュ (AOT)",
			    MB_OK | MB_ICONWARNING);
		return;
	}
	const struct ydkc_target *t = selected_target();
	if (!t || !t->is_ipsw)
		return;
	int force = 0;
	if (t->has_aot) {
		if (MessageBoxW(g_hwnd,
				L"この macOS には既に有効な高速化キャッシュ (AOT) があります。\n"
				L"最新の変換器に合わせて作り直しますか？（数分かかります）",
				L"AOT キャッシュの再作成", MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2) != IDYES)
			return;
		force = 1;
	}
	wchar_t keep[MAX_PATH];
	wcsncpy(keep, t->image, MAX_PATH - 1);
	keep[MAX_PATH - 1] = 0;
	if (ydk_show_aot_dialog(g_hwnd, g_inst, ydkc_root(), t->ipsw_dir, t->version, t->short_name, force)) {
		ydkc_rescan_targets();
		populate_targets(keep);
		update_target_info();
		update_status();
	}
}

static void do_cleanup_target(void)
{
	struct ydkc_state st;
	ydkc_state(&st);
	if (st.running) {
		MessageBoxW(g_hwnd, L"macOS が起動中です。掃除を行う前にシステム終了してください。", L"不要ファイルの掃除", MB_OK | MB_ICONWARNING);
		return;
	}
	const struct ydkc_target *t = selected_target();
	if (!t || !t->is_ipsw)
		return;
	struct ydkc_cleanup_info ci;
	ydkc_scan_cleanup(t->ipsw_dir, &ci);
	if (ci.nfiles == 0) {
		MessageBoxW(g_hwnd, L"削除できるインストール一時ファイルはありません。", L"不要ファイルの掃除", MB_OK | MB_ICONINFORMATION);
		update_target_info();
		return;
	}
	if (!ci.safe_ok) {
		MessageBoxW(g_hwnd, L"完成済みの target.img を確認できなかったため、安全のため掃除できません。", L"不要ファイルの掃除",
			    MB_OK | MB_ICONWARNING);
		return;
	}
	wchar_t sz[32], msg[1600];
	fmt_size_auto(ci.total_bytes, sz, 32);
	swprintf(msg, sizeof msg / sizeof msg[0],
		 L"以下のインストール専用ファイル（%d 個・合計 %ls）を削除します。\n\n%ls\n"
		 L"起動に必要な target.img / arm64 / aot / meta.json / nvram は一切削除しません。\n"
		 L"（※ 同じバージョンを最初から再インストールし直す時だけ再ダウンロードが必要になります）\n\n"
		 L"削除して空き容量を増やしますか？",
		 ci.nfiles, sz, ci.summary);
	if (MessageBoxW(g_hwnd, msg, L"不要ファイルの掃除の確認", MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2) != IDYES)
		return;
	int ndel = 0;
	ULONGLONG freed = 0;
	wchar_t err[256] = L"";
	if (ydkc_run_cleanup(t->ipsw_dir, &ndel, &freed, err, 256) < 0) {
		MessageBoxW(g_hwnd, err, L"掃除の一部でエラー", MB_OK | MB_ICONWARNING);
	} else {
		fmt_size_auto(freed, sz, 32);
		swprintf(msg, sizeof msg / sizeof msg[0], L"%d 個の不要ファイルを削除し、%ls の空き容量を解放しました。", ndel, sz);
		MessageBoxW(g_hwnd, msg, L"掃除完了", MB_OK | MB_ICONINFORMATION);
	}
	update_target_info();
	update_status();
}

static void do_start(void)
{
	struct ydkc_state st;
	ydkc_state(&st);
	if (st.running || g_nitems == 0)
		return;
	if (g_missingReq > 0) {
		wchar_t q[256];
		swprintf(q, 256,
			 L"起動に必要な必須ファイルが %d 件不足しています（smc-keys.txt など）。\n\n"
			 L"「初回セットアップ ガイド」を開いて今すぐ設定しますか？",
			 g_missingReq);
		if (MessageBoxW(g_hwnd, q, L"初回セットアップが必要です", MB_YESNO | MB_ICONWARNING) == IDYES)
			open_setup_guide();
		else
			switch_tab(2);
		return;
	}
	ui_to_cfg(&g_cfg);
	ydkc_cfg_save(&g_cfg);
	wchar_t err[512];
	if (ydkc_start(&g_cfg, err, 512) < 0) {
		switch_tab(3);
		refresh_log();
		MessageBoxW(g_hwnd, err, L"macOS を起動できませんでした", MB_OK | MB_ICONERROR);
	}
	update_status();
}

static void open_selected_folder(void)
{
	const struct ydkc_target *t = selected_target();
	if (!t || !t->image[0])
		return;
	wchar_t dir[MAX_PATH];
	wcsncpy(dir, t->image, MAX_PATH - 1);
	dir[MAX_PATH - 1] = 0;
	wchar_t *sl = wcsrchr(dir, L'\\');
	if (sl)
		*sl = 0;
	ydkc_open_dir(dir);
}

/* --- カスタム描画 (オーナー描画コントロール & クローム) --- */

static void draw_primary_btn(const DRAWITEMSTRUCT *dis)
{
	HDC dc = dis->hDC;
	RECT r = dis->rcItem;
	int disabled = (dis->itemState & ODS_DISABLED) != 0;
	int pressed = ((dis->itemState & ODS_SELECTED) != 0) || g_startDown;
	int focused = (dis->itemState & ODS_FOCUS) != 0;

	COLORREF fill = disabled ? RGB(203, 213, 225) : pressed ? RGB(0, 82, 155) : g_startHot ? RGB(16, 118, 206) : RGB(0, 103, 192);
	COLORREF border = disabled ? RGB(180, 192, 208) : RGB(0, 90, 170);
	COLORREF fg = disabled ? RGB(100, 116, 139) : RGB(255, 255, 255);

	FillRect(dc, &r, g_brWhite);
	HBRUSH br = CreateSolidBrush(fill);
	HPEN pen = CreatePen(PS_SOLID, 1, border);
	HGDIOBJ ob = SelectObject(dc, br), op = SelectObject(dc, pen);
	RoundRect(dc, r.left, r.top, r.right, r.bottom, S(8), S(8));
	SelectObject(dc, ob);
	SelectObject(dc, op);
	DeleteObject(br);
	DeleteObject(pen);

	if (focused && !disabled) {
		RECT fr = {r.left + S(3), r.top + S(3), r.right - S(3), r.bottom - S(3)};
		DrawFocusRect(dc, &fr);
	}

	wchar_t txt[64];
	GetWindowTextW(dis->hwndItem, txt, 64);
	SetBkMode(dc, TRANSPARENT);
	SetTextColor(dc, fg);
	HGDIOBJ of = SelectObject(dc, g_fonts[FONT_BTNBOLD]);
	DrawTextW(dc, txt, -1, &r, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
	SelectObject(dc, of);
}

static void draw_machine_item(const DRAWITEMSTRUCT *dis)
{
	if (dis->itemID == (UINT)-1 || (int)dis->itemID >= g_nitems)
		return;
	HDC dc = dis->hDC;
	RECT r = dis->rcItem;
	const struct ydkc_target *t = &g_items[dis->itemID];
	int sel = (dis->itemState & ODS_SELECTED) != 0;

	FillRect(dc, &r, g_brSide);
	RECT c = {r.left + S(2), r.top + S(3), r.right - S(2), r.bottom - S(3)};
	COLORREF bg = sel ? RGB(224, 242, 254) : RGB(255, 255, 255);
	COLORREF bd = sel ? RGB(125, 211, 252) : RGB(226, 232, 240);
	HBRUSH br = CreateSolidBrush(bg);
	HPEN pen = CreatePen(PS_SOLID, 1, bd);
	HGDIOBJ ob = SelectObject(dc, br), op = SelectObject(dc, pen);
	RoundRect(dc, c.left, c.top, c.right, c.bottom, S(8), S(8));
	SelectObject(dc, ob);
	SelectObject(dc, op);
	DeleteObject(br);
	DeleteObject(pen);

	if (sel) {
		RECT bar = {c.left + S(1), c.top + S(6), c.left + S(4), c.bottom - S(6)};
		HBRUSH ab = CreateSolidBrush(RGB(0, 103, 192));
		FillRect(dc, &bar, ab);
		DeleteObject(ab);
	}

	/* 状態ドット */
	struct ydkc_state st;
	ydkc_state(&st);
	int active = st.own && !_wcsicmp(g_cfg.image, t->image);
	COLORREF dcCol = active ? RGB(22, 163, 74) : RGB(148, 163, 184);
	int dsz = S(8);
	int dx = c.left + S(12);
	int dy = c.top + S(13);
	HBRUSH db = CreateSolidBrush(dcCol);
	HPEN dp = CreatePen(PS_SOLID, 1, dcCol);
	ob = SelectObject(dc, db);
	op = SelectObject(dc, dp);
	Ellipse(dc, dx, dy, dx + dsz, dy + dsz);
	SelectObject(dc, ob);
	SelectObject(dc, op);
	DeleteObject(db);
	DeleteObject(dp);

	SetBkMode(dc, TRANSPARENT);
	/* 1行目: マシン名 */
	HGDIOBJ of = SelectObject(dc, g_fonts[FONT_BOLD]);
	SetTextColor(dc, RGB(15, 23, 42));
	RECT rt = {dx + dsz + S(7), c.top + S(7), c.right - S(8), c.top + S(26)};
	DrawTextW(dc, t->short_name, -1, &rt, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);

	/* 2行目: バッジ + 実サイズ */
	SelectObject(dc, g_fonts[FONT_SMALL]);
	SetTextColor(dc, sel ? RGB(3, 105, 161) : RGB(100, 116, 139));
	wchar_t sub[128], gba[24];
	if (t->disk_actual > 0) {
		fmt_gb(t->disk_actual, gba, 24);
		swprintf(sub, 128, L"%ls  •  %ls", t->badge, gba);
	} else {
		wcsncpy(sub, t->badge, 127);
		sub[127] = 0;
	}
	RECT rs = {dx + dsz + S(7), c.top + S(27), c.right - S(8), c.bottom - S(6)};
	DrawTextW(dc, sub, -1, &rs, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
	SelectObject(dc, of);
}

static void draw_env_item(const DRAWITEMSTRUCT *dis)
{
	if (dis->itemID == (UINT)-1 || (int)dis->itemID >= g_nenv)
		return;
	HDC dc = dis->hDC;
	RECT r = dis->rcItem;
	const struct ydkc_env_item *it = &g_env[dis->itemID];
	int sel = (dis->itemState & ODS_SELECTED) != 0;

	HBRUSH bgb = sel ? CreateSolidBrush(RGB(239, 246, 255)) : g_brWhite;
	FillRect(dc, &r, bgb);
	if (sel)
		DeleteObject(bgb);
	HPEN sep = CreatePen(PS_SOLID, 1, RGB(241, 245, 249));
	HGDIOBJ op = SelectObject(dc, sep);
	MoveToEx(dc, r.left, r.bottom - 1, NULL);
	LineTo(dc, r.right, r.bottom - 1);
	SelectObject(dc, op);
	DeleteObject(sep);

	/* 状態ピル */
	COLORREF pbg, pfg;
	const wchar_t *ptxt;
	if (it->status == YDK_ENV_OK) {
		pbg = RGB(220, 252, 231);
		pfg = RGB(21, 128, 61);
		ptxt = L"準備OK";
	} else if (it->status == YDK_ENV_OPTIONAL) {
		pbg = RGB(254, 243, 199);
		pfg = RGB(180, 83, 9);
		ptxt = L"任意";
	} else {
		pbg = RGB(254, 226, 226);
		pfg = RGB(185, 28, 28);
		ptxt = L"不足";
	}
	RECT pill = {r.left + S(4), r.top + S(8), r.left + S(58), r.bottom - S(8)};
	HBRUSH pb = CreateSolidBrush(pbg);
	HPEN pp = CreatePen(PS_SOLID, 1, pbg);
	HGDIOBJ ob = SelectObject(dc, pb);
	op = SelectObject(dc, pp);
	RoundRect(dc, pill.left, pill.top, pill.right, pill.bottom, S(10), S(10));
	SelectObject(dc, ob);
	SelectObject(dc, op);
	DeleteObject(pb);
	DeleteObject(pp);

	SetBkMode(dc, TRANSPARENT);
	HGDIOBJ of = SelectObject(dc, g_fonts[FONT_SMALL]);
	SetTextColor(dc, pfg);
	DrawTextW(dc, ptxt, -1, &pill, DT_CENTER | DT_VCENTER | DT_SINGLELINE);

	/* 項目名 */
	SelectObject(dc, g_fonts[FONT_BOLD]);
	SetTextColor(dc, RGB(15, 23, 42));
	RECT rn = {pill.right + S(10), r.top + S(2), r.right - S(6), r.top + S(18)};
	DrawTextW(dc, it->name, -1, &rn, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);

	/* 補足詳細 */
	SelectObject(dc, g_fonts[FONT_SMALL]);
	SetTextColor(dc, RGB(100, 116, 139));
	RECT rd = {pill.right + S(10), r.top + S(18), r.right - S(6), r.bottom - S(2)};
	DrawTextW(dc, it->detail, -1, &rd, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
	SelectObject(dc, of);
}

static void draw_summary_card(const DRAWITEMSTRUCT *dis)
{
	HDC dc = dis->hDC;
	RECT r = dis->rcItem;
	FillRect(dc, &r, g_brTab);

	HBRUSH br = CreateSolidBrush(RGB(255, 255, 255));
	HPEN pen = CreatePen(PS_SOLID, 1, RGB(226, 232, 240));
	HGDIOBJ ob = SelectObject(dc, br), op = SelectObject(dc, pen);
	RoundRect(dc, r.left, r.top, r.right, r.bottom, S(8), S(8));
	SelectObject(dc, ob);
	SelectObject(dc, op);
	DeleteObject(br);
	DeleteObject(pen);

	const struct ydkc_target *t = selected_target();
	int cpus = (int)GetDlgItemInt(g_hwnd, ID_ADV_CPU, NULL, FALSE);
	int mem = (int)GetDlgItemInt(g_hwnd, ID_ADV_MEM, NULL, FALSE);
	if (cpus <= 0 || mem <= 0)
		ydkc_preset_spec(YDK_PRESET_STD, current_is_arm(), &cpus, &mem);
	wchar_t fb[32] = L"1280x800";
	GetDlgItemTextW(g_hwnd, ID_ADV_FB, fb, 32);
	int gpu = IsDlgButtonChecked(g_hwnd, ID_GPU) == BST_CHECKED;
	int audio = IsDlgButtonChecked(g_hwnd, ID_AUDIO) == BST_CHECKED;
	int sh = IsDlgButtonChecked(g_hwnd, ID_SHARE_ON) == BST_CHECKED;

	wchar_t disk[64] = L"未選択";
	if (t && t->disk_logical > 0) {
		wchar_t a[24], l[24];
		fmt_gb(t->disk_actual, a, 24);
		fmt_gb(t->disk_logical, l, 24);
		swprintf(disk, 64, L"実 %ls / 上限 %ls", a, l);
	}
	const wchar_t *arch = (t && t->is_ipsw) ? (t->has_aot ? L"ARM64e (高速 AOT 有効)" : L"ARM64e (自動最適化)") :
						  (current_is_arm() ? L"ARM64 (macOS 26)" : L"x86_64 ネイティブ");
	const wchar_t *sec = (t && t->has_nvram_amfi) ? L"正規 AMFI + Sandbox" : L"自動（NVRAM の設定に従う）";

	const wchar_t *kL[3] = {L"CPU / メモリ", L"アーキテクチャ", L"ディスク容量"};
	wchar_t vL[3][80];
	swprintf(vL[0], 80, L"%d コア  /  %.1f GB", cpus, (double)mem / 1024.0);
	wcsncpy(vL[1], arch, 79);
	vL[1][79] = 0;
	wcsncpy(vL[2], disk, 79);
	vL[2][79] = 0;

	const wchar_t *kR[3] = {L"画面 / GPU", L"音声 / 共有", L"セキュリティ"};
	wchar_t vR[3][80];
	int sml = IsDlgButtonChecked(g_hwnd, ID_SEAMLESS) == BST_CHECKED;
	swprintf(vR[0], 80, L"%ls  /  %ls", sml ? L"シームレス" : (fb[0] ? fb : L"1280x800"), gpu ? L"Metal (Vulkan)" : L"ソフトウェア");
	swprintf(vR[1], 80, L"音声 %ls  /  共有 %ls", audio ? L"オン" : L"オフ", sh ? L"オン" : L"オフ");
	wcsncpy(vR[2], sec, 79);
	vR[2][79] = 0;

	SetBkMode(dc, TRANSPARENT);
	int mid = (r.left + r.right) / 2;
	int rowH = S(26);
	int y0 = r.top + S(7);

	for (int i = 0; i < 3; i++) {
		int y = y0 + i * rowH;
		HGDIOBJ of = SelectObject(dc, g_fonts[FONT_SMALL]);
		SetTextColor(dc, RGB(100, 116, 139));
		RECT kl = {r.left + S(12), y, r.left + S(92), y + rowH};
		DrawTextW(dc, kL[i], -1, &kl, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
		RECT kr = {mid + S(6), y, mid + S(78), y + rowH};
		DrawTextW(dc, kR[i], -1, &kr, DT_LEFT | DT_VCENTER | DT_SINGLELINE);

		SelectObject(dc, g_fonts[FONT_BOLD]);
		SetTextColor(dc, RGB(15, 23, 42));
		RECT vl = {r.left + S(94), y, mid - S(4), y + rowH};
		DrawTextW(dc, vL[i], -1, &vl, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
		RECT vr = {mid + S(80), y, r.right - S(10), y + rowH};
		DrawTextW(dc, vR[i], -1, &vr, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
		SelectObject(dc, of);
	}
}

static LRESULT CALLBACK start_btn_sub(HWND w, UINT m, WPARAM wp, LPARAM lp, UINT_PTR uid, DWORD_PTR ref)
{
	(void)uid;
	(void)ref;
	if (m == WM_MOUSEMOVE) {
		if (!g_startHot) {
			g_startHot = 1;
			TRACKMOUSEEVENT t = {sizeof t, TME_LEAVE, w, 0};
			TrackMouseEvent(&t);
			InvalidateRect(w, NULL, FALSE);
		}
	} else if (m == WM_MOUSELEAVE) {
		g_startHot = 0;
		g_startDown = 0;
		InvalidateRect(w, NULL, FALSE);
	} else if (m == WM_LBUTTONDOWN) {
		g_startDown = 1;
		InvalidateRect(w, NULL, FALSE);
	} else if (m == WM_LBUTTONUP) {
		g_startDown = 0;
		InvalidateRect(w, NULL, FALSE);
	}
	return DefSubclassProc(w, m, wp, lp);
}

static void paint_chrome(HDC dc, const RECT *cr)
{
	int sideW = S(SIDE_W);
	int heroH = S(HERO_H);
	int barY = cr->bottom - S(STATUS_H);

	/* 1. 左サイドバー背景 */
	RECT rs = {0, 0, sideW, barY};
	FillRect(dc, &rs, g_brSide);

	/* 2. 右メインペイン背景 */
	RECT rm = {sideW, heroH, cr->right, barY};
	FillRect(dc, &rm, g_brBg);

	/* 3. 右ヒーローヘッダー背景 */
	RECT rh = {sideW, 0, cr->right, heroH};
	FillRect(dc, &rh, g_brWhite);

	/* 4. ステータスバー背景 */
	RECT rb = {0, barY, cr->right, cr->bottom};
	FillRect(dc, &rb, g_brWhite);

	/* 境界線 */
	HPEN pLine = CreatePen(PS_SOLID, 1, RGB(203, 213, 225));
	HGDIOBJ op = SelectObject(dc, pLine);
	MoveToEx(dc, sideW - 1, 0, NULL);
	LineTo(dc, sideW - 1, barY);
	MoveToEx(dc, sideW, heroH - 1, NULL);
	LineTo(dc, cr->right, heroH - 1);
	MoveToEx(dc, 0, barY, NULL);
	LineTo(dc, cr->right, barY);
	SelectObject(dc, op);
	DeleteObject(pLine);

	SetBkMode(dc, TRANSPARENT);

	/* 左サイドバー見出し */
	HGDIOBJ of = SelectObject(dc, g_fonts[FONT_TITLE]);
	SetTextColor(dc, RGB(15, 23, 42));
	RECT l1 = {S(14), S(12), sideW - S(12), S(36)};
	DrawTextW(dc, L"yadokari-xnu", -1, &l1, DT_LEFT | DT_VCENTER | DT_SINGLELINE);

	SelectObject(dc, g_fonts[FONT_SMALL]);
	SetTextColor(dc, RGB(100, 116, 139));
	RECT l2 = {S(14), S(35), sideW - S(12), S(52)};
	DrawTextW(dc, L"macOS ランチャー (Win32 ネイティブ)", -1, &l2, DT_LEFT | DT_VCENTER | DT_SINGLELINE);

	SelectObject(dc, g_fonts[FONT_BOLD]);
	SetTextColor(dc, RGB(71, 85, 105));
	wchar_t hdrTxt[64];
	swprintf(hdrTxt, 64, L"インストール済み macOS (%d)", g_nitems);
	RECT l3 = {S(14), S(62), sideW - S(12), S(82)};
	DrawTextW(dc, hdrTxt, -1, &l3, DT_LEFT | DT_VCENTER | DT_SINGLELINE);

	/* 右ヒーローヘッダー: 選択中マシン名・パス・状態バッジ */
	const struct ydkc_target *t = selected_target();
	SelectObject(dc, g_fonts[FONT_HERO]);
	SetTextColor(dc, RGB(15, 23, 42));
	RECT ht = {sideW + S(20), S(12), cr->right - S(170), S(40)};
	DrawTextW(dc, t ? t->short_name : L"macOS 未選択", -1, &ht, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);

	SelectObject(dc, g_fonts[FONT_SMALL]);
	SetTextColor(dc, RGB(100, 116, 139));
	wchar_t hsub[MAX_PATH + 96];
	if (t)
		swprintf(hsub, sizeof hsub / sizeof hsub[0], L"%ls   •   %ls", t->badge, t->image);
	else
		wcscpy(hsub, L"左の「＋ イメージを追加...」から macOS ディスクイメージを選択してください");
	RECT hs = {sideW + S(20), S(40), cr->right - S(20), S(58)};
	DrawTextW(dc, hsub, -1, &hs, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_PATH_ELLIPSIS);

	/* 右上の状態バッジ */
	SelectObject(dc, g_fonts[FONT_SEC]);
	SIZE sz = {0};
	GetTextExtentPoint32W(dc, g_statusText, (int)wcslen(g_statusText), &sz);
	int right = cr->right - S(20);
	int dotSz = S(9);
	int dotX = right - sz.cx - S(15);
	int dotY = S(22);
	HBRUSH db = CreateSolidBrush(g_statusColor);
	HPEN dp = CreatePen(PS_SOLID, 1, g_statusColor);
	HGDIOBJ ob = SelectObject(dc, db);
	op = SelectObject(dc, dp);
	Ellipse(dc, dotX, dotY, dotX + dotSz, dotY + dotSz);
	SelectObject(dc, ob);
	SelectObject(dc, op);
	DeleteObject(db);
	DeleteObject(dp);
	SetTextColor(dc, g_statusColor);
	RECT rst = {dotX + dotSz + S(6), S(12), right, S(40)};
	DrawTextW(dc, g_statusText, -1, &rst, DT_RIGHT | DT_VCENTER | DT_SINGLELINE);

	/* 最下部ステータスバー */
	SelectObject(dc, g_fonts[FONT_SMALL]);
	SetTextColor(dc, g_barWarn ? RGB(180, 83, 9) : RGB(71, 85, 105));
	RECT sbl = {S(14), barY + S(1), cr->right - S(210), cr->bottom};
	DrawTextW(dc, g_barText, -1, &sbl, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);

	int hc = 0, hgb = 0;
	ydkc_host_info(&hc, &hgb);
	wchar_t hinfo[96];
	swprintf(hinfo, 96, L"ホスト PC: %d コア / %d GB RAM", hc, hgb);
	SetTextColor(dc, RGB(100, 116, 139));
	RECT sbr = {cr->right - S(204), barY + S(1), cr->right - S(14), cr->bottom};
	DrawTextW(dc, hinfo, -1, &sbr, DT_RIGHT | DT_VCENTER | DT_SINGLELINE);

	SelectObject(dc, of);
}

/* --- コントロール構築 & DPI 再レイアウト --- */

static void build_controls(void)
{
	g_nctls = 0;

	/* 左サイドバー */
	add_ctl(L"LISTBOX", L"", WS_TABSTOP | WS_VSCROLL | LBS_OWNERDRAWFIXED | LBS_NOTIFY | LBS_NOINTEGRALHEIGHT, 0, 10, 86, SIDE_W - 20, 316,
		ID_LIST, FONT_BODY, -1);
	add_ctl(L"BUTTON", L"＋ 新規 macOS をインストール...", WS_TABSTOP | BS_PUSHBUTTON, 0, 12, 412, SIDE_W - 24, 30, ID_NEW_INSTALL, FONT_BOLD, -1);
	add_ctl(L"BUTTON", L"既存イメージを追加...", WS_TABSTOP | BS_PUSHBUTTON, 0, 12, 448, SIDE_W - 24, 26, ID_ADD_IMG, FONT_BODY, -1);
	add_ctl(L"BUTTON", L"↻ 一覧を再スキャン", WS_TABSTOP | BS_PUSHBUTTON, 0, 12, 480, SIDE_W - 24, 26, ID_RESCAN, FONT_BODY, -1);

	/* 右ヒーローバー: アクションボタン (左 260, 幅 512, 右端 772) */
	HWND bStart = add_ctl(L"BUTTON", L"▶  macOS を起動", WS_TABSTOP | BS_OWNERDRAW, 0, SIDE_W + 20, 70, 216, 38, ID_START, FONT_BTNBOLD, -1);
	SetWindowSubclass(bStart, start_btn_sub, 1, 0);
	add_ctl(L"BUTTON", L"システム終了", WS_TABSTOP | BS_PUSHBUTTON, 0, SIDE_W + 248, 70, 136, 38, ID_SHUTDOWN, FONT_BODY, -1);
	add_ctl(L"BUTTON", L"強制終了", WS_TABSTOP | BS_PUSHBUTTON, 0, SIDE_W + 396, 70, 136, 38, ID_KILL, FONT_BODY, -1);

	/* 右ペイン 4 タブ */
	HWND tab = add_ctl(WC_TABCONTROLW, L"", WS_TABSTOP | WS_CLIPSIBLINGS, 0, SIDE_W + 16, HERO_H + 12, WIN_W - SIDE_W - 32,
			   WIN_H - STATUS_H - HERO_H - 22, ID_TAB, FONT_BODY, -1);
	const wchar_t *tNames[4] = {L"概要・設定", L"詳細設定", L"環境チェック", L"起動ログ"};
	for (int i = 0; i < 4; i++) {
		TCITEMW ti = {.mask = TCIF_TEXT, .pszText = (wchar_t *)tNames[i]};
		TabCtrl_InsertItem(tab, i, &ti);
	}

	const int X = SIDE_W + 32;
	const int W = WIN_W - SIDE_W - 64; /* 488 */

	/* --- タブ 0: 概要・設定 --- */
	int y = HERO_H + 46;
	add_ctl(L"STATIC", L"", SS_OWNERDRAW, 0, X, y, W, 92, ID_SUMMARY_CARD, FONT_BODY, 0);

	y += 104;
	add_ctl(L"STATIC", L"パフォーマンス（用途プリセット）", 0, 0, X, y, W, 20, ID_T0_PRE_SEC, FONT_SEC, 0);
	y += 24;
	add_ctl(L"BUTTON", L"軽め (省メモリ)", WS_TABSTOP | WS_GROUP | BS_AUTORADIOBUTTON, 0, X + 4, y, 146, 22, ID_PRE_LIGHT, FONT_BODY, 0);
	add_ctl(L"BUTTON", L"標準 (おすすめ)", WS_TABSTOP | BS_AUTORADIOBUTTON, 0, X + 160, y, 150, 22, ID_PRE_STD, FONT_BODY, 0);
	add_ctl(L"BUTTON", L"開発・Xcode 向け", WS_TABSTOP | BS_AUTORADIOBUTTON, 0, X + 320, y, 164, 22, ID_PRE_DEV, FONT_BODY, 0);
	y += 24;
	add_ctl(L"STATIC", L"", SS_LEFTNOWORDWRAP | SS_ENDELLIPSIS, 0, X + 4, y, W - 4, 18, ID_PRE_INFO, FONT_SMALL, 0);

	y += 28;
	add_ctl(L"STATIC", L"基本スイッチ", 0, 0, X, y, W, 20, ID_T0_BASIC_SEC, FONT_SEC, 0);
	y += 24;
	add_ctl(L"BUTTON", L"GPU (Metal 描画)", WS_TABSTOP | WS_GROUP | BS_AUTOCHECKBOX, 0, X + 4, y, 152, 22, ID_GPU, FONT_BODY, 0);
	add_ctl(L"BUTTON", L"音声出力", WS_TABSTOP | BS_AUTOCHECKBOX, 0, X + 168, y, 110, 22, ID_AUDIO, FONT_BODY, 0);
	add_ctl(L"BUTTON", L"マイク入力", WS_TABSTOP | BS_AUTOCHECKBOX, 0, X + 292, y, 120, 22, ID_MIC, FONT_BODY, 0);
	y += 26;
	add_ctl(L"BUTTON", L"クリップボード共有", WS_TABSTOP | BS_AUTOCHECKBOX, 0, X + 4, y, 150, 22, ID_CLIP, FONT_BODY, 0);
	add_ctl(L"BUTTON", L"共有フォルダを使う", WS_TABSTOP | BS_AUTOCHECKBOX, 0, X + 160, y, 152, 22, ID_SHARE_ON, FONT_BODY, 0);
	add_ctl(L"BUTTON", L"シームレス (アプリのみ)", WS_TABSTOP | BS_AUTOCHECKBOX, 0, X + 318, y, 170, 22, ID_SEAMLESS, FONT_BODY, 0);
	y += 28;
	add_ctl(L"STATIC", L"フォルダ:", 0, 0, X + 4, y + 4, 54, 18, ID_SHARE_LBL, FONT_BODY, 0);
	add_ctl(L"EDIT", L"", WS_TABSTOP | ES_AUTOHSCROLL, WS_EX_CLIENTEDGE, X + 60, y, W - 140, 24, ID_SHARE_PATH, FONT_BODY, 0);
	add_ctl(L"BUTTON", L"参照...", WS_TABSTOP | BS_PUSHBUTTON, 0, X + W - 72, y - 1, 72, 26, ID_SHARE_BROWSE, FONT_BODY, 0);
	y += 32;
	add_ctl(L"BUTTON", L"高速 AOT を作成...", WS_TABSTOP | BS_PUSHBUTTON, 0, X, y, 152, 26, ID_BTN_AOT, FONT_BODY, 0);
	add_ctl(L"BUTTON", L"不要ファイルを掃除...", WS_TABSTOP | BS_PUSHBUTTON, 0, X + 160, y, 188, 26, ID_BTN_CLEANUP, FONT_BODY, 0);
	add_ctl(L"BUTTON", L"ディスクフォルダを開く", WS_TABSTOP | BS_PUSHBUTTON, 0, X + 356, y, 132, 26, ID_BTN_OPEN_DIR, FONT_BODY, 0);

	/* --- タブ 1: 詳細設定 --- */
	y = HERO_H + 50;
	add_ctl(L"STATIC", L"ハードウェア・動作の詳細（変更するとプリセットはカスタムになります）", 0, 0, X, y, W, 20, ID_T1_HW_SEC, FONT_SEC, 1);
	y += 30;
	add_ctl(L"STATIC", L"CPU コア数:", 0, 0, X + 4, y + 3, 72, 18, ID_ADV_CPU_LBL, FONT_BODY, 1);
	add_ctl(L"EDIT", L"8", WS_TABSTOP | ES_NUMBER, WS_EX_CLIENTEDGE, X + 78, y, 48, 22, ID_ADV_CPU, FONT_BODY, 1);
	add_ctl(L"STATIC", L"メモリ (MB):", 0, 0, X + 140, y + 3, 72, 18, ID_ADV_MEM_LBL, FONT_BODY, 1);
	add_ctl(L"EDIT", L"16384", WS_TABSTOP | ES_NUMBER, WS_EX_CLIENTEDGE, X + 214, y, 70, 22, ID_ADV_MEM, FONT_BODY, 1);
	add_ctl(L"STATIC", L"画面:", 0, 0, X + 298, y + 3, 38, 18, ID_ADV_FB_LBL, FONT_BODY, 1);
	HWND cbFb = add_ctl(L"COMBOBOX", L"", WS_TABSTOP | CBS_DROPDOWNLIST | WS_VSCROLL, 0, X + 338, y - 1, W - 338, 180, ID_ADV_FB, FONT_BODY, 1);
	for (size_t i = 0; i < sizeof kFbChoices / sizeof kFbChoices[0]; i++)
		SendMessageW(cbFb, CB_ADDSTRING, 0, (LPARAM)kFbChoices[i]);

	y += 36;
	add_ctl(L"STATIC", L"ARM64 動作:", 0, 0, X + 4, y + 3, 74, 18, ID_ADV_ARM_LBL, FONT_BODY, 1);
	HWND cbArm = add_ctl(L"COMBOBOX", L"", WS_TABSTOP | CBS_DROPDOWNLIST, 0, X + 80, y - 1, W - 80, 140, ID_ADV_ARM, FONT_BODY, 1);
	for (size_t i = 0; i < sizeof kArmChoices / sizeof kArmChoices[0]; i++)
		SendMessageW(cbArm, CB_ADDSTRING, 0, (LPARAM)kArmChoices[i]);
	y += 28;
	add_ctl(L"STATIC", L"", 0, 0, X + 80, y, W - 80, 18, ID_ADV_ARM_HINT, FONT_SMALL, 1);

	y += 34;
	add_ctl(L"STATIC", L"共有・ドライブ・再起動の挙動", 0, 0, X, y, W, 20, ID_T1_SH_SEC, FONT_SEC, 1);
	y += 28;
	add_ctl(L"STATIC", L"共有名:", 0, 0, X + 4, y + 3, 48, 18, ID_ADV_SNAME_LBL, FONT_BODY, 1);
	add_ctl(L"EDIT", L"", WS_TABSTOP | ES_AUTOHSCROLL, WS_EX_CLIENTEDGE, X + 54, y, 106, 22, ID_ADV_SNAME, FONT_BODY, 1);
	add_ctl(L"BUTTON", L"書き込み許可", WS_TABSTOP | BS_AUTOCHECKBOX, 0, X + 174, y + 1, 114, 20, ID_ADV_SWRITE, FONT_BODY, 1);
	add_ctl(L"BUTTON", L"Windows ドライブを公開", WS_TABSTOP | BS_AUTOCHECKBOX, 0, X + 298, y + 1, 186, 20, ID_ADV_DRIVES, FONT_BODY, 1);

	y += 32;
	add_ctl(L"BUTTON", L"ネットワークドライブ扱い", WS_TABSTOP | BS_AUTOCHECKBOX, 0, X + 4, y, 180, 20, ID_ADV_SNET, FONT_BODY, 1);
	add_ctl(L"BUTTON", L"ゲスト再起動時に自動で起動し直さない", WS_TABSTOP | BS_AUTOCHECKBOX, 0, X + 196, y, 250, 20, ID_ADV_NORESTART, FONT_BODY, 1);

	y += 42;
	add_ctl(L"BUTTON", L"設定フォルダ (download) を開く", WS_TABSTOP | BS_PUSHBUTTON, 0, X, y, 210, 28, ID_OPEN_INI_DIR, FONT_BODY, 1);

	/* --- タブ 2: 環境チェック (PCSX2 / RPCS3 流の必須ファイル診断 + 初回セットアップ案内) --- */
	y = HERO_H + 46;
	add_ctl(L"STATIC", L"起動・新規インストールに必要なファイルの状態", 0, 0, X, y + 3, 336, 20, ID_T2_SEC, FONT_SEC, 2);
	add_ctl(L"BUTTON", L"セットアップガイド...", WS_TABSTOP | BS_PUSHBUTTON, 0, X + W - 142, y, 142, 24, ID_SETUP_GUIDE, FONT_BOLD, 2);
	y += 28;
	add_ctl(L"LISTBOX", L"", WS_TABSTOP | WS_VSCROLL | WS_BORDER | LBS_OWNERDRAWFIXED | LBS_NOTIFY | LBS_NOINTEGRALHEIGHT, 0, X, y, W, 204,
		ID_ENV_LIST, FONT_BODY, 2);
	y += 210;
	add_ctl(L"EDIT", L"", ES_MULTILINE | ES_READONLY | WS_VSCROLL, WS_EX_CLIENTEDGE, X, y, W, 50, ID_ENV_GUIDE, FONT_SMALL, 2);
	y += 58;
	add_ctl(L"BUTTON", L"smc-keys 導入...", WS_TABSTOP | BS_PUSHBUTTON, 0, X, y, 114, 28, ID_IMP_SMC, FONT_BODY, 2);
	add_ctl(L"BUTTON", L"smbios 導入...", WS_TABSTOP | BS_PUSHBUTTON, 0, X + 118, y, 108, 28, ID_IMP_SMBIOS, FONT_BODY, 2);
	add_ctl(L"BUTTON", L"amfikeys 導入...", WS_TABSTOP | BS_PUSHBUTTON, 0, X + 230, y, 114, 28, ID_IMP_AMFI, FONT_BODY, 2);
	add_ctl(L"BUTTON", L"download", WS_TABSTOP | BS_PUSHBUTTON, 0, X + 348, y, 72, 28, ID_OPEN_DL, FONT_BODY, 2);
	add_ctl(L"BUTTON", L"再チェック", WS_TABSTOP | BS_PUSHBUTTON, 0, X + 424, y, 64, 28, ID_RECHECK, FONT_BODY, 2);

	/* --- タブ 3: 起動ログ --- */
	y = HERO_H + 48;
	add_ctl(L"STATIC", L"最新の起動ログ（リアルタイム更新）", 0, 0, X, y + 4, 300, 20, ID_T3_SEC, FONT_SEC, 3);
	add_ctl(L"BUTTON", L"ログフォルダを開く", WS_TABSTOP | BS_PUSHBUTTON, 0, X + W - 140, y, 140, 26, ID_LOGS, FONT_BODY, 3);
	y += 32;
	HWND eLog = add_ctl(L"EDIT", L"", WS_TABSTOP | ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL | WS_VSCROLL | WS_HSCROLL, WS_EX_CLIENTEDGE, X, y,
			    W, 282, ID_ADV_LOG, FONT_MONO, 3);
	SendMessageW(eLog, EM_SETLIMITTEXT, 0, 0);

	/*
	 * タブを中の部品より後ろに置く。先に作った方が Z オーダーで上になるので、そのままだとタブの描き直し (見出しの TabCtrl_SetItem など) が
	 * 中のボタンを塗りつぶす。後ろなら WS_CLIPSIBLINGS が部品の所を避ける
	 */
	SetWindowPos(tab, HWND_BOTTOM, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
}

static void relayout_for_dpi(HWND w, UINT new_dpi, const RECT *suggested)
{
	if (new_dpi < 96)
		new_dpi = 96;
	g_dpi = new_dpi;

	HFONT old_fonts[9];
	create_fonts(old_fonts);

	for (int i = 0; i < g_nctls; i++) {
		int fk = g_ctls[i].font_kind;
		if (fk > 0 && g_fonts[fk])
			SendMessageW(g_ctls[i].hwnd, WM_SETFONT, (WPARAM)g_fonts[fk], FALSE);
	}
	HDWP dwp = BeginDeferWindowPos(g_nctls);
	for (int i = 0; i < g_nctls; i++) {
		const struct ctl_item *it = &g_ctls[i];
		if (dwp)
			dwp = DeferWindowPos(dwp, it->hwnd, NULL, S(it->x), S(it->y), S(it->w), S(it->h), SWP_NOZORDER | SWP_NOACTIVATE);
		else
			SetWindowPos(it->hwnd, NULL, S(it->x), S(it->y), S(it->w), S(it->h), SWP_NOZORDER | SWP_NOACTIVATE);
	}
	if (dwp)
		EndDeferWindowPos(dwp);
	destroy_fonts(old_fonts);

	SendDlgItemMessageW(w, ID_LIST, LB_SETITEMHEIGHT, 0, (LPARAM)S(56));
	SendDlgItemMessageW(w, ID_ENV_LIST, LB_SETITEMHEIGHT, 0, (LPARAM)S(34));

	RECT cr = {0, 0, S(WIN_W), S(WIN_H)};
	DWORD st = (DWORD)GetWindowLongW(w, GWL_STYLE);
	DWORD ex = (DWORD)GetWindowLongW(w, GWL_EXSTYLE);
	adjust_rect_for_dpi(&cr, st, ex, g_dpi);
	int ww = cr.right - cr.left, wh = cr.bottom - cr.top;
	if (suggested)
		SetWindowPos(w, NULL, suggested->left, suggested->top, ww, wh, SWP_NOZORDER | SWP_NOACTIVATE);
	else
		SetWindowPos(w, NULL, 0, 0, ww, wh, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
	RedrawWindow(w, NULL, NULL, RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN | RDW_UPDATENOW);
}

static LRESULT CALLBACK wnd_proc(HWND w, UINT m, WPARAM wp, LPARAM lp)
{
	switch (m) {
	case WM_CREATE: {
		g_hwnd = w;
		g_dpi = query_dpi(w);
		g_brSide = CreateSolidBrush(RGB(241, 245, 249));
		g_brBg = CreateSolidBrush(RGB(248, 250, 252));
		g_brWhite = CreateSolidBrush(RGB(255, 255, 255));
		g_brTab = CreateSolidBrush(RGB(249, 249, 249));
		create_fonts(NULL);
		g_syncing = 1;
		build_controls();
		g_syncing = 0;
		cfg_to_ui(&g_cfg);
		refresh_env_check();
		switch_tab(g_missingReq > 0 ? 2 : 0);
		/* 起動モニタの正確な DPI でウィンドウ外寸を合わせる */
		RECT cr = {0, 0, S(WIN_W), S(WIN_H)};
		adjust_rect_for_dpi(&cr, (DWORD)GetWindowLongW(w, GWL_STYLE), (DWORD)GetWindowLongW(w, GWL_EXSTYLE), g_dpi);
		SetWindowPos(w, NULL, 0, 0, cr.right - cr.left, cr.bottom - cr.top, SWP_NOMOVE | SWP_NOZORDER);
		SetTimer(w, 1, 500, NULL);
		update_status();
		return 0;
	}
	case WM_DPICHANGED:
		relayout_for_dpi(w, HIWORD(wp), (const RECT *)lp);
		return 0;
	case WM_PAINT: {
		PAINTSTRUCT ps;
		HDC dc = BeginPaint(w, &ps);
		RECT cr;
		GetClientRect(w, &cr);
		paint_chrome(dc, &cr);
		EndPaint(w, &ps);
		return 0;
	}
	case WM_CTLCOLORLISTBOX: {
		HWND ch = (HWND)lp;
		int id = GetDlgCtrlID(ch);
		if (id == ID_LIST)
			return (LRESULT)g_brSide;
		return (LRESULT)g_brWhite;
	}
	case WM_CTLCOLORSTATIC:
	case WM_CTLCOLORBTN: {
		HDC dc = (HDC)wp;
		HWND ch = (HWND)lp;
		int id = GetDlgCtrlID(ch);
		if (id == ID_ENV_GUIDE) {
			SetBkColor(dc, RGB(255, 255, 255));
			SetTextColor(dc, RGB(51, 65, 85));
			return (LRESULT)g_brWhite;
		}
		SetBkMode(dc, TRANSPARENT);
		if (id == ID_PRE_INFO || id == ID_ADV_ARM_HINT)
			SetTextColor(dc, RGB(100, 116, 139));
		else
			SetTextColor(dc, RGB(15, 23, 42));
		return (LRESULT)(find_ctl_tab(ch) >= 0 ? g_brTab : g_brBg);
	}
	case WM_MEASUREITEM: {
		MEASUREITEMSTRUCT *mis = (MEASUREITEMSTRUCT *)lp;
		if (mis->CtlID == ID_LIST)
			mis->itemHeight = (UINT)S(56);
		else if (mis->CtlID == ID_ENV_LIST)
			mis->itemHeight = (UINT)S(34);
		return TRUE;
	}
	case WM_DRAWITEM: {
		const DRAWITEMSTRUCT *dis = (const DRAWITEMSTRUCT *)lp;
		if (dis->CtlID == ID_START) {
			draw_primary_btn(dis);
			return TRUE;
		}
		if (dis->CtlID == ID_LIST) {
			draw_machine_item(dis);
			return TRUE;
		}
		if (dis->CtlID == ID_ENV_LIST) {
			draw_env_item(dis);
			return TRUE;
		}
		if (dis->CtlID == ID_SUMMARY_CARD) {
			draw_summary_card(dis);
			return TRUE;
		}
		break;
	}
	case WM_NOTIFY: {
		const NMHDR *nh = (const NMHDR *)lp;
		if (nh->idFrom == ID_TAB && nh->code == TCN_SELCHANGE) {
			switch_tab(TabCtrl_GetCurSel(nh->hwndFrom));
			return 0;
		}
		break;
	}
	case WM_CONTEXTMENU: {
		HWND src = (HWND)wp;
		if (src == GetDlgItem(w, ID_LIST) && g_nitems > 0) {
			POINT pt = {(short)LOWORD(lp), (short)HIWORD(lp)};
			if (pt.x == -1 && pt.y == -1) {
				RECT rc;
				GetWindowRect(src, &rc);
				pt.x = rc.left + S(24);
				pt.y = rc.top + S(24);
			} else {
				POINT cl = pt;
				ScreenToClient(src, &cl);
				DWORD res = (DWORD)SendMessageW(src, LB_ITEMFROMPOINT, 0, MAKELPARAM(cl.x, cl.y));
				if (HIWORD(res) == 0 && (int)LOWORD(res) < g_nitems) {
					SendMessageW(src, LB_SETCURSEL, LOWORD(res), 0);
					update_target_info();
					update_status();
				}
			}
			HMENU hm = CreatePopupMenu();
			struct ydkc_state st;
			ydkc_state(&st);
			const struct ydkc_target *ct = selected_target();
			AppendMenuW(hm, MF_STRING | (st.running ? MF_GRAYED : 0), IDM_CTX_START, L"▶  この macOS を起動");
			AppendMenuW(hm, MF_SEPARATOR, 0, NULL);
			AppendMenuW(hm, MF_STRING | ((!ct || !ct->is_ipsw || st.running) ? MF_GRAYED : 0), IDM_CTX_BUILD_AOT,
				    (ct && ct->has_aot) ? L"高速化キャッシュ (AOT) を再作成..." : L"高速化キャッシュ (AOT) を作成...");
			AppendMenuW(hm, MF_STRING | ((!ct || !ct->is_ipsw || st.running || g_cleanup.nfiles == 0 || !g_cleanup.safe_ok) ? MF_GRAYED : 0),
				    IDM_CTX_CLEANUP, L"不要ファイルを掃除...");
			AppendMenuW(hm, MF_SEPARATOR, 0, NULL);
			AppendMenuW(hm, MF_STRING, IDM_CTX_OPEN_DIR, L"ディスクのフォルダを開く");
			AppendMenuW(hm, MF_STRING, IDM_CTX_OPEN_LOGS, L"ログフォルダを開く");
			AppendMenuW(hm, MF_SEPARATOR, 0, NULL);
			AppendMenuW(hm, MF_STRING, IDM_CTX_RESCAN, L"一覧を再スキャン");
			TrackPopupMenu(hm, TPM_RIGHTBUTTON, pt.x, pt.y, 0, w, NULL);
			DestroyMenu(hm);
			return 0;
		}
		break;
	}
	case WM_TIMER:
		update_status();
		return 0;
	case WM_COMMAND: {
		int id = LOWORD(wp), code = HIWORD(wp);
		if (g_syncing)
			return 0;
		switch (id) {
		case ID_LIST:
			if (code == LBN_SELCHANGE) {
				update_target_info();
				update_status();
			} else if (code == LBN_DBLCLK) {
				do_start();
			}
			return 0;
		case ID_NEW_INSTALL: {
			struct ydkc_state st;
			ydkc_state(&st);
			if (st.running) {
				MessageBoxW(w, L"macOS が起動中です。新規インストールを行う前にシステム終了してください。", L"新規インストール",
					    MB_OK | MB_ICONWARNING);
				return 0;
			}
			wchar_t base_dir[MAX_PATH] = L"";
			const struct ydkc_target *t = selected_target();
			if (t && t->image[0]) {
				wcsncpy(base_dir, t->image, MAX_PATH - 1);
				wchar_t *sl = wcsrchr(base_dir, L'\\');
				if (sl) {
					*sl = 0;
					if (t->is_ipsw) {
						sl = wcsrchr(base_dir, L'\\');
						if (sl)
							*sl = 0;
					}
				}
			}
			wchar_t new_img[MAX_PATH] = L"";
			if (ydk_show_install_wizard(w, g_inst, ydkc_root(), base_dir, new_img, MAX_PATH)) {
				ydkc_rescan_targets();
				populate_targets(new_img);
				update_target_info();
				refresh_env_check();
				update_status();
			}
			return 0;
		}
		case ID_ADD_IMG:
			browse_image();
			return 0;
		case ID_RESCAN:
		case IDM_CTX_RESCAN: {
			wchar_t keep[MAX_PATH] = L"";
			const struct ydkc_target *t = selected_target();
			if (t)
				wcsncpy(keep, t->image, MAX_PATH - 1);
			ydkc_rescan_targets();
			populate_targets(keep);
			update_target_info();
			refresh_env_check();
			update_status();
			return 0;
		}
		case IDM_CTX_OPEN_DIR:
		case ID_BTN_OPEN_DIR:
			open_selected_folder();
			return 0;
		case IDM_CTX_BUILD_AOT:
		case ID_BTN_AOT:
			do_build_aot();
			return 0;
		case IDM_CTX_CLEANUP:
		case ID_BTN_CLEANUP:
			do_cleanup_target();
			return 0;
		case ID_ENV_LIST:
			if (code == LBN_SELCHANGE)
				update_env_guide_text();
			return 0;
		case ID_SETUP_GUIDE:
			open_setup_guide();
			return 0;
		case IDM_CTX_OPEN_LOGS:
		case ID_LOGS:
			ydkc_open_logs();
			return 0;
		case IDM_CTX_START:
		case ID_START:
			do_start();
			return 0;
		case ID_PRE_LIGHT:
			g_cfg.preset = YDK_PRESET_LIGHT;
			update_preset_summary(1);
			return 0;
		case ID_PRE_STD:
			g_cfg.preset = YDK_PRESET_STD;
			update_preset_summary(1);
			return 0;
		case ID_PRE_DEV:
			g_cfg.preset = YDK_PRESET_DEV;
			update_preset_summary(1);
			return 0;
		case ID_ADV_CPU:
		case ID_ADV_MEM:
			if (code == EN_CHANGE) {
				g_cfg.preset = YDK_PRESET_CUSTOM;
				CheckDlgButton(w, ID_PRE_LIGHT, BST_UNCHECKED);
				CheckDlgButton(w, ID_PRE_STD, BST_UNCHECKED);
				CheckDlgButton(w, ID_PRE_DEV, BST_UNCHECKED);
				update_preset_summary(0);
			}
			return 0;
		case ID_ADV_FB:
		case ID_ADV_ARM:
			if (code == CBN_SELCHANGE)
				update_preset_summary(g_cfg.preset != YDK_PRESET_CUSTOM);
			return 0;
		case ID_SEAMLESS:
			if (IsDlgButtonChecked(w, ID_SEAMLESS) == BST_CHECKED) {
				CheckDlgButton(w, ID_CLIP, BST_CHECKED);
				CheckDlgButton(w, ID_GPU, BST_CHECKED);
			}
			invalidate_chrome();
			return 0;
		case ID_GPU:
		case ID_AUDIO:
		case ID_MIC:
		case ID_CLIP:
			invalidate_chrome();
			return 0;
		case ID_SHARE_ON:
		case ID_ADV_DRIVES:
			update_enables();
			return 0;
		case ID_SHARE_BROWSE:
			browse_share();
			return 0;
		case ID_OPEN_INI_DIR:
		case ID_OPEN_DL: {
			wchar_t dl[MAX_PATH];
			swprintf(dl, MAX_PATH, L"%ls\\download", ydkc_root());
			ydkc_open_dir(dl);
			return 0;
		}
		case ID_IMP_SMC:
			import_key_file(L"smc-keys.txt", L"実機 Mac の smc-keys.txt を選択", L"SMC 鍵ファイル (*.txt)\0*.txt\0すべてのファイル (*.*)\0*.*\0");
			return 0;
		case ID_IMP_SMBIOS:
			import_key_file(L"smbios.txt", L"実機 Mac の smbios.txt を選択", L"SMBIOS ファイル (*.txt)\0*.txt\0すべてのファイル (*.*)\0*.*\0");
			return 0;
		case ID_IMP_AMFI:
			import_amfi_file();
			return 0;
		case ID_RECHECK:
			refresh_env_check();
			update_status();
			return 0;
		case ID_SHUTDOWN:
			if (!ydkc_request_shutdown())
				MessageBoxW(w, L"終了要求を送れませんでした（ログフォルダの input.txt が見つかりません）。", L"システム終了", MB_OK | MB_ICONWARNING);
			update_status();
			return 0;
		case ID_KILL:
			if (MessageBoxW(w,
					L"macOS を強制終了します。保存していない作業が失われることがあります。\n"
					L"通常は先に「システム終了」をお試しください。強制終了しますか？",
					L"強制終了の確認", MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) == IDYES)
				ydkc_force_stop();
			update_status();
			return 0;
		}
		break;
	}
	case WM_CLOSE: {
		ui_to_cfg(&g_cfg);
		ydkc_cfg_save(&g_cfg);
		struct ydkc_state st;
		ydkc_state(&st);
		if (st.own &&
		    MessageBoxW(w,
				L"macOS は起動中です。ランチャーを閉じても macOS は動き続けますが、再起動時の自動復帰はできなくなります。\n閉じますか？",
				L"yadokari-xnu ランチャー", MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2) != IDYES)
			return 0;
		KillTimer(w, 1);
		DestroyWindow(w);
		return 0;
	}
	case WM_DESTROY:
		destroy_fonts(g_fonts);
		memset(g_fonts, 0, sizeof g_fonts);
		if (g_brSide)
			DeleteObject(g_brSide);
		if (g_brBg)
			DeleteObject(g_brBg);
		if (g_brWhite)
			DeleteObject(g_brWhite);
		if (g_brTab)
			DeleteObject(g_brTab);
		PostQuitMessage(0);
		return 0;
	}
	return DefWindowProcW(w, m, wp, lp);
}

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE prev, PWSTR cmdline, int show)
{
	(void)prev;
	(void)cmdline;
	g_inst = inst;
	int argc = 0;
	wchar_t **argv = CommandLineToArgvW(GetCommandLineW(), &argc);
	if (!ydkc_init(NULL))
		return ydkc_no_root(argc > 1);

	/* --print-args / start / stop / status / --help は CLI としてそのまま動かす */
	if (argc > 1) {
		const wchar_t *a1 = argv[1];
		if (!wcscmp(a1, L"--print-args") || !wcscmp(a1, L"prepare") || !wcscmp(a1, L"start") || !wcscmp(a1, L"stop") || !wcscmp(a1, L"status") ||
		    !wcscmp(a1, L"--help") || !wcscmp(a1, L"-h") || !wcscmp(a1, L"/?"))
			return ydkc_run_cli(argc, argv);
	}

	ydkc_cfg_load(&g_cfg);
	int noact = 0;
	for (int i = 1; i < argc; i++) {
		if (!wcscmp(argv[i], L"--noactivate"))
			noact = 1;
	}

	INITCOMMONCONTROLSEX icc = {sizeof icc, ICC_STANDARD_CLASSES | ICC_WIN95_CLASSES | ICC_TAB_CLASSES | ICC_PROGRESS_CLASS};
	InitCommonControlsEx(&icc);
	CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);

	WNDCLASSEXW wc = {
		.cbSize = sizeof wc,
		.style = CS_HREDRAW | CS_VREDRAW,
		.lpfnWndProc = wnd_proc,
		.hInstance = inst,
		.hIcon = LoadIconW(NULL, IDI_APPLICATION),
		.hCursor = LoadCursorW(NULL, IDC_ARROW),
		.hbrBackground = NULL,
		.lpszClassName = L"YdkMacLauncherWnd",
	};
	RegisterClassExW(&wc);

	DWORD st = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
	UINT d0 = query_dpi(NULL);
	RECT r = {0, 0, MulDiv(WIN_W, (int)d0, 96), MulDiv(WIN_H, (int)d0, 96)};
	adjust_rect_for_dpi(&r, st, WS_EX_APPWINDOW, d0);
	int ww = r.right - r.left, wh = r.bottom - r.top;
	int sw = GetSystemMetrics(SM_CXSCREEN), sh = GetSystemMetrics(SM_CYSCREEN);
	HWND w = CreateWindowExW(WS_EX_APPWINDOW, wc.lpszClassName, L"yadokari-xnu ランチャー", st, (sw - ww) / 2, (sh - wh) / 2, ww, wh, NULL, NULL,
				 inst, NULL);
	if (!w) {
		CoUninitialize();
		return 1;
	}
	ShowWindow(w, noact ? SW_SHOWNOACTIVATE : show);
	UpdateWindow(w);

	MSG msg;
	while (GetMessageW(&msg, NULL, 0, 0) > 0) {
		if (!IsDialogMessageW(w, &msg)) {
			TranslateMessage(&msg);
			DispatchMessageW(&msg);
		}
	}
	CoUninitialize();
	return (int)msg.wParam;
}
