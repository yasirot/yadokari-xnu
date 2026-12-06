// SPDX-License-Identifier: MIT
// yadokari-xnu ランチャーのモック。Win32 + Direct2D / DirectWrite で描く。
// 見た目を決めるためのもので、ボタンや設定は動かない。表示している値は 12-06 の launcher.ini と記録をもとにした見本。
// 色、文字の大きさ、角丸、基本の余白は design/tokens.h (tokens.json から生成) を使う。部品の幅などはまだこのファイルの定数。
//
//   launcher-mock.exe [--dark] [--running]
//     --dark     暗いテーマで描く (システムのテーマはまだ読まない。ハイコントラストだけはシステムに従う)
//     --running  起動中の画面。AMFI をオフにして起動した例として警告も出す
//     --png <path> [--dpi <n>]  窓を出さずに PNG に描いて終わる (既定 144 dpi。使っている窓の邪魔をしない確かめ用)
//
// ビルド (MSYS2):
//   /opt/bin/x86_64-w64-mingw32-g++ -std=c++17 -O2 -municode -mwindows -D_WIN32_WINNT=0x0A00 -DWINVER=0x0A00
//     -o build/launcher-mock.exe src/launcher/mock/launcher_mock.cpp -ld2d1 -ldwrite -ldwmapi -lwindowscodecs -lole32 -luuid -lgdi32 -luser32
// tokens.json を変えたら、スキルの scripts/tokens.py で check を通してから emit --lang cpp で tokens.h を作り直す。
#include <windows.h>
#include <dwmapi.h>
#include <d2d1.h>
#include <dwrite.h>
#include <wincodec.h>
#include <cwchar>
#include "../design/tokens.h"

using namespace tokens;

static ID2D1Factory *g_d2d;
static IDWriteFactory *g_dw;
static ID2D1HwndRenderTarget *g_hrt; // 窓に描く時
static ID2D1RenderTarget *g_rt;      // 描く先 (窓か PNG)
static ID2D1SolidColorBrush *g_br;
static IDWriteTextFormat *g_fBody, *g_fStrong, *g_fCaption, *g_fSubtitle, *g_fMono, *g_fIcon, *g_fIcon16;
static bool g_dark, g_running;
static Colors g_hc;
static const Colors *C;

// 配置の定数 (epx)。決まったら tokens.json に移す
static const float kWinW = 960, kWinH = 720;
static const float kHeaderH = 64;
static const float kSettingsH = 404; // 設定の 2 枚のカードの高さ
static const float kRowH = 32;       // 1 行の設定
static const float kRow2H = 44;      // 名前と説明の 2 行の設定
static const float kSecH = 28;       // 節の見出し
static const float kCapH = 16;       // 部品の下の説明
static const float kCtlH = 28;       // 行の中の入力欄とボタン
static const float kLabelW = 72;     // 入力欄の前の名前
static const float kBrowseW = 72;
static const float kToggleW = 40, kToggleH = 20;
static const float kCheck = 18;
static const float kLogLine = 20;

static const wchar_t kIconCheck[] = L"\uE73E", kIconCopy[] = L"\uE8C8", kIconWarning[] = L"\uE7BA";

static const wchar_t *const kLogStopped[] = {
	L"10:53:17  起動しました (CPU 12、メモリ 16384 MB、GPU 使用、Fast mode)",
	L"10:53:19  書き換えの表を読み込みました (2007 ファイル、15.5 MB)",
	L"10:53:41  Safari を取り込みました (62 ms)",
	L"10:55:02  ydkproc を 1490 回作成しました (平均 27.9 ms)",
	L"10:55:03  macOS が電源を切りました (終了コード 11)",
	L"10:55:03  停止しました",
};
static const wchar_t *const kLogRunning[] = {
	L"11:20:04  起動しました (CPU 12、メモリ 16384 MB、GPU 使用、Fast mode、AMFI オフ)",
	L"11:20:06  書き換えの表を読み込みました (2007 ファイル、15.5 MB)",
	L"11:21:15  Xcode を取り込みました (1.2 秒)",
	L"11:26:40  Safari を取り込みました (58 ms)",
	L"11:33:52  ydkproc を 812 回作成しました (平均 28.4 ms)",
};

static D2D1_COLOR_F col(const Rgba &c) { return D2D1::ColorF(c.r, c.g, c.b, c.a); }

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

static void fill_rr(float x, float y, float w, float h, float r, const Rgba &c)
{
	g_br->SetColor(col(c));
	g_rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(x, y, x + w, y + h), r, r), g_br);
}

static void stroke_rr(float x, float y, float w, float h, float r, const Rgba &c, float t = 1)
{
	g_br->SetColor(col(c));
	g_rt->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(x + t / 2, y + t / 2, x + w - t / 2, y + h - t / 2), r, r), g_br, t);
}

static void hline(float x0, float x1, float y, const Rgba &c)
{
	g_br->SetColor(col(c));
	g_rt->DrawLine(D2D1::Point2F(x0, y), D2D1::Point2F(x1, y), g_br, 1);
}

static void dot(float cx, float cy, float r, const Rgba &c)
{
	g_br->SetColor(col(c));
	g_rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), r, r), g_br);
}

static void text(const wchar_t *s, IDWriteTextFormat *f, float x, float y, float w, float h, const Rgba &c,
		 DWRITE_TEXT_ALIGNMENT a = DWRITE_TEXT_ALIGNMENT_LEADING)
{
	f->SetTextAlignment(a);
	g_br->SetColor(col(c));
	g_rt->DrawText(s, (UINT32)wcslen(s), f, D2D1::RectF(x, y, x + w, y + h), g_br, D2D1_DRAW_TEXT_OPTIONS_CLIP);
}

enum Btn { BtnPrimary, BtnStandard, BtnDisabled };

static void focus_ring(float x, float y, float w, float h, float r)
{
	stroke_rr(x - 3, y - 3, w + 6, h + 6, r + 2, C->ring, 2);
	stroke_rr(x - 1, y - 1, w + 2, h + 2, r + 1, C->ring_inner, 1);
}

static void button(const wchar_t *s, float x, float y, float w, float h, Btn k, bool focus = false)
{
	const float r = dim::button_radius;
	if (k == BtnPrimary) {
		fill_rr(x, y, w, h, r, C->primary);
		text(s, g_fBody, x, y, w, h, C->on_primary, DWRITE_TEXT_ALIGNMENT_CENTER);
	} else {
		fill_rr(x, y, w, h, r, C->secondary);
		stroke_rr(x, y, w, h, r, C->divider);
		text(s, g_fBody, x, y, w, h, k == BtnDisabled ? C->disabled_foreground : C->on_secondary, DWRITE_TEXT_ALIGNMENT_CENTER);
	}
	if (focus)
		focus_ring(x, y, w, h, r);
}

// 右端から左へボタンを並べ、次のボタンの右端を返す
static float button_from_right(const wchar_t *s, float right, float y, float w, Btn k, bool focus = false)
{
	button(s, right - w, y, w, dim::button_height, k, focus);
	return right - w - dim::button_gap;
}

static void toggle(float x, float cy, bool on, bool enabled)
{
	const float y = cy - kToggleH / 2, r = kToggleH / 2;
	if (on) {
		fill_rr(x, y, kToggleW, kToggleH, r, enabled ? C->accent : C->disabled_foreground);
		dot(x + kToggleW - r, cy, 6, C->on_accent);
	} else {
		const Rgba &c = enabled ? C->control_border : C->disabled_foreground;
		stroke_rr(x, y, kToggleW, kToggleH, r, c);
		dot(x + r, cy, 5, c);
	}
}

static void field(const wchar_t *s, float x, float cy, float w)
{
	const float y = cy - kCtlH / 2;
	fill_rr(x, y, w, kCtlH, dim::input_radius, C->secondary);
	stroke_rr(x, y, w, kCtlH, dim::input_radius, C->divider);
	hline(x + dim::input_radius, x + w - dim::input_radius, y + kCtlH - 0.5f, C->control_border);
	text(s, g_fBody, x + dim::input_padding_x, y, w - 2 * dim::input_padding_x, kCtlH, C->foreground);
}

static void checkbox(float x, float cy, bool on, const wchar_t *label)
{
	const float y = cy - kCheck / 2;
	if (on) {
		fill_rr(x, y, kCheck, kCheck, dim::radius_control, C->accent);
		text(kIconCheck, g_fIcon, x, y, kCheck, kCheck, C->on_accent, DWRITE_TEXT_ALIGNMENT_CENTER);
	} else {
		stroke_rr(x, y, kCheck, kCheck, dim::radius_control, C->control_border);
	}
	text(label, g_fBody, x + kCheck + dim::space_8, cy - 10, 200, 20, C->foreground);
}

static float chip(const wchar_t *s, float x, float cy, float w)
{
	const float h = dim::control_height_compact;
	fill_rr(x, cy - h / 2, w, h, dim::radius_control, C->selection);
	text(s, g_fCaption, x, cy - h / 2, w, h, C->on_selection, DWRITE_TEXT_ALIGNMENT_CENTER);
	return x + w + dim::toolbar_gap;
}

static void card(float x, float y, float w, float h)
{
	fill_rr(x, y, w, h, dim::radius_overlay, C->card);
	stroke_rr(x, y, w, h, dim::radius_overlay, C->divider);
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
	text(name, g_fStrong, p.x, p.y + 4, p.w, kSecH - 4, C->foreground);
	p.y += kSecH;
}

// 名前 (と説明) を描き、右の部品を置く縦の中心を返す
static float label(const Pane &p, const wchar_t *name, const wchar_t *desc, bool enabled)
{
	const float w = p.w - kToggleW - dim::space_16;
	const Rgba &fg = enabled ? C->foreground : C->disabled_foreground;
	if (!desc) {
		text(name, g_fBody, p.x, p.y, w, kRowH, fg);
		return p.y + kRowH / 2;
	}
	text(name, g_fBody, p.x, p.y + 4, w, 20, fg);
	text(desc, g_fCaption, p.x, p.y + 24, w, kCapH, enabled ? C->muted_foreground : C->disabled_foreground);
	return p.y + kRow2H / 2;
}

static void toggle_row(Pane &p, const wchar_t *name, const wchar_t *desc, bool on, bool enabled = true)
{
	const float cy = label(p, name, desc, enabled);
	toggle(p.x + p.w - kToggleW, cy, on, enabled);
	p.y += desc ? kRow2H : kRowH;
}

// 名前、入力欄、参照ボタンの 1 行
static void path_row(Pane &p, float x, const wchar_t *name, const wchar_t *path)
{
	const float cy = p.y + kRowH / 2, right = p.x + p.w, fx = x + kLabelW;
	text(name, g_fBody, x, p.y, kLabelW, kRowH, C->foreground);
	field(path, fx, cy, right - kBrowseW - dim::button_gap - fx);
	button(L"参照…", right - kBrowseW, cy - kCtlH / 2, kBrowseW, kCtlH, BtnStandard);
	p.y += kRowH;
}

static void draw_header(float W)
{
	const float P = dim::space_16;
	text(L"yadokari-xnu", g_fSubtitle, P, 8, 300, 28, C->foreground);
	if (g_running) {
		dot(P + 4, 46, 4, C->success);
		text(L"実行中 · 11:20 に起動 (14 分経過)", g_fCaption, P + 14, 38, 480, 16, C->muted_foreground);
	} else {
		dot(P + 4, 46, 4, C->muted_foreground);
		text(L"停止中 · 前回は 12-06 10:55 に正常終了 (終了コード 11)", g_fCaption, P + 14, 38, 480, 16, C->muted_foreground);
	}
	const float by = (kHeaderH - dim::button_height) / 2;
	float bx = W - P;
	bx = button_from_right(L"ログを開く", bx, by, 104, BtnStandard);
	bx = button_from_right(L"強制終了", bx, by, 96, g_running ? BtnStandard : BtnDisabled);
	bx = button_from_right(L"システム終了", bx, by, 120, g_running ? BtnStandard : BtnDisabled, g_running);
	button_from_right(L"起動", bx, by, 96, g_running ? BtnDisabled : BtnPrimary, !g_running);
	hline(0, W, kHeaderH - 0.5f, C->divider);
}

static void draw_launch_card(float x, float y, float w)
{
	card(x, y, w, kSettingsH);
	Pane p{x + dim::space_16, w - 2 * dim::space_16, y + dim::space_8, true};

	section(p, L"起動");
	path_row(p, p.x, L"イメージ", L"D:\\yadokari-xnu-data\\target.img");
	text(L"空欄なら download\\macos-image.txt のイメージを使う", g_fCaption, p.x + kLabelW, p.y, p.w - kLabelW, kCapH,
	     C->muted_foreground);
	p.y += kCapH;
	toggle_row(p, L"Fast mode", L"速くするための設定をまとめて有効にする (推奨)", true);
	toggle_row(p, L"GPU を使用する", nullptr, true);
	toggle_row(p, L"自動で起動し直す", L"macOS で再起動を選んだとき", true);

	section(p, L"正規の kext");
	toggle_row(p, L"AMFI", L"コード署名を検証する", !g_running);
	toggle_row(p, L"Sandbox と Quarantine", L"AMFI が有効なときだけ使える", true, !g_running);

	section(p, L"リソース");
	{
		const float cy = p.y + kRowH / 2, mx = p.x + 48 + 104 + dim::space_24;
		text(L"CPU", g_fBody, p.x, p.y, 48, kRowH, C->foreground);
		field(L"自動 (12)", p.x + 48, cy, 104);
		text(L"メモリ", g_fBody, mx, p.y, 56, kRowH, C->foreground);
		field(L"16384 MB", mx + 56, cy, 120);
		p.y += kRowH;
		text(L"メモリの既定値はホストの物理メモリで変わる (95 GB なら 16384 MB)", g_fCaption, p.x, p.y, p.w, kCapH,
		     C->muted_foreground);
	}
}

static void draw_share_card(float x, float y, float w)
{
	card(x, y, w, kSettingsH);
	Pane p{x + dim::space_16, w - 2 * dim::space_16, y + dim::space_8, true};
	const float ix = p.x + dim::space_16; // 字下げした行

	section(p, L"共有");
	toggle_row(p, L"クリップボードを共有する", nullptr, true);
	toggle_row(p, L"共有フォルダー", L"macOS では /Volumes/SBX に表示される", true);
	path_row(p, ix, L"フォルダー", L"D:\\share");
	{
		const float cy = p.y + kRowH / 2, fx = ix + kLabelW;
		text(L"名前", g_fBody, ix, p.y, kLabelW, kRowH, C->foreground);
		field(L"SBX", fx, cy, 80);
		checkbox(fx + 80 + dim::space_16, cy, true, L"書き込みを許可する");
		p.y += kRowH;
	}
	toggle_row(p, L"ドライブを公開する", L"公開したドライブは macOS のどのプログラムからも読める", true);
	{
		const float cy = p.y + kRowH / 2;
		float cx = ix;
		cx = chip(L"D: 読み書き", cx, cy, 84);
		cx = chip(L"G: 読み書き", cx, cy, 84);
		cx = chip(L"I: 読み書き", cx, cy, 84);
		text(L"非公開: C, E, F, H, R", g_fCaption, cx + dim::space_8, p.y, p.x + p.w - cx - dim::space_8, kRowH,
		     C->muted_foreground);
		p.y += kRowH;
	}
	toggle_row(p, L"ネットワークボリュームとして接続する", L"Finder のサイドバーには表示されない", false);

	section(p, L"記録");
	toggle_row(p, L"パフォーマンスを記録する", L"プロセスごとのフォルト数とトラップ時間をログに残す", true);
}

static void draw_output(float x, float y, float w, float h)
{
	card(x, y, w, h);
	const float ix = x + dim::space_16, iw = w - 2 * dim::space_16;
	float ty = y + dim::space_8;
	text(L"出力", g_fStrong, ix, ty, 200, 24, C->foreground);
	text(kIconCopy, g_fIcon16, x + w - dim::space_16 - 20, ty, 20, 24, C->muted_foreground, DWRITE_TEXT_ALIGNMENT_CENTER);
	ty += kSecH;
	if (g_running) {
		// 正規の部品を切って起動した時は、見落とさない所に出す
		fill_rr(ix, ty, iw, kRowH, dim::radius_control, C->muted);
		text(kIconWarning, g_fIcon16, ix + dim::space_8, ty, 16, kRowH, C->warning, DWRITE_TEXT_ALIGNMENT_CENTER);
		text(L"AMFI をオフにして起動しています。コード署名は検証されません。", g_fBody, ix + 32, ty, iw - 40, kRowH,
		     C->foreground);
		ty += kRowH + dim::space_8;
	}
	const wchar_t *const *lines = g_running ? kLogRunning : kLogStopped;
	const int n = g_running ? (int)(sizeof kLogRunning / sizeof *kLogRunning) : (int)(sizeof kLogStopped / sizeof *kLogStopped);
	const int fit = (int)((y + h - dim::space_8 - ty) / kLogLine);
	const int first = n > fit ? n - fit : 0; // 入りきらなければ新しい行を残す
	g_rt->PushAxisAlignedClip(D2D1::RectF(x + 1, ty, x + w - 1, y + h - 1), D2D1_ANTIALIAS_MODE_ALIASED);
	for (int i = first; i < n; i++)
		text(lines[i], g_fMono, ix, ty + (i - first) * kLogLine, iw, kLogLine, i == n - 1 ? C->foreground : C->muted_foreground);
	g_rt->PopAxisAlignedClip();
}

static void draw()
{
	const D2D1_SIZE_F sz = g_rt->GetSize();
	const float W = sz.width, H = sz.height, P = dim::space_16;
	g_rt->BeginDraw();
	g_rt->Clear(col(C->background));

	draw_header(W);
	const float top = kHeaderH + P, colw = (W - 3 * P) / 2;
	draw_launch_card(P, top, colw);
	draw_share_card(2 * P + colw, top, colw);
	const float oy = top + kSettingsH + P, oh = H - dim::statusbar_height - P - oy;
	if (oh > 3 * kLogLine)
		draw_output(P, oy, W - 2 * P, oh);

	const float sy = H - dim::statusbar_height;
	hline(0, W, sy + 0.5f, C->divider);
	text(L"ビルド  xnu.dylib 12-06 10:41 · ydkd-xnu 12-06 10:33 · ydkproc 12-05 20:50", g_fCaption, dim::statusbar_padding_x, sy,
	     W * 0.75f, dim::statusbar_height, C->muted_foreground);
	text(L"play-s3", g_fCaption, W * 0.75f, sy, W * 0.25f - dim::statusbar_padding_x, dim::statusbar_height, C->muted_foreground,
	     DWRITE_TEXT_ALIGNMENT_TRAILING);

	if (g_rt->EndDraw() == D2DERR_RECREATE_TARGET && g_hrt) {
		g_br->Release();
		g_br = nullptr;
		g_hrt->Release();
		g_hrt = nullptr;
		g_rt = nullptr;
	}
}

static void ensure_rt(HWND h)
{
	if (g_rt)
		return;
	RECT rc;
	GetClientRect(h, &rc);
	const UINT dpi = GetDpiForWindow(h);
	D2D1_RENDER_TARGET_PROPERTIES p = D2D1::RenderTargetProperties();
	p.dpiX = p.dpiY = (float)dpi;
	g_d2d->CreateHwndRenderTarget(p, D2D1::HwndRenderTargetProperties(h, D2D1::SizeU(rc.right, rc.bottom)), &g_hrt);
	if (!g_hrt)
		return;
	g_rt = g_hrt;
	g_rt->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_CLEARTYPE);
	g_rt->CreateSolidColorBrush(D2D1::ColorF(0, 0, 0), &g_br);
}

// 窓と同じ draw() を WIC のビットマップに描いて PNG に書く。窓のタイトルバーは入らない
static int render_png(const wchar_t *path, float dpi)
{
	IWICImagingFactory *wic = nullptr;
	IWICBitmap *bmp = nullptr;
	IWICStream *st = nullptr;
	IWICBitmapEncoder *enc = nullptr;
	IWICBitmapFrameEncode *fr = nullptr;
	HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
	if (SUCCEEDED(hr))
		hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic));
	if (SUCCEEDED(hr))
		hr = wic->CreateBitmap(ToPx(kWinW, (UINT)dpi), ToPx(kWinH, (UINT)dpi), GUID_WICPixelFormat32bppPBGRA, WICBitmapCacheOnLoad, &bmp);
	if (SUCCEEDED(hr)) {
		D2D1_RENDER_TARGET_PROPERTIES p = D2D1::RenderTargetProperties(
			D2D1_RENDER_TARGET_TYPE_DEFAULT, D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), dpi, dpi);
		hr = g_d2d->CreateWicBitmapRenderTarget(bmp, p, &g_rt);
	}
	if (SUCCEEDED(hr)) {
		g_rt->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE); // WIC のビットマップには ClearType を使えない
		hr = g_rt->CreateSolidColorBrush(D2D1::ColorF(0, 0, 0), &g_br);
	}
	if (SUCCEEDED(hr)) {
		draw();
		hr = wic->CreateStream(&st);
	}
	if (SUCCEEDED(hr))
		hr = st->InitializeFromFilename(path, GENERIC_WRITE);
	if (SUCCEEDED(hr))
		hr = wic->CreateEncoder(GUID_ContainerFormatPng, nullptr, &enc);
	if (SUCCEEDED(hr))
		hr = enc->Initialize(st, WICBitmapEncoderNoCache);
	if (SUCCEEDED(hr))
		hr = enc->CreateNewFrame(&fr, nullptr);
	if (SUCCEEDED(hr))
		hr = fr->Initialize(nullptr);
	if (SUCCEEDED(hr))
		hr = fr->WriteSource(bmp, nullptr);
	if (SUCCEEDED(hr))
		hr = fr->Commit();
	if (SUCCEEDED(hr))
		hr = enc->Commit();
	return SUCCEEDED(hr) ? 0 : 1;
}

static LRESULT CALLBACK wndproc(HWND h, UINT m, WPARAM w, LPARAM l)
{
	switch (m) {
	case WM_PAINT: {
		PAINTSTRUCT ps;
		BeginPaint(h, &ps);
		ensure_rt(h);
		if (g_rt)
			draw();
		EndPaint(h, &ps);
		return 0;
	}
	case WM_SIZE:
		if (g_hrt)
			g_hrt->Resize(D2D1::SizeU(LOWORD(l), HIWORD(l)));
		InvalidateRect(h, nullptr, FALSE);
		return 0;
	case WM_DPICHANGED: {
		// Per-Monitor V2: 示された矩形へ動かし、描く DPI を合わせる
		const RECT *s = (const RECT *)l;
		SetWindowPos(h, nullptr, s->left, s->top, s->right - s->left, s->bottom - s->top, SWP_NOZORDER | SWP_NOACTIVATE);
		if (g_rt)
			g_rt->SetDpi((float)HIWORD(w), (float)HIWORD(w));
		InvalidateRect(h, nullptr, FALSE);
		return 0;
	}
	case WM_SETTINGCHANGE:
	case WM_SYSCOLORCHANGE:
		pick_colors();
		InvalidateRect(h, nullptr, FALSE);
		break;
	case WM_ERASEBKGND:
		return 1;
	case WM_DESTROY:
		PostQuitMessage(0);
		return 0;
	}
	return DefWindowProcW(h, m, w, l);
}

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR cmd, int show)
{
	SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
	g_dark = cmd && wcsstr(cmd, L"--dark");
	g_running = cmd && wcsstr(cmd, L"--running");
	pick_colors();
	D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, &g_d2d);
	DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory), (IUnknown **)&g_dw);
	g_fBody = mkfmt(L"Segoe UI Variable Text", 14, 20, DWRITE_FONT_WEIGHT_REGULAR);
	g_fStrong = mkfmt(L"Segoe UI Variable Text", 14, 20, DWRITE_FONT_WEIGHT_SEMI_BOLD);
	g_fCaption = mkfmt(L"Segoe UI Variable Small", 12, 16, DWRITE_FONT_WEIGHT_REGULAR);
	g_fSubtitle = mkfmt(L"Segoe UI Variable Display", 20, 28, DWRITE_FONT_WEIGHT_SEMI_BOLD);
	g_fMono = mkfmt(L"Cascadia Mono", 12, 20, DWRITE_FONT_WEIGHT_REGULAR);
	g_fIcon = mkfmt(L"Segoe Fluent Icons", 12, 16, DWRITE_FONT_WEIGHT_REGULAR);
	g_fIcon16 = mkfmt(L"Segoe Fluent Icons", 16, 20, DWRITE_FONT_WEIGHT_REGULAR);

	if (const wchar_t *png = cmd ? wcsstr(cmd, L"--png ") : nullptr) {
		wchar_t path[MAX_PATH] = {};
		swscanf(png + 6, L" %259ls", path);
		const wchar_t *d = wcsstr(cmd, L"--dpi ");
		return render_png(path, d ? (float)_wtoi(d + 6) : 144.f);
	}

	WNDCLASSEXW wc = {sizeof wc};
	wc.lpfnWndProc = wndproc;
	wc.hInstance = inst;
	wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
	wc.lpszClassName = L"YdkLauncherMock";
	RegisterClassExW(&wc);
	const UINT dpi = GetDpiForSystem();
	RECT rc = {0, 0, ToPx(kWinW, dpi), ToPx(kWinH, dpi)};
	AdjustWindowRectExForDpi(&rc, WS_OVERLAPPEDWINDOW, FALSE, 0, dpi);
	HWND h = CreateWindowExW(0, wc.lpszClassName, L"yadokari-xnu (モック)", WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT,
				 rc.right - rc.left, rc.bottom - rc.top, nullptr, nullptr, inst, nullptr);
	BOOL dark = g_dark;
	DwmSetWindowAttribute(h, 20 /* DWMWA_USE_IMMERSIVE_DARK_MODE */, &dark, sizeof dark);
	DWORD corner = 2 /* DWMWCP_ROUND */;
	DwmSetWindowAttribute(h, 33 /* DWMWA_WINDOW_CORNER_PREFERENCE */, &corner, sizeof corner);
	ShowWindow(h, show);
	MSG msg;
	while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
		TranslateMessage(&msg);
		DispatchMessageW(&msg);
	}
	return 0;
}
