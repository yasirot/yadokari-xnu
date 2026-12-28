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
 *
 * 外からゲストのコマンドを起こす口 (12-12。環境変数 YDK_GUEST_RUN=1 の時だけ。切ってあれば op 2 は負を返し、ydkclip は聞きに
 * 来なくなる): 入力のファイルの項目 R<コマンド> を溜め、ゲストの ydkclip (ログインしたユーザーの LaunchAgent) が kern.ydk_run
 * (読むだけの sysctl。clip_call の op 2) で 1 つずつ取って /bin/sh -c で起こす。台本が Spotlight からターミナルを開いて打つ道
 * (Spotlight が壊れると転ぶ、入力ソースで記号がずれる) を通らない。ゲストの中から頼みを足す口は無い。取った時刻を入力の
 * ファイルの横の run-ack.txt に「番号 FILETIME (UTC、100 ns)」で書く。台本は開く時間をここから測る (ydkclip が聞きに来る
 * 間隔を測りに入れない)。ydkclip が初めて聞きに来た時は番号 0 の行 (台本はこれを見てから頼む)
 */
#include <windows.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "hostclip.h"
#include "hostseamless.h"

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
/* Win32 IME 注入用: 元のキャッシュ退避と ydkclip 読み取り完了通知 */
static char *ime_saved;
static size_t ime_saved_len;
static int ime_has_saved;
static int64_t ime_target_seq;
static int64_t ime_delivered_seq;
static HANDLE ime_got_ev;
/* 外から起こすコマンドの列 (lock の下) */
#define HOSTRUN_Q 16
static int run_on = -1;
static char *run_q[HOSTRUN_Q];
static unsigned run_head, run_n;
static volatile LONG run_id, run_seen;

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

static int run_enabled(void)
{
	if (run_on < 0) {
		const char *e = getenv("YDK_GUEST_RUN");
		run_on = e && *e == '1';
	}
	return run_on && enabled;
}

/* 取った時刻を入力のファイル (YDK_INPUT_FILE) の横の run-ack.txt に書く */
static void run_ack(long id)
{
	FILETIME ft;
	GetSystemTimePreciseAsFileTime(&ft);
	uint64_t t = ((uint64_t)ft.dwHighDateTime << 32) | ft.dwLowDateTime;
	const char *in = getenv("YDK_INPUT_FILE");
	if (!in || !*in)
		return;
	const char *s1 = strrchr(in, '\\'), *s2 = strrchr(in, '/');
	const char *sl = s2 > s1 ? s2 : s1;
	size_t dl = sl ? (size_t)(sl - in + 1) : 0;
	char path[MAX_PATH];
	if (dl + sizeof "run-ack.txt" > sizeof path)
		return;
	memcpy(path, in, dl);
	memcpy(path + dl, "run-ack.txt", sizeof "run-ack.txt");
	FILE *f = fopen(path, "a");
	if (f) {
		fprintf(f, "%ld %llu\n", id, (unsigned long long)t);
		fclose(f);
	}
}

void hostclip_run_push(const char *cmd)
{
	if (!run_enabled()) {
		fprintf(stderr, "ydkd-xnu: run: 入力の項目 R は YDK_GUEST_RUN=1 と --clipboard の時だけ (捨てた)\n");
		return;
	}
	size_t n = strlen(cmd);
	if (n == 0 || n > HOSTRUN_MAX) {
		fprintf(stderr, "ydkd-xnu: run: コマンドが空か長すぎる (%zu バイト。捨てた)\n", n);
		return;
	}
	char *c = _strdup(cmd);
	if (!c)
		return;
	AcquireSRWLockExclusive(&lock);
	if (run_n < HOSTRUN_Q) {
		run_q[(run_head + run_n) % HOSTRUN_Q] = c;
		run_n++;
		c = NULL;
	}
	ReleaseSRWLockExclusive(&lock);
	if (c) {
		fprintf(stderr, "ydkd-xnu: run: 列が一杯 (%d。捨てた)\n", HOSTRUN_Q);
		free(c);
	}
}

int64_t hostclip_call(uint32_t op, char *buf, uint64_t len, uint64_t *need)
{
	if (op == 3)
		return hostseamless_update(buf, len);
	if (op == 4)
		return hostseamless_pop_cmd(buf, len);
	if (!enabled)
		return -1;
	if (op == 2) {
		if (!run_enabled() || !buf || len < HOSTRUN_MAX + 1)
			return -1;
		if (InterlockedExchange(&run_seen, 1) == 0) {
			run_ack(0);
			fprintf(stderr, "ydkd-xnu: run: ゲストの ydkclip が聞きに来た (外からコマンドを起こせる)\n");
		}
		char *c = NULL;
		AcquireSRWLockExclusive(&lock);
		if (run_n) {
			c = run_q[run_head];
			run_q[run_head] = NULL;
			run_head = (run_head + 1) % HOSTRUN_Q;
			run_n--;
		}
		ReleaseSRWLockExclusive(&lock);
		buf[0] = 0;
		if (!c)
			return 0;
		size_t n = strlen(c);
		memcpy(buf, c, n + 1);
		free(c);
		long id = InterlockedIncrement(&run_id);
		run_ack(id);
		if (need)
			*need = n + 1;
		fprintf(stderr, "ydkd-xnu: run: %ld を渡した (%s)\n", id, buf);
		return id;
	}
	if (op == 0) {
		AcquireSRWLockShared(&lock);
		if (need)
			*need = cache_len + 1;
		if (buf && len) {
			size_t n = cache_len < len - 1 ? cache_len : (size_t)(len - 1);
			if (n)
				memcpy(buf, cache, n);
			buf[n] = 0;
			if (seq == ime_target_seq && ime_got_ev) {
				ime_delivered_seq = seq;
				SetEvent(ime_got_ev);
			}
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

int64_t hostclip_ime_inject(const char *utf8, size_t len, HANDLE got_ev)
{
	if (!enabled || !utf8 || !len || len > HOSTCLIP_MAX)
		return -1;
	char *dup = malloc(len + 1);
	if (!dup)
		return -1;
	memcpy(dup, utf8, len);
	dup[len] = 0;
	int already = 0;
	int64_t s;
	AcquireSRWLockExclusive(&lock);
	if (!ime_has_saved) {
		free(ime_saved);
		if (cache && cache_len) {
			ime_saved = malloc(cache_len + 1);
			if (ime_saved) {
				memcpy(ime_saved, cache, cache_len + 1);
				ime_saved_len = cache_len;
			} else {
				ime_saved_len = 0;
			}
		} else {
			ime_saved = NULL;
			ime_saved_len = 0;
		}
		ime_has_saved = 1;
	}
	if (cache && cache_len == len && memcmp(cache, dup, len) == 0 && ime_delivered_seq == seq) {
		/* 直前に同じ文字列を ydkclip が既に取得済み: 再取得待ち不要で即 ⌘V 可能 */
		free(dup);
		already = 1;
		s = seq;
	} else {
		free(cache);
		cache = dup;
		cache_len = len;
		s = InterlockedIncrement64(&seq);
		ime_target_seq = s;
		ime_got_ev = got_ev;
		if (got_ev)
			ResetEvent(got_ev);
	}
	ReleaseSRWLockExclusive(&lock);
	if (already && got_ev)
		SetEvent(got_ev);
	return s;
}

void hostclip_ime_restore(int64_t inject_seq)
{
	if (!enabled)
		return;
	AcquireSRWLockExclusive(&lock);
	if (ime_has_saved && seq == inject_seq) {
		ime_got_ev = NULL;
		if (ime_saved && ime_saved_len &&
		    !(cache && cache_len == ime_saved_len && memcmp(cache, ime_saved, cache_len) == 0)) {
			free(cache);
			cache = ime_saved;
			cache_len = ime_saved_len;
			ime_saved = NULL;
			ime_saved_len = 0;
			InterlockedIncrement64(&seq);
		} else {
			free(ime_saved);
			ime_saved = NULL;
			ime_saved_len = 0;
		}
		ime_has_saved = 0;
	}
	ReleaseSRWLockExclusive(&lock);
}
