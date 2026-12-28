/*
 * SPDX-License-Identifier: MIT
 *
 * ydkd-xnu: 画面の窓に落とした .ipa を iOS に入れる。
 *
 * - 環境変数 YDK_DROP_SCRIPT (exp/ios/install-ipa.ps1。boot-ios.ps1 が渡す) のある時だけ、窓が受け取る。無ければ何もしない
 * - 入れる仕事はそのスクリプトのもの (署名のし直し、置き場への写し、ゲストの結果を待つ)。ここは 1 つずつ順に走らせ、窓の題名に様子を、
 *   断られた時は理由を出す。窓のスレッドは待たない
 * - ファイルの名前は環境変数 (YDK_DROP_FILE) で渡す: コマンドの行に混ぜると、名前の中の記号が命令として読まれうるため
 */
#include <windows.h>
#include <shellapi.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include "hostdrop.h"

#define TITLE L"yadokari-xnu"
#define WM_YDK_DROP_TITLE (WM_APP + 40) /* lp: HeapAlloc した題名 */
#define OUT_MAX 8192

struct job {
	struct job *next;
	wchar_t path[]; /* 絶対パス */
};

static HWND drop_hwnd;
static SRWLOCK lock = SRWLOCK_INIT;
static CONDITION_VARIABLE more = CONDITION_VARIABLE_INIT;
static struct job *head, **tail = &head;
static int waiting; /* 並んでいる数 */

static const wchar_t *leaf(const wchar_t *p)
{
	const wchar_t *s = wcsrchr(p, L'\\');
	return s ? s + 1 : p;
}

/* 題名は窓のスレッドで替える (仕事のスレッドから直に替えると、窓が忙しい時に待たされる) */
static void title(const wchar_t *fmt, ...)
{
	wchar_t *t = HeapAlloc(GetProcessHeap(), 0, 600 * sizeof *t);
	if (!t)
		return;
	va_list ap;
	va_start(ap, fmt);
	vswprintf(t, 600, fmt, ap);
	va_end(ap);
	t[599] = 0;
	if (!PostMessageA(drop_hwnd, WM_YDK_DROP_TITLE, 0, (LPARAM)t))
		HeapFree(GetProcessHeap(), 0, t);
}

/*
 * スクリプトを走らせて、終わるまで待つ。出力の終わりの方を out に。返すのは終了コード (起こせなければ -1)。
 * 子に渡すハンドルは出力のパイプと NUL だけ (ydkd-xnu の、ゲストのメモリなどの受け継がれるハンドルを渡さない)
 */
static int run(const wchar_t *path, char *out, size_t cap)
{
	static const wchar_t line[] =
		L"pwsh.exe -NoLogo -NoProfile -NonInteractive -ExecutionPolicy Bypass -Command "
		L"\"$PSStyle.OutputRendering='PlainText'; [Console]::OutputEncoding=[Text.UTF8Encoding]::new($false); "
		L"& $env:YDK_DROP_SCRIPT -Ipa $env:YDK_DROP_FILE -Log $env:YDK_DROP_LOG; exit $LASTEXITCODE\"";
	wchar_t cmd[sizeof line / sizeof *line];
	SECURITY_ATTRIBUTES sa = {sizeof sa, NULL, TRUE};
	HANDLE rd = NULL, wr = NULL, nul = INVALID_HANDLE_VALUE;
	PROCESS_INFORMATION pi = {0};
	STARTUPINFOEXW si = {0};
	SIZE_T need = 0;
	int rc = -1, ready = 0;
	size_t n = 0;

	out[0] = 0;
	memcpy(cmd, line, sizeof line);
	SetEnvironmentVariableW(L"YDK_DROP_FILE", path);
	SetEnvironmentVariableW(L"PYTHONUTF8", L"1");
	InitializeProcThreadAttributeList(NULL, 1, 0, &need);
	si.lpAttributeList = HeapAlloc(GetProcessHeap(), 0, need);
	if (!si.lpAttributeList || !CreatePipe(&rd, &wr, &sa, 0))
		goto out;
	SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
	nul = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, NULL);
	if (nul == INVALID_HANDLE_VALUE || !InitializeProcThreadAttributeList(si.lpAttributeList, 1, 0, &need))
		goto out;
	ready = 1;
	HANDLE pass[2] = {wr, nul};
	if (!UpdateProcThreadAttribute(si.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, pass, sizeof pass, NULL, NULL))
		goto out;
	si.StartupInfo.cb = sizeof si;
	si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
	si.StartupInfo.hStdInput = nul;
	si.StartupInfo.hStdOutput = wr;
	si.StartupInfo.hStdError = wr;
	if (!CreateProcessW(NULL, cmd, NULL, NULL, TRUE, CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT, NULL, NULL,
			    &si.StartupInfo, &pi)) {
		snprintf(out, cap, "pwsh (PowerShell 7) を起こせない (%lu)", GetLastError());
		goto out;
	}
	CloseHandle(wr);
	wr = NULL;
	for (;;) {
		DWORD got;
		if (n > cap / 2) { /* 終わりの方だけ残す */
			size_t cut = n - cap / 4;
			while (cut < n && ((unsigned char)out[cut] & 0xc0) == 0x80)
				cut++;
			memmove(out, out + cut, n - cut);
			n -= cut;
		}
		if (!ReadFile(rd, out + n, (DWORD)(cap - 1 - n), &got, NULL) || got == 0)
			break;
		n += got;
	}
	out[n] = 0;
	WaitForSingleObject(pi.hProcess, INFINITE);
	DWORD code = 1;
	GetExitCodeProcess(pi.hProcess, &code);
	rc = (int)code;
out:
	if (rc == -1 && !out[0])
		snprintf(out, cap, "PowerShell を起こす用意ができない (%lu)", GetLastError());
	if (pi.hProcess) {
		CloseHandle(pi.hThread);
		CloseHandle(pi.hProcess);
	}
	if (ready)
		DeleteProcThreadAttributeList(si.lpAttributeList);
	HeapFree(GetProcessHeap(), 0, si.lpAttributeList);
	if (rd)
		CloseHandle(rd);
	if (wr)
		CloseHandle(wr);
	if (nul != INVALID_HANDLE_VALUE)
		CloseHandle(nul);
	return rc;
}

static DWORD WINAPI drop_main(LPVOID arg)
{
	(void)arg;
	static char out[OUT_MAX];
	static wchar_t text[OUT_MAX + 600];
	for (;;) {
		AcquireSRWLockExclusive(&lock);
		while (!head)
			SleepConditionVariableSRW(&more, &lock, INFINITE, 0);
		struct job *j = head;
		head = j->next;
		if (!head)
			tail = &head;
		int left = --waiting;
		ReleaseSRWLockExclusive(&lock);

		const wchar_t *name = leaf(j->path);
		if (left > 0)
			title(TITLE L" - %.200ls を入れています (あと %d 個)", name, left);
		else
			title(TITLE L" - %.200ls を入れています (そのアプリが開いていたら、ホームに戻すと進みます)", name);
		int rc = run(j->path, out, sizeof out);
		fprintf(stderr, "ydkd-xnu: 落とした .ipa の結果 %d\n", rc);
		if (rc == 0) {
			title(TITLE L" - %.200ls が入りました", name);
		} else {
			title(TITLE L" - %.200ls は入りませんでした", name);
			int k = _snwprintf(text, 600, L"%.200ls は入りませんでした。\n\n", name);
			if (k > 0 && MultiByteToWideChar(CP_UTF8, 0, out, -1, text + k, OUT_MAX) > 0)
				MessageBoxW(NULL, text, TITLE, MB_OK | MB_ICONWARNING | MB_SETFOREGROUND);
		}
		HeapFree(GetProcessHeap(), 0, j);
	}
	return 0;
}

void hostdrop_start(HWND hw)
{
	const char *s = getenv("YDK_DROP_SCRIPT");
	if (!s || !*s)
		return;
	drop_hwnd = hw;
	HANDLE t = CreateThread(NULL, 0, drop_main, NULL, 0, NULL);
	if (!t)
		return;
	CloseHandle(t);
	/* ydkd-xnu が管理者で動いていても、ふつうのエクスプローラーから落とせるように */
	ChangeWindowMessageFilterEx(hw, WM_DROPFILES, MSGFLT_ALLOW, NULL);
	ChangeWindowMessageFilterEx(hw, WM_COPYDATA, MSGFLT_ALLOW, NULL);
	ChangeWindowMessageFilterEx(hw, 0x0049 /* WM_COPYGLOBALDATA */, MSGFLT_ALLOW, NULL);
	DragAcceptFiles(hw, TRUE);
}

static void dropped(HDROP d)
{
	UINT count = DragQueryFileW(d, 0xffffffff, NULL, 0);
	int bad = 0;
	for (UINT i = 0; i < count; i++) {
		UINT n = DragQueryFileW(d, i, NULL, 0);
		struct job *j = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof *j + ((size_t)n + 1) * sizeof(wchar_t));
		if (!j)
			continue;
		DragQueryFileW(d, i, j->path, n + 1);
		DWORD at = GetFileAttributesW(j->path);
		if (n < 5 || _wcsicmp(j->path + n - 4, L".ipa") != 0 || at == INVALID_FILE_ATTRIBUTES ||
		    (at & FILE_ATTRIBUTE_DIRECTORY)) {
			bad++;
			HeapFree(GetProcessHeap(), 0, j);
			continue;
		}
		AcquireSRWLockExclusive(&lock);
		*tail = j;
		tail = &j->next;
		waiting++;
		ReleaseSRWLockExclusive(&lock);
		WakeConditionVariable(&more);
	}
	if (bad)
		title(TITLE L" - 落とせるのは .ipa だけです (%d 個を飛ばしました)", bad);
}

int hostdrop_message(HWND hw, UINT msg, WPARAM wp, LPARAM lp)
{
	if (!drop_hwnd || hw != drop_hwnd)
		return 0;
	if (msg == WM_YDK_DROP_TITLE) {
		SetWindowTextW(hw, (const wchar_t *)lp);
		HeapFree(GetProcessHeap(), 0, (void *)lp);
		return 1;
	}
	if (msg == WM_DROPFILES) {
		dropped((HDROP)wp);
		DragFinish((HDROP)wp);
		return 1;
	}
	return 0;
}
