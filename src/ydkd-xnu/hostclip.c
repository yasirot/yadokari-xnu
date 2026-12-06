/*
 * SPDX-License-Identifier: MIT
 *
 * ydkd-xnu: クリップボード (--clipboard。host ops 版 33 の clip_call。arch 層は src/xnu-arch/clip_ydk.c、ゲストの agent は
 * tools/guest/ydkclip)。文字だけ (CF_UNICODETEXT)。
 * - 見張りのスレッドが、メッセージだけの窓 (HWND_MESSAGE) で AddClipboardFormatListener し、Windows の側で中身が変わるたびに
 *   UTF-8 (改行は LF) にして控えに置き、番号 (seq) を増やす。自分で置いた時 (クリップボードの持ち主が自分の窓) は増やさない
 *   (ゲストが置いた文字がゲストへ返って、行ったり来たりしないように)
 * - ゲストからの get は控えを写すだけ、set は控えを置いて見張りのスレッドに頼むだけ (待たない。vCPU のスレッドが
 *   OpenClipboard で止まると、その CPU の timer が配られない)
 * - 大きさは HOSTCLIP_MAX (1 MiB、UTF-8 で) まで。超えたものは渡さない
 * - 中身は記録に出さない (パスワードなどをコピーすることがある)。出すのは長さだけ
 */
#include <windows.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "hostclip.h"

#define HOSTCLIP_MAX (1024 * 1024)
#define WM_HOSTCLIP_SET (WM_APP + 1)

static int enabled;
static SRWLOCK lock = SRWLOCK_INIT;
static char *cache;      /* ホストの今の文字 (UTF-8、改行は LF、0 で終わる)。lock の下 */
static size_t cache_len; /* 0 を含まない */
static volatile LONG64 seq;
static char *pending; /* ゲストから置くように頼まれた文字 (lock の下)。見張りのスレッドが取る */
static size_t pending_len;
static volatile HWND win;
static volatile LONG n_in, n_out;

void hostclip_enable(void)
{
	enabled = 1;
}

int hostclip_enabled(void)
{
	return enabled;
}

/* 開けるまで少し待つ (ほかのアプリが開いている間は開けない)。見張りのスレッドだけが呼ぶ */
static int open_clip(HWND w)
{
	for (int i = 0; i < 20; i++) {
		if (OpenClipboard(w))
			return 1;
		Sleep(10);
	}
	return 0;
}

/* Windows のクリップボードの文字を控えに置く。bump が 1 なら番号を増やす */
static void read_clip(HWND w, int bump)
{
	if (!IsClipboardFormatAvailable(CF_UNICODETEXT) || !open_clip(w))
		return;
	char *u8 = NULL;
	size_t n = 0;
	HANDLE h = GetClipboardData(CF_UNICODETEXT);
	const wchar_t *ws = h ? GlobalLock(h) : NULL;
	if (ws) {
		int need = WideCharToMultiByte(CP_UTF8, 0, ws, -1, NULL, 0, NULL, NULL);
		if (need > 0 && need <= HOSTCLIP_MAX + 1 && (u8 = malloc((size_t)need))) {
			WideCharToMultiByte(CP_UTF8, 0, ws, -1, u8, need, NULL, NULL);
			/* CRLF を LF に (macOS の改行) */
			size_t o = 0;
			for (size_t i = 0; u8[i]; i++)
				if (!(u8[i] == '\r' && u8[i + 1] == '\n'))
					u8[o++] = u8[i];
			u8[o] = 0;
			n = o;
		}
		GlobalUnlock(h);
	}
	CloseClipboard();
	if (!u8)
		return;
	AcquireSRWLockExclusive(&lock);
	free(cache);
	cache = u8;
	cache_len = n;
	if (bump)
		InterlockedIncrement64(&seq);
	ReleaseSRWLockExclusive(&lock);
	LONG k = InterlockedIncrement(&n_in);
	if (k <= 20)
		fprintf(stderr, "ydkd-xnu: クリップボード: Windows の側で変わった (%zu バイト。%ld 回目)\n", n, (long)k);
}

/* ゲストから頼まれた文字を Windows のクリップボードに置く (見張りのスレッドで) */
static void write_clip(HWND w)
{
	AcquireSRWLockExclusive(&lock);
	char *s = pending;
	size_t n = pending_len;
	pending = NULL;
	pending_len = 0;
	ReleaseSRWLockExclusive(&lock);
	if (!s)
		return;
	/* LF を CRLF に (前に CR が無いものだけ) */
	size_t lf = 0;
	for (size_t i = 0; i < n; i++)
		if (s[i] == '\n' && (i == 0 || s[i - 1] != '\r'))
			lf++;
	char *c = malloc(n + lf + 1);
	if (!c) {
		free(s);
		return;
	}
	size_t o = 0;
	for (size_t i = 0; i < n; i++) {
		if (s[i] == '\n' && (i == 0 || s[i - 1] != '\r'))
			c[o++] = '\r';
		c[o++] = s[i];
	}
	c[o] = 0;
	int wn = MultiByteToWideChar(CP_UTF8, 0, c, (int)o + 1, NULL, 0);
	HGLOBAL g = wn > 0 ? GlobalAlloc(GMEM_MOVEABLE, (size_t)wn * sizeof(wchar_t)) : NULL;
	int ok = 0;
	if (g) {
		wchar_t *p = GlobalLock(g);
		MultiByteToWideChar(CP_UTF8, 0, c, (int)o + 1, p, wn);
		GlobalUnlock(g);
		if (open_clip(w)) {
			/* EmptyClipboard で持ち主がこの窓になり、続く WM_CLIPBOARDUPDATE を自分の分として跳ばせる */
			if (EmptyClipboard() && SetClipboardData(CF_UNICODETEXT, g))
				ok = 1;
			CloseClipboard();
		}
		if (!ok)
			GlobalFree(g);
	}
	free(c);
	if (ok) {
		/* 控えもゲストの文字にする (番号は増やさない。ゲストへ返さない) */
		AcquireSRWLockExclusive(&lock);
		free(cache);
		cache = s;
		cache_len = n;
		ReleaseSRWLockExclusive(&lock);
		s = NULL;
	}
	free(s);
	LONG k = InterlockedIncrement(&n_out);
	if (k <= 20)
		fprintf(stderr, "ydkd-xnu: クリップボード: ゲストの文字を Windows に置いた (%zu バイト、%s。%ld 回目)\n", n,
			ok ? "置けた" : "置けない", (long)k);
}

static LRESULT CALLBACK clip_proc(HWND w, UINT m, WPARAM wp, LPARAM lp)
{
	switch (m) {
	case WM_CLIPBOARDUPDATE:
		if (GetClipboardOwner() != w)
			read_clip(w, 1);
		return 0;
	case WM_HOSTCLIP_SET:
		write_clip(w);
		return 0;
	}
	return DefWindowProcW(w, m, wp, lp);
}

static DWORD WINAPI clip_thread(void *arg)
{
	(void)arg;
	WNDCLASSW wc = {.lpfnWndProc = clip_proc, .hInstance = GetModuleHandleW(NULL), .lpszClassName = L"YdkClipboard"};
	RegisterClassW(&wc);
	HWND w = CreateWindowExW(0, wc.lpszClassName, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, NULL, wc.hInstance, NULL);
	if (!w || !AddClipboardFormatListener(w)) {
		fprintf(stderr, "ydkd-xnu: クリップボード: 見張りを始められない (%lu)\n", GetLastError());
		return 1;
	}
	read_clip(w, 1); /* 起動の時の中身 (番号 1 から) */
	win = w;
	fprintf(stderr, "ydkd-xnu: クリップボード: 共有する (文字だけ、%d KiB まで)\n", HOSTCLIP_MAX / 1024);
	MSG msg;
	while (GetMessageW(&msg, NULL, 0, 0) > 0)
		DispatchMessageW(&msg);
	return 0;
}

void hostclip_start(void)
{
	if (!enabled)
		return;
	HANDLE t = CreateThread(NULL, 0, clip_thread, NULL, 0, NULL);
	if (t)
		CloseHandle(t);
}

int64_t hostclip_call(uint32_t op, char *buf, uint64_t len, uint64_t *need)
{
	if (!enabled)
		return -1;
	if (op == 0) {
		AcquireSRWLockShared(&lock);
		if (need)
			*need = cache_len + 1;
		if (buf && len) {
			size_t n = cache_len < len - 1 ? cache_len : (size_t)(len - 1);
			if (n)
				memcpy(buf, cache, n);
			buf[n] = 0;
		}
		int64_t s = seq;
		ReleaseSRWLockShared(&lock);
		return s;
	}
	if (op == 1) {
		if (!buf || len > HOSTCLIP_MAX)
			return -1;
		size_t n = strnlen(buf, (size_t)len);
		char *c = malloc(n + 1);
		if (!c)
			return -1;
		memcpy(c, buf, n);
		c[n] = 0;
		AcquireSRWLockExclusive(&lock);
		free(pending);
		pending = c;
		pending_len = n;
		int64_t s = seq;
		ReleaseSRWLockExclusive(&lock);
		HWND w = win;
		if (w)
			PostMessageW(w, WM_HOSTCLIP_SET, 0, 0);
		return s;
	}
	return -1;
}
