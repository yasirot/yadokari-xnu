// SPDX-License-Identifier: MIT
// ydkmac2.exe: yadokari-xnu のランチャーの新しい画面。見た目は src/launcher/mock/launcher_mock.cpp (12-06 のモック) のとおり。
// 設定の読み書き、起こし方、システム終了、強制終了、コマンド (--print-args、start、stop、status) は ydkmac.c を
// -DYDKMAC_CORE で組んだ芯 (ydkmac_core.h の ydkc_*) をそのまま呼ぶ。この画面は描くことと入力だけを持つ。
// - 描き方: Win32 + Direct2D / DirectWrite。色、文字の段階、角丸、基本の余白は src/launcher/design/tokens.h
// - 文字を入れる欄と出力は本物の EDIT (IME、クリップボード、UI Automation がそのまま効く)。切り替え、ボタン、チップは自前で
//   描き、フォーカスは窓の中で持つ (Tab / Shift+Tab、Space で切り替え、Enter で起動、Alt+S/D/K/L)
// - 引数: --ini <path> (設定のファイルを替える)、--dark / --light (launcher.ini の theme より先)、--noactivate (確かめ用。
//   focus を取らずに出して後ろに置く)。ほかの引数は ydkmac と同じ: 1 つ目が --print-args、start、stop、status ならコマンド、
//   そうでなければ設定の引数 (--perf、--no-gpu など) を launcher.ini の上に重ねて画面を開く
#ifndef UNICODE
#define UNICODE
#endif
#include <windows.h>
#include <windowsx.h>
#include <dwmapi.h>
#include <d2d1.h>
#include <dwrite.h>
#include <commdlg.h>
#include <shellapi.h>
#include <shlobj.h>
#include <oleacc.h>
#include <cwchar>
#include <cwctype>
#include "../ydkmac_core.h"
#include "../design/tokens.h"

using namespace tokens;

// ---- 配置の定数 (epx)。モックと同じ値。決まったら tokens.json に移す ----
static const float kWinW = 960, kWinH = 720;
static const float kMinW = 900, kMinH = 660;
static const float kHeaderH = 64;
static const float kSettingsMinH = 404; // 設定の 2 枚のカードの高さ (ドライブのチップが 3 段以上なら伸ばす)
static const float kRowH = 32;          // 1 行の設定
static const float kRow2H = 44;         // 名前と説明の 2 行の設定
static const float kSecH = 28;          // 節の見出し
static const float kCapH = 16;          // 部品の下の説明
static const float kCtlH = 28;          // 行の中の入力欄とボタン
static const float kEditH = 20;         // 入力欄の中の EDIT の高さ
static const float kLabelW = 72;        // 入力欄の前の名前
static const float kBrowseW = 72;
static const float kToggleW = 40, kToggleH = 20;
static const float kCheck = 18;
static const float kChipW = 80;
static const float kIconBtn = 28;

static const wchar_t kIconCheck[] = L"", kIconCopy[] = L"", kIconWarning[] = L"";

enum Kind { K_BUTTON, K_TOGGLE, K_CHECK, K_CHIP, K_EDIT, K_ICON };
enum Id {
	ID_START = 1, ID_SHUTDOWN, ID_KILL, ID_LOGS, ID_IMAGE, ID_IMAGE_BROWSE, ID_GPU, ID_RESTART, ID_AMFI, ID_SBX,
	ID_CPUS, ID_MEM, ID_CLIP, ID_SHAREON, ID_SHARE, ID_SHARE_BROWSE, ID_SHARENAME, ID_SHAREWRITE, ID_DRIVESON, ID_SHARENET,
	ID_PERF, ID_COPY, ID_OUTPUT, ID_ARM, ID_ARM_FULL, ID_DRV0 = 100
};

struct Item {
	int id;
	Kind kind;
	D2D1_RECT_F hit, vis; // 当たり (行の全体のこともある) と、フォーカスの枠を描く所
	bool en;
	HWND ed;
};

// ---- 状態 ----
static HWND g_hwnd;
static ID2D1Factory *g_d2d;
static IDWriteFactory *g_dw;
static ID2D1HwndRenderTarget *g_rt;
static ID2D1SolidColorBrush *g_br;
static IDWriteTextFormat *g_fBody, *g_fStrong, *g_fCaption, *g_fSubtitle, *g_fIcon, *g_fIcon16;
static bool g_dark;
static Colors g_hc;
static const Colors *C;
static UINT g_dpi = 96;
static HFONT g_fontEdit, g_fontMono;
static HBRUSH g_brField, g_brCard;
static HWND g_edImage, g_edCpus, g_edMem, g_edShare, g_edShareName, g_edOut;
static struct cfg g_cfg;
static struct ydkc_state g_st;
static Item g_it[MAXDRV + 40];
static int g_nit;
static bool g_drawing;
static int g_focusId = ID_START, g_hotId, g_pressedId;
static bool g_kbd, g_alt, g_mainFocused;
static int g_previewDrive = -1; // 説明の行に詳しく出すドライブ (チップに乗っている時)
static SYSTEMTIME g_started, g_exitAt;
static long long g_prevExit = -1;
static bool g_haveLast;
static SYSTEMTIME g_lastWhen;
static long long g_lastCode;
static wchar_t g_build[256], g_playName[64];

// ---- 小物 ----
static D2D1_COLOR_F col(const Rgba &c) { return D2D1::ColorF(c.r, c.g, c.b, c.a); }
static COLORREF cref(const Rgba &c) { return RGB((int)(c.r * 255 + .5f), (int)(c.g * 255 + .5f), (int)(c.b * 255 + .5f)); }
static int px(float epx) { return ToPx(epx, g_dpi); }
static bool in(const D2D1_RECT_F &r, float x, float y) { return x >= r.left && x < r.right && y >= r.top && y < r.bottom; }
static D2D1_RECT_F rc(float x, float y, float w, float h) { return D2D1::RectF(x, y, x + w, y + h); }

static const wchar_t *exit_text(long long c)
{
	switch (c) {
	case 0: return L"終了";
	case 11: return L"正常に電源オフ";
	case 12: return L"macOS の再起動";
	case 6: return L"XNU の panic";
	case 4: return L"XNU の例外";
	case 3: return L"未対応の記号に触れた";
	case 8: return L"見張りの時間切れ";
	case 9: return L"出力が止まった";
	case 10: return L"ydkproc が終了した";
	case 1: return L"強制終了か、起動できなかった";
	default: return L"その他";
	}
}

static int auto_cpus()
{
	int lc = (int)GetActiveProcessorCount(ALL_PROCESSOR_GROUPS) - 8; // ydkmac.c の make_plan と同じ
	return lc < 4 ? 4 : lc > 12 ? 12 : lc;
}

// ドライブの状態: 0 非公開、1 読み取り、2 読み書き
static int drive_state(wchar_t L)
{
	wchar_t l = (wchar_t)towlower(L);
	if (wcschr(g_cfg.drives_hide, L) || wcschr(g_cfg.drives_hide, l))
		return 0;
	return (wcschr(g_cfg.drives_write, L) || wcschr(g_cfg.drives_write, l)) ? 2 : 1;
}

static void str_remove(wchar_t *s, wchar_t L)
{
	wchar_t l = (wchar_t)towlower(L), *d = s;
	for (const wchar_t *p = s; *p; p++)
		if (*p != L && *p != l)
			*d++ = *p;
	*d = 0;
}

static void str_add(wchar_t *s, size_t cap, wchar_t L)
{
	size_t n = wcslen(s);
	if (n + 1 < cap) {
		s[n] = L;
		s[n + 1] = 0;
	}
}

static void drive_cycle(wchar_t L)
{
	int next = (drive_state(L) + 1) % 3;
	str_remove(g_cfg.drives_hide, L);
	str_remove(g_cfg.drives_write, L);
	if (next == 0)
		str_add(g_cfg.drives_hide, 32, L);
	else if (next == 2)
		str_add(g_cfg.drives_write, 32, L);
}

// ---- 色と文字 ----
static IDWriteTextFormat *mkfmt(const wchar_t *family, float size, float line, DWRITE_FONT_WEIGHT w)
{
	IDWriteTextFormat *f = nullptr;
	g_dw->CreateTextFormat(family, nullptr, w, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, size, L"ja-JP", &f);
	if (!f)
		return nullptr;
	f->SetLineSpacing(DWRITE_LINE_SPACING_METHOD_UNIFORM, line, line * 0.8f); // 和文と欧文で行送りを揃える
	f->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
	f->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
	DWRITE_TRIMMING tr = {DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
	IDWriteInlineObject *sign = nullptr;
	if (SUCCEEDED(g_dw->CreateEllipsisTrimmingSign(f, &sign))) { // 入りきらない文字列は末尾を「…」にする
		f->SetTrimming(&tr, sign);
		sign->Release();
	}
	return f;
}

static int CALLBACK font_found(const LOGFONTW *, const TEXTMETRICW *, DWORD, LPARAM lp)
{
	*(bool *)lp = true;
	return 0;
}

static bool font_exists(const wchar_t *face)
{
	LOGFONTW lf = {};
	lf.lfCharSet = DEFAULT_CHARSET;
	wcsncpy(lf.lfFaceName, face, LF_FACESIZE - 1);
	bool found = false;
	HDC dc = GetDC(nullptr);
	EnumFontFamiliesExW(dc, &lf, font_found, (LPARAM)&found, 0);
	ReleaseDC(nullptr, dc);
	return found;
}

static HFONT mkfont(float epx, const wchar_t *face, const wchar_t *fallback)
{
	return CreateFontW(-px(epx), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
			   CLEARTYPE_QUALITY, DEFAULT_PITCH, font_exists(face) ? face : fallback);
}

static void make_gdi()
{
	if (g_fontEdit)
		DeleteObject(g_fontEdit);
	if (g_fontMono)
		DeleteObject(g_fontMono);
	g_fontEdit = mkfont(14, L"Segoe UI Variable Text", L"Segoe UI");
	g_fontMono = mkfont(12, L"Cascadia Mono", L"Consolas");
	if (g_brField)
		DeleteObject(g_brField);
	if (g_brCard)
		DeleteObject(g_brCard);
	g_brField = CreateSolidBrush(cref(C->secondary));
	g_brCard = CreateSolidBrush(cref(C->card));
	HWND eds[] = {g_edImage, g_edCpus, g_edMem, g_edShare, g_edShareName};
	for (HWND e : eds)
		if (e)
			SendMessageW(e, WM_SETFONT, (WPARAM)g_fontEdit, TRUE);
	if (g_edOut)
		SendMessageW(g_edOut, WM_SETFONT, (WPARAM)g_fontMono, TRUE);
}

static void pick_colors()
{
	HIGHCONTRASTW hc = {sizeof hc};
	if (SystemParametersInfoW(SPI_GETHIGHCONTRAST, sizeof hc, &hc, 0) && (hc.dwFlags & HCF_HIGHCONTRASTON)) {
		g_hc = HighContrastColors();
		C = &g_hc;
	} else {
		C = g_dark ? &kDark : &kLight;
	}
}

// ---- 描く (g_drawing でない時は何もしない。配置だけの回と描く回で同じ道をたどる) ----
static void fill_rr(const D2D1_RECT_F &r, float rad, const Rgba &c)
{
	if (!g_drawing)
		return;
	g_br->SetColor(col(c));
	g_rt->FillRoundedRectangle(D2D1::RoundedRect(r, rad, rad), g_br);
}

static void stroke_rr(const D2D1_RECT_F &r, float rad, const Rgba &c, float t = 1)
{
	if (!g_drawing)
		return;
	g_br->SetColor(col(c));
	g_rt->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(r.left + t / 2, r.top + t / 2, r.right - t / 2, r.bottom - t / 2), rad, rad), g_br, t);
}

static void hline(float x0, float x1, float y, const Rgba &c, float t = 1)
{
	if (!g_drawing)
		return;
	g_br->SetColor(col(c));
	g_rt->DrawLine(D2D1::Point2F(x0, y), D2D1::Point2F(x1, y), g_br, t);
}

static void dot(float cx, float cy, float r, const Rgba &c)
{
	if (!g_drawing)
		return;
	g_br->SetColor(col(c));
	g_rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), r, r), g_br);
}

static void text(const wchar_t *s, IDWriteTextFormat *f, const D2D1_RECT_F &r, const Rgba &c,
		 DWRITE_TEXT_ALIGNMENT a = DWRITE_TEXT_ALIGNMENT_LEADING)
{
	if (!g_drawing)
		return;
	f->SetTextAlignment(a);
	g_br->SetColor(col(c));
	g_rt->DrawText(s, (UINT32)wcslen(s), f, r, g_br, D2D1_DRAW_TEXT_OPTIONS_CLIP);
}

static void focus_ring(const D2D1_RECT_F &r, float rad)
{
	stroke_rr(D2D1::RectF(r.left - 3, r.top - 3, r.right + 3, r.bottom + 3), rad + 2, C->ring, 2);
	stroke_rr(D2D1::RectF(r.left - 1, r.top - 1, r.right + 1, r.bottom + 1), rad + 1, C->ring_inner, 1);
}

static Item *add_item(int id, Kind k, const D2D1_RECT_F &hit, const D2D1_RECT_F &vis, bool en, HWND ed = nullptr)
{
	if (g_nit >= (int)(sizeof g_it / sizeof *g_it))
		return nullptr;
	Item *it = &g_it[g_nit++];
	*it = {id, k, hit, vis, en, ed};
	return it;
}

static bool has_focus(int id) { return g_focusId == id && g_mainFocused && g_kbd; }
static bool is_hot(int id) { return g_hotId == id; }
static bool is_pressed(int id) { return g_pressedId == id && g_hotId == id; }

static void place(HWND ed, const D2D1_RECT_F &r)
{
	if (g_drawing || !ed)
		return;
	int l = px(r.left), t = px(r.top), w = px(r.right) - l, h = px(r.bottom) - t;
	RECT cur;
	GetWindowRect(ed, &cur);
	MapWindowPoints(nullptr, g_hwnd, (POINT *)&cur, 2);
	if (cur.left != l || cur.top != t || cur.right - cur.left != w || cur.bottom - cur.top != h) // 同じ所なら動かさない (毎秒の描き直しを避ける)
		MoveWindow(ed, l, t, w, h, TRUE);
}

enum BtnStyle { B_PRIMARY, B_STANDARD };

static void button(int id, const wchar_t *s, const D2D1_RECT_F &r, BtnStyle style, bool en)
{
	add_item(id, K_BUTTON, r, r, en);
	const float rad = dim::button_radius;
	if (style == B_PRIMARY && en) {
		fill_rr(r, rad, C->primary);
		if (is_pressed(id))
			fill_rr(r, rad, C->pressed);
		else if (is_hot(id))
			fill_rr(r, rad, C->hover);
		text(s, g_fBody, r, C->on_primary, DWRITE_TEXT_ALIGNMENT_CENTER);
	} else {
		fill_rr(r, rad, C->secondary);
		if (en && is_pressed(id))
			fill_rr(r, rad, C->pressed);
		else if (en && is_hot(id))
			fill_rr(r, rad, C->hover);
		stroke_rr(r, rad, C->divider);
		text(s, g_fBody, r, en ? C->on_secondary : C->disabled_foreground, DWRITE_TEXT_ALIGNMENT_CENTER);
	}
	if (en && has_focus(id))
		focus_ring(r, rad);
}

static void toggle_switch(int id, const D2D1_RECT_F &row, float x, float cy, bool on, bool en)
{
	D2D1_RECT_F v = rc(x, cy - kToggleH / 2, kToggleW, kToggleH);
	add_item(id, K_TOGGLE, row, v, en);
	const float r = kToggleH / 2;
	if (on) {
		fill_rr(v, r, en ? C->accent : C->disabled_foreground);
		if (en && is_hot(id))
			fill_rr(v, r, C->hover);
		dot(v.right - r, cy, 6, C->on_accent);
	} else {
		const Rgba &c = en ? C->control_border : C->disabled_foreground;
		if (en && is_hot(id))
			fill_rr(v, r, C->hover);
		stroke_rr(v, r, c);
		dot(x + r, cy, 5, c);
	}
	if (en && has_focus(id))
		focus_ring(v, r);
}

static void checkbox(int id, float x, float cy, bool on, bool en, const wchar_t *label)
{
	D2D1_RECT_F box = rc(x, cy - kCheck / 2, kCheck, kCheck);
	add_item(id, K_CHECK, rc(x, cy - kCtlH / 2, kCheck + dim::space_8 + 150, kCtlH), box, en);
	if (on) {
		fill_rr(box, dim::radius_control, en ? C->accent : C->disabled_foreground);
		text(kIconCheck, g_fIcon, box, C->on_accent, DWRITE_TEXT_ALIGNMENT_CENTER);
	} else {
		stroke_rr(box, dim::radius_control, en ? C->control_border : C->disabled_foreground);
	}
	if (en && is_hot(id))
		fill_rr(box, dim::radius_control, C->hover);
	text(label, g_fBody, rc(x + kCheck + dim::space_8, cy - 10, 150, 20), en ? C->foreground : C->disabled_foreground);
	if (en && has_focus(id))
		focus_ring(box, dim::radius_control);
}

// 入力欄: 背景と下線を描き、EDIT をその中に置く。suffix は欄の右の中に出す単位 (MB など)
static void field(int id, HWND ed, const D2D1_RECT_F &r, bool en, const wchar_t *suffix = nullptr)
{
	add_item(id, K_EDIT, r, r, en, ed);
	const bool focused = ed && GetFocus() == ed;
	fill_rr(r, dim::input_radius, C->secondary);
	stroke_rr(r, dim::input_radius, C->divider);
	if (focused)
		hline(r.left + dim::input_radius, r.right - dim::input_radius, r.bottom - 1, C->accent, 2);
	else
		hline(r.left + dim::input_radius, r.right - dim::input_radius, r.bottom - 0.5f, en ? C->control_border : C->divider);
	float sw = 0;
	if (suffix) {
		sw = 32;
		text(suffix, g_fBody, D2D1::RectF(r.right - sw - dim::input_padding_x, r.top, r.right - dim::input_padding_x, r.bottom),
		     en ? C->muted_foreground : C->disabled_foreground, DWRITE_TEXT_ALIGNMENT_TRAILING);
	}
	const float cy = (r.top + r.bottom) / 2;
	place(ed, D2D1::RectF(r.left + dim::input_padding_x, cy - kEditH / 2, r.right - dim::input_padding_x - sw, cy + kEditH / 2));
}

static void chip(int id, const wchar_t *s, const D2D1_RECT_F &r, int state, bool en)
{
	add_item(id, K_CHIP, r, r, en);
	const float rad = dim::radius_control;
	if (!en) {
		stroke_rr(r, rad, C->divider);
		text(s, g_fCaption, r, C->disabled_foreground, DWRITE_TEXT_ALIGNMENT_CENTER);
		return;
	}
	if (state == 2) {
		fill_rr(r, rad, C->selection);
		text(s, g_fCaption, r, C->on_selection, DWRITE_TEXT_ALIGNMENT_CENTER);
	} else if (state == 1) {
		fill_rr(r, rad, C->muted);
		text(s, g_fCaption, r, C->foreground, DWRITE_TEXT_ALIGNMENT_CENTER);
	} else {
		stroke_rr(r, rad, C->control_border);
		text(s, g_fCaption, r, C->muted_foreground, DWRITE_TEXT_ALIGNMENT_CENTER);
	}
	if (is_pressed(id))
		fill_rr(r, rad, C->pressed);
	else if (is_hot(id))
		fill_rr(r, rad, C->hover);
	if (has_focus(id))
		focus_ring(r, rad);
}

static void card(const D2D1_RECT_F &r)
{
	fill_rr(r, dim::radius_overlay, C->card);
	stroke_rr(r, dim::radius_overlay, C->divider);
}

// カードの中で上から設定を並べる
struct Pane {
	float x, w, y;
	bool first;
};

static void section(Pane &p, const wchar_t *name)
{
	if (!p.first)
		hline(p.x, p.x + p.w, p.y + 0.5f, C->divider);
	p.first = false;
	text(name, g_fStrong, rc(p.x, p.y + 4, p.w, kSecH - 4), C->foreground);
	p.y += kSecH;
}

static void toggle_row(Pane &p, int id, const wchar_t *name, const wchar_t *desc, bool on, bool en = true)
{
	const float h = desc ? kRow2H : kRowH, w = p.w - kToggleW - dim::space_16;
	const Rgba &fg = en ? C->foreground : C->disabled_foreground;
	if (!desc) {
		text(name, g_fBody, rc(p.x, p.y, w, kRowH), fg);
	} else {
		text(name, g_fBody, rc(p.x, p.y + 4, w, 20), fg);
		text(desc, g_fCaption, rc(p.x, p.y + 24, w, kCapH), en ? C->muted_foreground : C->disabled_foreground);
	}
	toggle_switch(id, rc(p.x, p.y, p.w, h), p.x + p.w - kToggleW, p.y + h / 2, on, en);
	p.y += h;
}

// 名前、入力欄、参照ボタンの 1 行
static void path_row(Pane &p, float x, const wchar_t *name, int id, HWND ed, int browse, bool en)
{
	const float cy = p.y + kRowH / 2, right = p.x + p.w, fx = x + kLabelW;
	text(name, g_fBody, rc(x, p.y, kLabelW, kRowH), en ? C->foreground : C->disabled_foreground);
	field(id, ed, rc(fx, cy - kCtlH / 2, right - kBrowseW - dim::button_gap - fx, kCtlH), en);
	button(browse, L"参照…", rc(right - kBrowseW, cy - kCtlH / 2, kBrowseW, kCtlH), B_STANDARD, en);
	p.y += kRowH;
}

static int chips_per_row(float w) { return (int)((w - dim::space_16 + dim::toolbar_gap) / (kChipW + dim::toolbar_gap)); }

static float settings_height(float colw)
{
	int per = chips_per_row(colw - 2 * dim::space_16), n = ydkc_ndrives();
	int rows = per > 0 ? (n + per - 1) / per : 1;
	if (rows < 1)
		rows = 1;
	float need = dim::space_8 + 2 * kSecH + 3 * kRowH + 4 * kRow2H + rows * kRowH + dim::space_8; // 共有のカード
	return need > kSettingsMinH ? need : kSettingsMinH;
}

// ---- 窓の中身 ----
static void draw_header(float W)
{
	const float P = dim::space_16;
	text(L"yadokari-xnu", g_fSubtitle, rc(P, 8, 300, 28), C->foreground);
	wchar_t s[320];
	Rgba dc = C->muted_foreground;
	if (g_st.own) {
		DWORD sec = (GetTickCount() - g_st.t_start) / 1000;
		if (g_st.shutdown_t0) {
			swprintf(s, 320, L"システム終了を待っています (%lu 秒)", (GetTickCount() - g_st.shutdown_t0) / 1000);
			dc = C->warning;
		} else {
			swprintf(s, 320, L"実行中 · %02u:%02u に起動 (%lu 分経過)%ls", g_started.wHour, g_started.wMinute, sec / 60,
				 g_st.n > 1 ? L" · macOS の再起動で起動し直した" : L"");
			dc = C->success;
		}
	} else if (g_st.running) {
		if (g_st.shutdown_t0) {
			swprintf(s, 320, L"ほかから起動したゲスト · システム終了を待っています (%lu 秒)", (GetTickCount() - g_st.shutdown_t0) / 1000);
			dc = C->warning;
		} else {
			swprintf(s, 320, L"実行中 (ほかから起動したゲスト)");
			dc = C->success;
		}
	} else if (g_st.last_exit >= 0) {
		swprintf(s, 320, L"停止中 · %02u:%02u に終了 (終了コード %lld: %ls)", g_exitAt.wHour, g_exitAt.wMinute, g_st.last_exit,
			 exit_text(g_st.last_exit));
	} else if (g_haveLast) {
		swprintf(s, 320, L"停止中 · 前回は %02u-%02u %02u:%02u に終了 (終了コード %lld: %ls)", g_lastWhen.wMonth, g_lastWhen.wDay,
			 g_lastWhen.wHour, g_lastWhen.wMinute, g_lastCode, exit_text(g_lastCode));
	} else {
		swprintf(s, 320, L"停止中");
	}
	dot(P + 4, 46, 4, dc);
	text(s, g_fCaption, rc(P + 14, 38, W / 2, 16), C->muted_foreground);

	const bool busy = g_st.own || g_st.running;
	const float by = (kHeaderH - dim::button_height) / 2, bh = dim::button_height;
	float bx = W - P;
	bx -= 112;
	button(ID_LOGS, g_alt ? L"ログを開く(L)" : L"ログを開く", rc(bx, by, 112, bh), B_STANDARD, true);
	bx -= dim::button_gap + 104;
	button(ID_KILL, g_alt ? L"強制終了(K)" : L"強制終了", rc(bx, by, 104, bh), B_STANDARD, g_st.running);
	bx -= dim::button_gap + 128;
	button(ID_SHUTDOWN, g_alt ? L"システム終了(D)" : L"システム終了", rc(bx, by, 128, bh), B_STANDARD, g_st.running);
	bx -= dim::button_gap + 96;
	button(ID_START, g_alt ? L"起動(S)" : L"起動", rc(bx, by, 96, bh), B_PRIMARY, !busy);
	hline(0, W, kHeaderH - 0.5f, C->divider);
}

static void draw_launch_card(float x, float y, float w, float h)
{
	card(rc(x, y, w, h));
	Pane p{x + dim::space_16, w - 2 * dim::space_16, y + dim::space_8, true};

	section(p, L"起動");
	path_row(p, p.x, L"イメージ", ID_IMAGE, g_edImage, ID_IMAGE_BROWSE, true);
	text(L"空欄なら download\\macos-image.txt のイメージを使う", g_fCaption, rc(p.x + kLabelW, p.y, p.w - kLabelW, kCapH),
	     C->muted_foreground);
	p.y += kCapH;
	toggle_row(p, ID_GPU, L"GPU を使用する", nullptr, g_cfg.gpu);
	{
		const bool ready = ydkc_arm_ready() != 0;
		toggle_row(p, ID_ARM, L"アプリを ARM で動かす", ready ? L"ARM 版のないアプリは x86 で動く。次の起動から有効" : L"tools\\install-arm.ps1 を実行すると使える",
			   g_cfg.arm != 0, ready || g_cfg.arm != 0);
		toggle_row(p, ID_ARM_FULL, L"フル ARM64 で動かす", L"launchd / WindowServer / デーモンも含めて ARM64 で動かす",
			   g_cfg.arm == 2, g_cfg.arm != 0);
	}
	toggle_row(p, ID_RESTART, L"自動で起動し直す", L"macOS で再起動を選んだとき", !g_cfg.no_restart);

	section(p, L"正規の kext");
	toggle_row(p, ID_AMFI, L"AMFI", L"コード署名を検証する", g_cfg.real_amfi);
	toggle_row(p, ID_SBX, L"Sandbox と Quarantine", L"AMFI が有効なときだけ使える", g_cfg.real_sbx, g_cfg.real_amfi != 0);

	section(p, L"リソース");
	const float cy = p.y + kRowH / 2, mx = p.x + 48 + 104 + dim::space_24;
	text(L"CPU", g_fBody, rc(p.x, p.y, 48, kRowH), C->foreground);
	field(ID_CPUS, g_edCpus, rc(p.x + 48, cy - kCtlH / 2, 104, kCtlH), true);
	text(L"メモリ", g_fBody, rc(mx, p.y, 56, kRowH), C->foreground);
	field(ID_MEM, g_edMem, rc(mx + 56, cy - kCtlH / 2, 120, kCtlH), true, L"MB");
	p.y += kRowH;
	text(L"CPU は空欄で自動。メモリの既定値はホストの物理メモリで変わる", g_fCaption, rc(p.x, p.y, p.w, kCapH), C->muted_foreground);
}

static void draw_share_card(float x, float y, float w, float h)
{
	card(rc(x, y, w, h));
	Pane p{x + dim::space_16, w - 2 * dim::space_16, y + dim::space_8, true};
	const float ix = p.x + dim::space_16; // 字下げした行
	const bool sh = g_cfg.share_on != 0, dr = g_cfg.drives_on != 0;

	section(p, L"共有");
	toggle_row(p, ID_CLIP, L"クリップボードを共有する", nullptr, g_cfg.clipboard);
	wchar_t desc[160];
	swprintf(desc, 160, L"macOS では /Volumes/%ls に表示される", g_cfg.share_name[0] ? g_cfg.share_name : L"(名前)");
	toggle_row(p, ID_SHAREON, L"共有フォルダー", desc, sh);
	path_row(p, ix, L"フォルダー", ID_SHARE, g_edShare, ID_SHARE_BROWSE, sh);
	{
		const float cy = p.y + kRowH / 2, fx = ix + kLabelW;
		text(L"名前", g_fBody, rc(ix, p.y, kLabelW, kRowH), sh ? C->foreground : C->disabled_foreground);
		field(ID_SHARENAME, g_edShareName, rc(fx, cy - kCtlH / 2, 96, kCtlH), sh);
		checkbox(ID_SHAREWRITE, fx + 96 + dim::space_16, cy, g_cfg.share_write != 0, sh, L"書き込みを許可する");
		p.y += kRowH;
	}
	// ドライブ: チップに乗っている時は、説明の行にそのドライブの名前と大きさを出す
	wchar_t ddesc[200] = L"公開したドライブは macOS のどのプログラムからも読める";
	if (const struct drive *d = ydkc_drive(g_previewDrive)) {
		wchar_t sz[32] = L"";
		if (d->size)
			swprintf(sz, 32, d->size >= (1ull << 40) ? L"、%.1f TB" : L"、%.0f GB",
				 d->size >= (1ull << 40) ? (double)d->size / (1ull << 40) : (double)d->size / (1ull << 30));
		swprintf(ddesc, 200, L"%lc: %ls (%ls%ls)%ls", d->letter, d->label[0] ? d->label : L"名前なし", d->fs[0] ? d->fs : L"?", sz,
			 d->ntfs ? L"。クリックで 非公開 → 読み取り → 読み書き" : L"。NTFS でないので公開できない");
	}
	toggle_row(p, ID_DRIVESON, L"ドライブを公開する", ddesc, dr);
	{
		const int per = chips_per_row(p.w) > 0 ? chips_per_row(p.w) : 1;
		for (int i = 0; i < ydkc_ndrives(); i++) {
			const struct drive *d = ydkc_drive(i);
			const int col_ = i % per, row_ = i / per;
			const int st = drive_state(d->letter);
			wchar_t s[32];
			if (!d->ntfs)
				swprintf(s, 32, L"%lc: 使えない", d->letter);
			else
				swprintf(s, 32, L"%lc: %ls", d->letter, st == 0 ? L"非公開" : st == 1 ? L"読み取り" : L"読み書き");
			const float cy = p.y + row_ * kRowH + kRowH / 2, cx = ix + col_ * (kChipW + dim::toolbar_gap);
			chip(ID_DRV0 + i, s, rc(cx, cy - dim::control_height_compact / 2, kChipW, dim::control_height_compact), st, dr && d->ntfs);
		}
		const int rows = (ydkc_ndrives() + per - 1) / per;
		p.y += (rows > 0 ? rows : 1) * kRowH;
	}
	toggle_row(p, ID_SHARENET, L"ネットワークボリュームとして接続する", L"Finder のサイドバーには表示されない", g_cfg.share_net, sh || dr);

	section(p, L"記録");
	toggle_row(p, ID_PERF, L"パフォーマンスを記録する", L"プロセスごとのフォルト数とトラップ時間をログに残す", g_cfg.perf);
}

static void draw_output(float x, float y, float w, float h)
{
	card(rc(x, y, w, h));
	const float ix = x + dim::space_16, iw = w - 2 * dim::space_16;
	float ty = y + dim::space_8;
	text(L"出力", g_fStrong, rc(ix, ty, 200, 24), C->foreground);
	{
		D2D1_RECT_F r = rc(x + w - dim::space_16 + 4 - kIconBtn, ty - 2, kIconBtn, kIconBtn);
		add_item(ID_COPY, K_ICON, r, r, true);
		if (is_pressed(ID_COPY))
			fill_rr(r, dim::radius_control, C->pressed);
		else if (is_hot(ID_COPY))
			fill_rr(r, dim::radius_control, C->hover);
		text(kIconCopy, g_fIcon16, r, C->muted_foreground, DWRITE_TEXT_ALIGNMENT_CENTER);
		if (has_focus(ID_COPY))
			focus_ring(r, dim::radius_control);
	}
	ty += kSecH;
	// 正規の部品を切って起動している時は、見落とさない所に出す
	const wchar_t *warn = nullptr;
	if (g_st.own && !g_st.real_amfi)
		warn = L"AMFI をオフにして起動しています。コード署名は検証されません。";
	else if (g_st.own && !g_st.real_sbx)
		warn = L"Sandbox と Quarantine をオフにして起動しています。サンドボックスの制限と隔離の確認は行われません。";
	if (warn) {
		fill_rr(rc(ix, ty, iw, kRowH), dim::radius_control, C->muted);
		text(kIconWarning, g_fIcon16, rc(ix + dim::space_8, ty, 16, kRowH), C->warning, DWRITE_TEXT_ALIGNMENT_CENTER);
		text(warn, g_fBody, rc(ix + 32, ty, iw - 40, kRowH), C->foreground);
		ty += kRowH + dim::space_8;
	}
	D2D1_RECT_F r = D2D1::RectF(ix, ty, x + w - 4, y + h - dim::space_8);
	add_item(ID_OUTPUT, K_EDIT, r, r, true, g_edOut);
	place(g_edOut, r);
}

static void walk(bool draw)
{
	g_drawing = draw && g_rt;
	g_nit = 0;
	RECT cr;
	GetClientRect(g_hwnd, &cr);
	const float W = cr.right * 96.f / g_dpi, H = cr.bottom * 96.f / g_dpi, P = dim::space_16;
	if (g_drawing)
		g_rt->Clear(col(C->background));
	draw_header(W);
	const float top = kHeaderH + P, colw = (W - 3 * P) / 2, sh = settings_height(colw);
	draw_launch_card(P, top, colw, sh);
	draw_share_card(2 * P + colw, top, colw, sh);
	const float oy = top + sh + P, oh = H - dim::statusbar_height - P - oy;
	draw_output(P, oy, W - 2 * P, oh > 80 ? oh : 80);
	const float sy = H - dim::statusbar_height;
	if (g_drawing) {
		g_br->SetColor(col(C->background));
		g_rt->FillRectangle(D2D1::RectF(0, sy, W, H), g_br);
	}
	hline(0, W, sy + 0.5f, C->divider);
	text(g_build, g_fCaption, rc(dim::statusbar_padding_x, sy, W * 0.75f, dim::statusbar_height), C->muted_foreground);
	text(g_playName, g_fCaption, rc(W * 0.75f, sy, W * 0.25f - dim::statusbar_padding_x, dim::statusbar_height), C->muted_foreground,
	     DWRITE_TEXT_ALIGNMENT_TRAILING);
	g_drawing = false;
}

// ---- 設定と EDIT ----
static void get_text(HWND e, wchar_t *out, int cap)
{
	GetWindowTextW(e, out, cap);
	// 前後の空白と引用符を落とす (パスを貼った時)
	wchar_t *s = out;
	while (*s == L' ' || *s == L'"')
		s++;
	size_t n = wcslen(s);
	while (n && (s[n - 1] == L' ' || s[n - 1] == L'"'))
		s[--n] = 0;
	if (s != out)
		wmemmove(out, s, n + 1);
}

static void sync_from_edits()
{
	wchar_t n[32];
	get_text(g_edImage, g_cfg.image, MAX_PATH);
	get_text(g_edCpus, n, 32);
	g_cfg.cpus = _wtoi(n);
	get_text(g_edMem, n, 32);
	g_cfg.mem = _wtoi(n);
	get_text(g_edShare, g_cfg.share, MAX_PATH);
	get_text(g_edShareName, g_cfg.share_name, 64);
}

static void sync_to_edits()
{
	wchar_t n[32];
	SetWindowTextW(g_edImage, g_cfg.image);
	if (g_cfg.cpus > 0)
		swprintf(n, 32, L"%d", g_cfg.cpus);
	else
		n[0] = 0;
	SetWindowTextW(g_edCpus, n);
	swprintf(n, 32, L"%d", g_cfg.mem);
	SetWindowTextW(g_edMem, n);
	SetWindowTextW(g_edShare, g_cfg.share);
	SetWindowTextW(g_edShareName, g_cfg.share_name);
}

static void update_enables()
{
	HWND sh[] = {g_edShare, g_edShareName};
	for (HWND e : sh)
		if (!IsWindowEnabled(e) != !g_cfg.share_on)
			EnableWindow(e, g_cfg.share_on);
}

static void set_acc_name(IAccPropServices *aps, HWND e, const wchar_t *name)
{
	if (aps && e)
		aps->SetHwndPropStr(e, OBJID_CLIENT, CHILDID_SELF, PROPID_ACC_NAME, name);
}

static HWND mkedit(int id, DWORD style, int limit)
{
	HWND e = CreateWindowExW(0, L"EDIT", L"", WS_CHILD | WS_VISIBLE | WS_TABSTOP | style, 0, 0, 10, 10, g_hwnd, (HMENU)(INT_PTR)id,
				 GetModuleHandleW(nullptr), nullptr);
	if (limit)
		SendMessageW(e, EM_LIMITTEXT, (WPARAM)limit, 0);
	return e;
}

static void create_edits()
{
	g_edImage = mkedit(ID_IMAGE, ES_AUTOHSCROLL, MAX_PATH - 1);
	g_edCpus = mkedit(ID_CPUS, ES_AUTOHSCROLL | ES_NUMBER, 3);
	g_edMem = mkedit(ID_MEM, ES_AUTOHSCROLL | ES_NUMBER, 7);
	g_edShare = mkedit(ID_SHARE, ES_AUTOHSCROLL, MAX_PATH - 1);
	g_edShareName = mkedit(ID_SHARENAME, ES_AUTOHSCROLL, 63);
	g_edOut = mkedit(ID_OUTPUT, ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL | WS_VSCROLL, 0);
	SendMessageW(g_edOut, EM_SETLIMITTEXT, 0, 0);
	SendMessageW(g_edImage, EM_SETCUEBANNER, FALSE, (LPARAM)L"download\\macos-image.txt のイメージ");
	wchar_t cue[32];
	swprintf(cue, 32, L"自動 (%d)", auto_cpus());
	SendMessageW(g_edCpus, EM_SETCUEBANNER, TRUE, (LPARAM)cue);
	// UI Automation と読み上げに名前を渡す (見出しの文字は自前で描いているので、EDIT は名前を持たない)
	IAccPropServices *aps = nullptr;
	if (SUCCEEDED(CoCreateInstance(CLSID_AccPropServices, nullptr, CLSCTX_INPROC_SERVER, IID_IAccPropServices, (void **)&aps))) {
		set_acc_name(aps, g_edImage, L"イメージ");
		set_acc_name(aps, g_edCpus, L"CPU の数");
		set_acc_name(aps, g_edMem, L"メモリ (MB)");
		set_acc_name(aps, g_edShare, L"共有フォルダー");
		set_acc_name(aps, g_edShareName, L"共有フォルダーの名前");
		set_acc_name(aps, g_edOut, L"出力");
		aps->Release();
	}
}

// ---- 操作 ----
static void refresh(bool force);

static void browse_image()
{
	wchar_t f[MAX_PATH];
	get_text(g_edImage, f, MAX_PATH);
	OPENFILENAMEW of = {};
	of.lStructSize = sizeof of;
	of.hwndOwner = g_hwnd;
	of.lpstrFilter = L"ディスクのイメージ (*.img)\0*.img\0すべてのファイル (*.*)\0*.*\0";
	of.lpstrFile = f;
	of.nMaxFile = MAX_PATH;
	of.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
	if (GetOpenFileNameW(&of))
		SetWindowTextW(g_edImage, f);
}

static void browse_folder()
{
	BROWSEINFOW bi = {};
	bi.hwndOwner = g_hwnd;
	bi.lpszTitle = L"macOS に見せる Windows のフォルダー";
	bi.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE | BIF_USENEWUI;
	PIDLIST_ABSOLUTE pidl = SHBrowseForFolderW(&bi);
	if (!pidl)
		return;
	wchar_t p[MAX_PATH];
	if (SHGetPathFromIDListW(pidl, p)) {
		SetWindowTextW(g_edShare, p);
		g_cfg.share_on = 1;
		// 名前が空なら、フォルダーの名前を英数字だけにして入れる (/Volumes/<名前>。ydkmac と同じ)
		wchar_t nm[64];
		GetWindowTextW(g_edShareName, nm, 64);
		if (!nm[0]) {
			const wchar_t *base = wcsrchr(p, L'\\');
			base = base ? base + 1 : p;
			size_t k = 0;
			for (; *base && k < 30; base++)
				if ((*base >= L'A' && *base <= L'Z') || (*base >= L'a' && *base <= L'z') || (*base >= L'0' && *base <= L'9'))
					nm[k++] = *base;
			nm[k] = 0;
			SetWindowTextW(g_edShareName, k ? nm : L"Host");
		}
	}
	CoTaskMemFree(pidl);
}

static void copy_output()
{
	const wchar_t *s = ydkc_log(nullptr);
	size_t n = (wcslen(s) + 1) * sizeof(wchar_t);
	if (!OpenClipboard(g_hwnd))
		return;
	EmptyClipboard();
	HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE, n);
	if (h) {
		memcpy(GlobalLock(h), s, n);
		GlobalUnlock(h);
		if (!SetClipboardData(CF_UNICODETEXT, h))
			GlobalFree(h);
	}
	CloseClipboard();
}

static void save_cfg()
{
	sync_from_edits();
	ydkc_cfg_save(&g_cfg);
}

static Item *find_item(int id)
{
	for (int i = 0; i < g_nit; i++)
		if (g_it[i].id == id)
			return &g_it[i];
	return nullptr;
}

static void activate(int id)
{
	Item *it = find_item(id);
	if (!it || !it->en)
		return;
	switch (id) {
	case ID_START: {
		save_cfg();
		wchar_t err[512];
		if (ydkc_start(&g_cfg, err, 512) < 0)
			MessageBoxW(g_hwnd, err, L"起動できません", MB_OK | MB_ICONERROR);
		else
			GetLocalTime(&g_started);
		break;
	}
	case ID_SHUTDOWN:
		if (!ydkc_request_shutdown())
			MessageBoxW(g_hwnd, L"記録のフォルダーの input.txt が見つかりません。", L"システム終了", MB_OK | MB_ICONWARNING);
		break;
	case ID_KILL:
		if (MessageBoxW(g_hwnd,
				L"ゲストを強制終了します。保存していない内容は失われ、ディスクのイメージが書きかけになることがあります。\n"
				L"先に「システム終了」を試してください。強制終了しますか?",
				L"強制終了", MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) == IDYES)
			ydkc_force_stop();
		break;
	case ID_LOGS: ydkc_open_logs(); break;
	case ID_IMAGE_BROWSE: browse_image(); break;
	case ID_SHARE_BROWSE: browse_folder(); break;
	case ID_GPU: g_cfg.gpu = !g_cfg.gpu; break;
	case ID_ARM: g_cfg.arm = g_cfg.arm ? 0 : 1; break;
	case ID_ARM_FULL: g_cfg.arm = (g_cfg.arm == 2) ? 1 : 2; break;
	case ID_RESTART: g_cfg.no_restart = !g_cfg.no_restart; break;
	case ID_AMFI: g_cfg.real_amfi = !g_cfg.real_amfi; break;
	case ID_SBX: g_cfg.real_sbx = !g_cfg.real_sbx; break;
	case ID_CLIP: g_cfg.clipboard = !g_cfg.clipboard; break;
	case ID_SHAREON: g_cfg.share_on = !g_cfg.share_on; break;
	case ID_SHAREWRITE: g_cfg.share_write = !g_cfg.share_write; break;
	case ID_DRIVESON: g_cfg.drives_on = !g_cfg.drives_on; break;
	case ID_SHARENET: g_cfg.share_net = !g_cfg.share_net; break;
	case ID_PERF: g_cfg.perf = !g_cfg.perf; break;
	case ID_COPY: copy_output(); break;
	default:
		if (id >= ID_DRV0 && id < ID_DRV0 + MAXDRV) {
			if (const struct drive *d = ydkc_drive(id - ID_DRV0))
				drive_cycle(d->letter);
		}
		break;
	}
	refresh(true);
}

// フォーカスを id に移す (EDIT なら本物の focus、ほかは窓が focus を持ち、どれかを覚える)
static void focus_to(int id, bool select_all)
{
	Item *it = find_item(id);
	if (!it)
		return;
	g_focusId = id;
	if (GetActiveWindow() != g_hwnd) { // 前面でない時は focus を動かさない (窓を前に出さない)
		InvalidateRect(g_hwnd, nullptr, FALSE);
		return;
	}
	if (it->kind == K_EDIT && it->ed) {
		SetFocus(it->ed);
		if (select_all && it->ed != g_edOut)
			SendMessageW(it->ed, EM_SETSEL, 0, -1);
	} else {
		SetFocus(g_hwnd);
	}
	InvalidateRect(g_hwnd, nullptr, FALSE);
}

static void move_focus(int dir)
{
	if (!g_nit)
		return;
	int cur = -1;
	for (int i = 0; i < g_nit; i++)
		if (g_it[i].id == g_focusId)
			cur = i;
	for (int k = 1; k <= g_nit; k++) {
		int i = ((cur < 0 ? (dir > 0 ? -1 : 0) : cur) + dir * k + g_nit * 2) % g_nit;
		if (g_it[i].en) {
			focus_to(g_it[i].id, true);
			return;
		}
	}
}

static void move_chip(int dir)
{
	int i = g_focusId - ID_DRV0 + dir;
	while (i >= 0 && i < ydkc_ndrives()) {
		Item *it = find_item(ID_DRV0 + i);
		if (it && it->en) {
			focus_to(ID_DRV0 + i, false);
			return;
		}
		i += dir;
	}
}

// 窓のメッセージを配る前に、キーボードの操作を引き取る
static bool pre_translate(MSG *m)
{
	if (m->hwnd != g_hwnd && !IsChild(g_hwnd, m->hwnd))
		return false;
	const bool on_main = m->hwnd == g_hwnd;
	if (m->message == WM_KEYDOWN) {
		const bool ctrl = GetKeyState(VK_CONTROL) < 0;
		Item *it = find_item(g_focusId);
		switch (m->wParam) {
		case VK_TAB:
			g_kbd = true;
			move_focus(GetKeyState(VK_SHIFT) < 0 ? -1 : 1);
			return true;
		case VK_RETURN:
			g_kbd = true;
			if (on_main && it && (it->kind == K_BUTTON || it->kind == K_ICON))
				activate(it->id);
			else if (m->hwnd != g_edOut || !ctrl)
				activate(ID_START); // ダイアログの既定のボタンと同じ (起動が灰色なら何もしない)
			return true;
		case VK_SPACE:
			if (on_main && it && it->kind != K_EDIT) {
				g_kbd = true;
				activate(it->id);
				return true;
			}
			return false;
		case VK_LEFT:
		case VK_RIGHT:
			if (on_main && g_focusId >= ID_DRV0) {
				g_kbd = true;
				move_chip(m->wParam == VK_RIGHT ? 1 : -1);
				return true;
			}
			return false;
		case 'A':
			if (ctrl && !on_main) {
				SendMessageW(m->hwnd, EM_SETSEL, 0, -1);
				return true;
			}
			return false;
		}
		return false;
	}
	if (m->message == WM_SYSKEYDOWN) {
		if (m->wParam == VK_MENU) {
			if (!g_alt) {
				g_alt = true;
				InvalidateRect(g_hwnd, nullptr, FALSE);
			}
			return false;
		}
		int id = 0;
		switch (m->wParam) {
		case 'S': id = ID_START; break;
		case 'D': id = ID_SHUTDOWN; break;
		case 'K': id = ID_KILL; break;
		case 'L': id = ID_LOGS; break;
		}
		if (id) {
			g_alt = false;
			activate(id);
			return true;
		}
		return false;
	}
	if ((m->message == WM_SYSKEYUP || m->message == WM_KEYUP) && m->wParam == VK_MENU && g_alt) {
		g_alt = false;
		InvalidateRect(g_hwnd, nullptr, FALSE);
	}
	return false;
}

// ---- 状態を読み直す (1 秒ごとと、操作の後)。変わった時だけ描き直す ----
static DWORD state_sig()
{
	const DWORD now = GetTickCount();
	DWORD sig = (DWORD)g_st.own | (DWORD)g_st.running << 1 | (DWORD)g_st.launched << 2 | (DWORD)g_st.real_amfi << 3 |
		    (DWORD)g_st.real_sbx << 4 | (DWORD)(g_st.last_exit + 1) << 8 | (DWORD)g_st.n << 20;
	if (g_st.shutdown_t0)
		sig ^= 0x9e3779b9u * ((now - g_st.shutdown_t0) / 1000 + 1); // 秒を出している
	else if (g_st.own)
		sig ^= 0x85ebca6bu * ((now - g_st.t_start) / 60000 + 1); // 分を出している
	return sig;
}

static void refresh(bool force)
{
	static DWORD last_sig = 0xffffffffu;
	ydkc_poll();
	ydkc_state(&g_st);
	if (g_st.last_exit >= 0 && g_prevExit < 0)
		GetLocalTime(&g_exitAt);
	g_prevExit = g_st.last_exit;
	int dirty = 0;
	const wchar_t *log = ydkc_log(&dirty);
	if (dirty) {
		SetWindowTextW(g_edOut, log);
		int len = GetWindowTextLengthW(g_edOut);
		SendMessageW(g_edOut, EM_SETSEL, (WPARAM)len, (LPARAM)len);
		SendMessageW(g_edOut, EM_SCROLLCARET, 0, 0);
	}
	const DWORD sig = state_sig();
	if (!force && !dirty && sig == last_sig)
		return;
	last_sig = sig;
	update_enables();
	walk(false); // 灰色になったものと、ドライブの説明の行を配置に入れ直す
	InvalidateRect(g_hwnd, nullptr, FALSE);
}

static void read_build_info()
{
	static const wchar_t *files[3] = {L"xnu.dylib", L"ydkd-xnu.exe", L"ydkproc.exe"};
	wcscpy(g_build, L"ビルド ");
	for (int i = 0; i < 3; i++) {
		wchar_t p[MAX_PATH + 32], part[64];
		swprintf(p, sizeof p / sizeof p[0], L"%ls\\%ls", ydkc_play(), files[i]);
		WIN32_FILE_ATTRIBUTE_DATA fa;
		FILETIME lt;
		SYSTEMTIME st;
		if (GetFileAttributesExW(p, GetFileExInfoStandard, &fa) && FileTimeToLocalFileTime(&fa.ftLastWriteTime, &lt) &&
		    FileTimeToSystemTime(&lt, &st))
			swprintf(part, 64, L"%ls%ls %02u-%02u %02u:%02u", i ? L" · " : L" ", files[i], st.wMonth, st.wDay, st.wHour, st.wMinute);
		else
			swprintf(part, 64, L"%ls%ls (無い)", i ? L" · " : L" ", files[i]);
		wcscat(g_build, part);
	}
	const wchar_t *b = wcsrchr(ydkc_play(), L'\\');
	wcsncpy(g_playName, b ? b + 1 : ydkc_play(), 63);
}

// ---- 窓 ----
static void ensure_rt()
{
	if (g_rt)
		return;
	RECT r;
	GetClientRect(g_hwnd, &r);
	D2D1_RENDER_TARGET_PROPERTIES p = D2D1::RenderTargetProperties();
	p.dpiX = p.dpiY = (float)g_dpi;
	g_d2d->CreateHwndRenderTarget(p, D2D1::HwndRenderTargetProperties(g_hwnd, D2D1::SizeU(r.right, r.bottom)), &g_rt);
	if (!g_rt)
		return;
	g_rt->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_CLEARTYPE);
	g_rt->CreateSolidColorBrush(D2D1::ColorF(0, 0, 0), &g_br);
}

static int hit(LPARAM lp)
{
	const float x = GET_X_LPARAM(lp) * 96.f / g_dpi, y = GET_Y_LPARAM(lp) * 96.f / g_dpi;
	for (int i = g_nit - 1; i >= 0; i--)
		if (g_it[i].kind != K_EDIT && g_it[i].en && in(g_it[i].hit, x, y))
			return g_it[i].id;
	return 0;
}

static void set_hot(int id)
{
	const int pd = id >= ID_DRV0 && id < ID_DRV0 + MAXDRV ? id - ID_DRV0 : -1;
	if (id == g_hotId && pd == g_previewDrive)
		return;
	g_hotId = id;
	g_previewDrive = pd >= 0 ? pd : (g_focusId >= ID_DRV0 && g_mainFocused ? g_focusId - ID_DRV0 : -1);
	InvalidateRect(g_hwnd, nullptr, FALSE);
}

static LRESULT CALLBACK wndproc(HWND h, UINT m, WPARAM w, LPARAM l)
{
	switch (m) {
	case WM_CREATE:
		g_hwnd = h;
		create_edits();
		make_gdi();
		return 0;
	case WM_PAINT: {
		PAINTSTRUCT ps;
		BeginPaint(h, &ps);
		ensure_rt();
		if (g_rt) {
			g_rt->BeginDraw();
			walk(true);
			if (g_rt->EndDraw() == D2DERR_RECREATE_TARGET) {
				g_br->Release();
				g_br = nullptr;
				g_rt->Release();
				g_rt = nullptr;
				InvalidateRect(h, nullptr, FALSE);
			}
		}
		EndPaint(h, &ps);
		return 0;
	}
	case WM_SIZE:
		if (g_rt)
			g_rt->Resize(D2D1::SizeU(LOWORD(l), HIWORD(l)));
		walk(false);
		InvalidateRect(h, nullptr, FALSE);
		return 0;
	case WM_GETMINMAXINFO: {
		RECT r = {0, 0, px(kMinW), px(kMinH)};
		AdjustWindowRectExForDpi(&r, WS_OVERLAPPEDWINDOW, FALSE, 0, g_dpi);
		((MINMAXINFO *)l)->ptMinTrackSize = {r.right - r.left, r.bottom - r.top};
		return 0;
	}
	case WM_DPICHANGED: {
		// Per-Monitor V2: 示された矩形へ動かし、描く DPI と EDIT の文字を合わせる
		g_dpi = HIWORD(w);
		make_gdi();
		if (g_rt)
			g_rt->SetDpi((float)g_dpi, (float)g_dpi);
		const RECT *s = (const RECT *)l;
		SetWindowPos(h, nullptr, s->left, s->top, s->right - s->left, s->bottom - s->top, SWP_NOZORDER | SWP_NOACTIVATE);
		walk(false);
		InvalidateRect(h, nullptr, FALSE);
		return 0;
	}
	case WM_SETTINGCHANGE:
	case WM_SYSCOLORCHANGE:
	case WM_THEMECHANGED:
		pick_colors();
		make_gdi();
		InvalidateRect(h, nullptr, TRUE);
		break;
	case WM_CTLCOLOREDIT:
	case WM_CTLCOLORSTATIC: {
		// EDIT の色を窓の色に合わせる (読むだけの出力はカードの色、ほかは入力欄の色。灰色の欄は灰色の文字)
		HDC dc = (HDC)w;
		HWND e = (HWND)l;
		const bool out = e == g_edOut;
		SetTextColor(dc, cref(IsWindowEnabled(e) ? C->foreground : C->disabled_foreground));
		SetBkColor(dc, cref(out ? C->card : C->secondary));
		return (LRESULT)(out ? g_brCard : g_brField);
	}
	case WM_COMMAND:
		if (HIWORD(w) == EN_SETFOCUS) {
			g_focusId = LOWORD(w);
			InvalidateRect(h, nullptr, FALSE);
		} else if (HIWORD(w) == EN_KILLFOCUS) {
			InvalidateRect(h, nullptr, FALSE);
		} else if (HIWORD(w) == EN_CHANGE && LOWORD(w) == ID_SHARENAME) {
			GetWindowTextW(g_edShareName, g_cfg.share_name, 64); // 説明の行の /Volumes/<名前> を変える
			InvalidateRect(h, nullptr, FALSE);
		}
		return 0;
	case WM_SETFOCUS: {
		g_mainFocused = true;
		Item *it = find_item(g_focusId);
		if (it && it->kind == K_EDIT && it->ed)
			SetFocus(it->ed);
		set_hot(g_hotId);
		InvalidateRect(h, nullptr, FALSE);
		return 0;
	}
	case WM_KILLFOCUS:
		g_mainFocused = false;
		g_alt = false;
		set_hot(g_hotId);
		InvalidateRect(h, nullptr, FALSE);
		return 0;
	case WM_MOUSEMOVE: {
		TRACKMOUSEEVENT t = {sizeof t, TME_LEAVE, h, 0};
		TrackMouseEvent(&t);
		set_hot(hit(l));
		return 0;
	}
	case WM_MOUSELEAVE:
		set_hot(0);
		return 0;
	case WM_LBUTTONDOWN: {
		int id = hit(l);
		g_kbd = false;
		// 本物のクリックでは窓はもう前面にある。前面でない時 (送られたメッセージ) は focus を動かさない
		const bool active = GetActiveWindow() == h;
		if (id) {
			g_pressedId = id;
			g_focusId = id;
			if (active) {
				SetFocus(h);
				SetCapture(h);
			}
		} else if (active) {
			SetFocus(h);
		}
		InvalidateRect(h, nullptr, FALSE);
		return 0;
	}
	case WM_LBUTTONUP: {
		int id = hit(l), pressed = g_pressedId;
		g_pressedId = 0;
		if (GetCapture() == h)
			ReleaseCapture();
		if (id && id == pressed)
			activate(id);
		InvalidateRect(h, nullptr, FALSE);
		return 0;
	}
	case WM_TIMER:
		refresh(false);
		return 0;
	case WM_CLOSE:
		save_cfg();
		ydkc_state(&g_st);
		if (g_st.own &&
		    MessageBoxW(h,
				L"ゲストは動き続けますが、ランチャーを閉じると、macOS が再起動したとき (終了コード 12) に起動し直せず、"
				L"終わったときの記録も残りません。閉じますか?",
				L"yadokari-xnu", MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2) != IDYES)
			return 0;
		DestroyWindow(h);
		return 0;
	case WM_DESTROY:
		KillTimer(h, 1);
		PostQuitMessage(0);
		return 0;
	case WM_ERASEBKGND:
		return 1;
	}
	return DefWindowProcW(h, m, w, l);
}

static bool is_command(const wchar_t *a)
{
	static const wchar_t *cmds[] = {L"--print-args", L"start", L"stop", L"status", L"--help", L"-h", L"/?"};
	for (const wchar_t *c : cmds)
		if (!wcscmp(a, c))
			return true;
	return false;
}

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR, int show)
{
	int argc = 0;
	wchar_t **argv = CommandLineToArgvW(GetCommandLineW(), &argc);
	// 画面だけの引数を抜く (--ini はコマンドにも効く)
	const wchar_t *ini = nullptr;
	int theme = -1; // -1: launcher.ini の theme、0: 明るい、1: 暗い
	bool noactivate = false;
	wchar_t **rest = (wchar_t **)calloc((size_t)argc + 1, sizeof *rest);
	int nrest = 0;
	for (int i = 0; i < argc; i++) {
		if (i > 0 && !wcscmp(argv[i], L"--ini") && i + 1 < argc)
			ini = argv[++i];
		else if (i > 0 && !wcscmp(argv[i], L"--dark"))
			theme = 1;
		else if (i > 0 && !wcscmp(argv[i], L"--light"))
			theme = 0;
		else if (i > 0 && !wcscmp(argv[i], L"--noactivate"))
			noactivate = true;
		else
			rest[nrest++] = argv[i];
	}
	if (!ydkc_init(ini))
		return ydkc_no_root(nrest > 1 && is_command(rest[1]));
	if (nrest > 1 && is_command(rest[1]))
		return ydkc_run_cli(nrest, rest);

	// 設定: launcher.ini (--defaults なら既定) の上に、ほかの引数を重ねる
	bool defaults = false;
	for (int i = 1; i < nrest; i++)
		if (!wcscmp(rest[i], L"--defaults"))
			defaults = true;
	if (defaults)
		ydkc_cfg_defaults(&g_cfg);
	else
		ydkc_cfg_load(&g_cfg);
	if (nrest > 1) {
		wchar_t err[512];
		if (ydkc_parse_opts(nrest, rest, 1, &g_cfg, err, 512) < 0) {
			MessageBoxW(nullptr, err, L"yadokari-xnu", MB_OK | MB_ICONERROR);
			return 2;
		}
	}
	if (theme < 0) {
		wchar_t t[16];
		GetPrivateProfileStringW(L"launcher", L"theme", L"light", t, 16, ydkc_ini());
		theme = !_wcsicmp(t, L"dark");
	}
	g_dark = theme == 1;
	pick_colors();
	read_build_info();
	g_haveLast = ydkc_last_run(&g_lastWhen, &g_lastCode) != 0;

	CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
	D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, &g_d2d);
	DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory), (IUnknown **)&g_dw);
	g_fBody = mkfmt(L"Segoe UI Variable Text", 14, 20, DWRITE_FONT_WEIGHT_REGULAR);
	g_fStrong = mkfmt(L"Segoe UI Variable Text", 14, 20, DWRITE_FONT_WEIGHT_SEMI_BOLD);
	g_fCaption = mkfmt(L"Segoe UI Variable Small", 12, 16, DWRITE_FONT_WEIGHT_REGULAR);
	g_fSubtitle = mkfmt(L"Segoe UI Variable Display", 20, 28, DWRITE_FONT_WEIGHT_SEMI_BOLD);
	g_fIcon = mkfmt(L"Segoe Fluent Icons", 12, 16, DWRITE_FONT_WEIGHT_REGULAR);
	g_fIcon16 = mkfmt(L"Segoe Fluent Icons", 16, 20, DWRITE_FONT_WEIGHT_REGULAR);
	if (!g_d2d || !g_dw || !g_fBody) {
		MessageBoxW(nullptr, L"Direct2D か DirectWrite を使えません。", L"yadokari-xnu", MB_OK | MB_ICONERROR);
		return 1;
	}

	WNDCLASSEXW wc = {sizeof wc};
	wc.lpfnWndProc = wndproc;
	wc.hInstance = inst;
	wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
	wc.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
	wc.lpszClassName = L"YdkLauncher2";
	RegisterClassExW(&wc);
	g_dpi = GetDpiForSystem();
	RECT r = {0, 0, px(kWinW), px(kWinH)};
	AdjustWindowRectExForDpi(&r, WS_OVERLAPPEDWINDOW, FALSE, 0, g_dpi);
	HWND h = CreateWindowExW(0, wc.lpszClassName, L"yadokari-xnu", WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN, CW_USEDEFAULT, CW_USEDEFAULT,
				 r.right - r.left, r.bottom - r.top, nullptr, nullptr, inst, nullptr);
	if (!h)
		return 1;
	// 窓が開いた先のモニターの DPI に合わせ直す (CreateWindow は既定のモニターの DPI で作る)
	const UINT dpi = GetDpiForWindow(h);
	if (dpi != g_dpi) {
		g_dpi = dpi;
		make_gdi();
		RECT r2 = {0, 0, px(kWinW), px(kWinH)};
		AdjustWindowRectExForDpi(&r2, WS_OVERLAPPEDWINDOW, FALSE, 0, g_dpi);
		SetWindowPos(h, nullptr, 0, 0, r2.right - r2.left, r2.bottom - r2.top, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
	}
	BOOL dark = g_dark;
	DwmSetWindowAttribute(h, 20 /* DWMWA_USE_IMMERSIVE_DARK_MODE */, &dark, sizeof dark);
	DWORD corner = 2 /* DWMWCP_ROUND */;
	DwmSetWindowAttribute(h, 33 /* DWMWA_WINDOW_CORNER_PREFERENCE */, &corner, sizeof corner);
	sync_to_edits();
	refresh(true);
	if (!find_item(ID_START) || !find_item(ID_START)->en)
		g_focusId = ID_LOGS;
	SetTimer(h, 1, 2000, nullptr); // 状態を見る間隔 (ydkd-xnu を探すのにプロセスの一覧を取る。ゲストの ydkproc が多いと重い)
	if (noactivate) {
		// 確かめ用: focus を取らずに出し、ほかの窓の後ろに置く (PrintWindow で撮る)
		ShowWindow(h, SW_SHOWNOACTIVATE);
		SetWindowPos(h, HWND_BOTTOM, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
	} else {
		ShowWindow(h, show);
		focus_to(g_focusId, false);
	}
	MSG msg;
	while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
		if (pre_translate(&msg))
			continue;
		TranslateMessage(&msg);
		DispatchMessageW(&msg);
	}
	CoUninitialize();
	return 0;
}
