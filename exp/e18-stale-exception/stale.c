/* SPDX-License-Identifier: MIT */
/*
 * E18: 止めた / 終わらせたスレッドの「途中だった例外の知らせ」を DBG_CONTINUE で飲んでよいかを、ゲストなしで確かめる。
 * (internal/todo/decisions-2026-12-04.md の「全体が止まる落ち方」。uproc.c の dbg_exception の直しの前提)
 *
 * 子のプロセス (同じ exe を "child" で起こし、デバッガーとして付く) の中で、スレッドが読めないページを読み続ける
 * (毎回アクセス違反の知らせ)。親はふだんは知らせに DBG_CONTINUE で答える前にページを読めるようにし、答えた後で読めなく戻す。
 *
 * (a) 止める: SuspendThread → 届いている知らせをふだんどおり片付ける → レジスタを取る。その後に届いた同じスレッドの
 *     知らせ (途中だった例外) は、ページを読めるようにせずに DBG_CONTINUE で飲む。見るのは: 飲んだ後、止めている間に
 *     スレッドが利用者の命令を 1 つも走らないこと (子の数え n_after が進まない)、ResumeThread の後はまた進むこと
 * (b) 終わらせる: CreateRemoteThread で同じ輪のスレッドを作り、少し走らせて TerminateThread。その後に届いたそのスレッドの
 *     知らせは飲む。見るのは: 飲んだ後にそのスレッドの知らせがもう来ないこと (利用者のコードへ戻らずに終わる) と、
 *     スレッドの終わりの知らせが来ること
 *
 *   x86_64-w64-mingw32-gcc -O1 -o stale.exe stale.c && stale.exe [回数 (既定 3000)]
 */
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>

/* 親と子で同じ番地 (同じ exe、同じ起動の間は同じ基点) */
static volatile LONG64 n_before, n_after;
static volatile LONG *volatile page;

static DWORD WINAPI fault_loop(void *arg)
{
	(void)arg;
	for (;;) {
		n_before++;
		LONG v = *page; /* 読めないページ: 毎回アクセス違反 */
		(void)v;
		n_after++;
	}
	return 0;
}

static int child_main(void)
{
	page = VirtualAlloc(NULL, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_NOACCESS);
	Sleep(INFINITE);
	return 0;
}

static HANDLE proc;
static void *rpage;
static long long stat_normal;

static LONG64 rd64(const volatile LONG64 *a)
{
	LONG64 v = 0;
	ReadProcessMemory(proc, (void *)a, &v, sizeof v, NULL);
	return v;
}

/* ふだんの答え: ページを読めるようにして続け、すぐ読めなく戻す */
static void answer_normal(const DEBUG_EVENT *ev)
{
	DWORD old;
	VirtualProtectEx(proc, rpage, 4096, PAGE_READONLY, &old);
	ContinueDebugEvent(ev->dwProcessId, ev->dwThreadId, DBG_CONTINUE);
	VirtualProtectEx(proc, rpage, 4096, PAGE_NOACCESS, &old);
	stat_normal++;
}

static int is_av(const DEBUG_EVENT *ev)
{
	return ev->dwDebugEventCode == EXCEPTION_DEBUG_EVENT &&
	       ev->u.Exception.ExceptionRecord.ExceptionCode == EXCEPTION_ACCESS_VIOLATION;
}

/* アクセス違反でない知らせに答える。プロセスが終わったら 1 */
static int answer_other(const DEBUG_EVENT *ev)
{
	if (ev->dwDebugEventCode == CREATE_PROCESS_DEBUG_EVENT && ev->u.CreateProcessInfo.hFile)
		CloseHandle(ev->u.CreateProcessInfo.hFile);
	if (ev->dwDebugEventCode == LOAD_DLL_DEBUG_EVENT && ev->u.LoadDll.hFile)
		CloseHandle(ev->u.LoadDll.hFile);
	DWORD st = ev->dwDebugEventCode == EXCEPTION_DEBUG_EVENT &&
		   ev->u.Exception.ExceptionRecord.ExceptionCode != EXCEPTION_BREAKPOINT ? DBG_EXCEPTION_NOT_HANDLED : DBG_CONTINUE;
	ContinueDebugEvent(ev->dwProcessId, ev->dwThreadId, st);
	return ev->dwDebugEventCode == EXIT_PROCESS_DEBUG_EVENT;
}

int main(int argc, char **argv)
{
	if (argc > 1 && !strcmp(argv[1], "child"))
		return child_main();
	int rounds = argc > 1 ? atoi(argv[1]) : 3000;
	char cmd[MAX_PATH + 16], self[MAX_PATH];
	GetModuleFileNameA(NULL, self, sizeof self);
	snprintf(cmd, sizeof cmd, "\"%s\" child", self);
	STARTUPINFOA si = {sizeof si};
	PROCESS_INFORMATION pi;
	if (!CreateProcessA(self, cmd, NULL, NULL, FALSE, DEBUG_ONLY_THIS_PROCESS, NULL, NULL, &si, &pi)) {
		fprintf(stderr, "子を起こせない (err=%lu)\n", GetLastError());
		return 1;
	}
	proc = pi.hProcess;
	DEBUG_EVENT ev;
	/* 子が page を作るまで知らせを流す */
	for (int i = 0; i < 2000 && !rpage; i++) {
		if (WaitForDebugEvent(&ev, 5)) {
			if (answer_other(&ev))
				return 1;
		}
		ReadProcessMemory(proc, (void *)&page, &rpage, sizeof rpage, NULL);
	}
	if (!rpage) {
		fprintf(stderr, "子の page が読めない (基点が違う?)\n");
		TerminateProcess(proc, 0);
		return 1;
	}

	/* (a) 止める */
	DWORD tid = 0;
	HANDLE th = CreateRemoteThread(proc, NULL, 0, fault_loop, NULL, 0, &tid);
	long long a_stale = 0, a_moved = 0, a_not_resumed = 0, a_more = 0;
	for (int r = 0; r < rounds; r++) {
		/* 少し走らせる */
		for (int k = 0; k < 3 + (r % 5); k++) {
			if (!WaitForDebugEvent(&ev, 50))
				break;
			if (is_av(&ev))
				answer_normal(&ev);
			else if (answer_other(&ev))
				return 1;
		}
		SuspendThread(th);
		while (WaitForDebugEvent(&ev, 0)) { /* 届いている知らせを先に片付ける (dbg_serve_stop と同じ) */
			if (is_av(&ev))
				answer_normal(&ev);
			else if (answer_other(&ev))
				return 1;
		}
		CONTEXT c = {.ContextFlags = CONTEXT_CONTROL};
		GetThreadContext(th, &c);
		LONG64 a0 = rd64(&n_after);
		/* 途中だった例外の知らせが後から届くか (2 ms 待つ) */
		int stale = 0;
		while (WaitForDebugEvent(&ev, 2)) {
			if (is_av(&ev) && ev.dwThreadId == tid) {
				if (stale)
					a_more++; /* 飲んだ後にまた来た = 止めているのに命令をやり直した */
				stale = 1;
				ContinueDebugEvent(ev.dwProcessId, ev.dwThreadId, DBG_CONTINUE); /* ページは読めないまま飲む */
			} else if (is_av(&ev)) {
				answer_normal(&ev);
			} else if (answer_other(&ev)) {
				return 1;
			}
		}
		if (stale) {
			a_stale++;
			Sleep(3);
			if (rd64(&n_after) != a0)
				a_moved++; /* 止めている間に進んだ */
		}
		LONG64 b0 = rd64(&n_before);
		ResumeThread(th);
		/*
		 * 再開の後は、同じ命令がもう一度フォルトして知らせが来るはず (来れば走っている)。数えが進むかでは見ない: 親が
		 * ページを読めなく戻すのが先に勝つと、知らせは来続けても数えは進まない
		 */
		int ok = 0;
		for (int k = 0; k < 20 && !ok; k++) {
			if (WaitForDebugEvent(&ev, 50)) {
				if (is_av(&ev)) {
					ok = ev.dwThreadId == tid;
					answer_normal(&ev);
				} else if (answer_other(&ev)) {
					return 1;
				}
			}
			ok = ok || rd64(&n_before) != b0 || rd64(&n_after) != a0;
		}
		if (stale && !ok)
			a_not_resumed++;
	}
	printf("(a) 止める %d 回: 途中だった知らせが後から届いた %lld 回。飲んだ後、止めている間に進んだ %lld 回、もう 1 度知らせが来た %lld 回、"
	       "再開の後に知らせが来なかった %lld 回\n", rounds, a_stale, a_moved, a_more, a_not_resumed);
	TerminateThread(th, 0);
	CloseHandle(th);
	for (int k = 0; k < 50 && WaitForDebugEvent(&ev, 20); k++) {
		if (is_av(&ev))
			ContinueDebugEvent(ev.dwProcessId, ev.dwThreadId, DBG_CONTINUE);
		else if (answer_other(&ev))
			return 1;
	}

	/* (b) 終わらせる */
	long long b_stale = 0, b_again = 0, b_exit = 0, b_alive = 0;
	for (int r = 0; r < rounds; r++) {
		th = CreateRemoteThread(proc, NULL, 0, fault_loop, NULL, 0, &tid);
		if (!th)
			break;
		for (int k = 0; k < 3 + (r % 4); k++) {
			if (!WaitForDebugEvent(&ev, 50))
				break;
			if (is_av(&ev))
				answer_normal(&ev);
			else if (answer_other(&ev))
				return 1;
		}
		TerminateThread(th, 0);
		int stale = 0, exited = 0;
		for (int k = 0; k < 200 && !exited && WaitForDebugEvent(&ev, 100); k++) {
			if (is_av(&ev) && ev.dwThreadId == tid) {
				if (stale)
					b_again++; /* 飲んだ後にまた来た = 利用者のコードへ戻った */
				stale = 1;
				ContinueDebugEvent(ev.dwProcessId, ev.dwThreadId, DBG_CONTINUE);
			} else if (ev.dwDebugEventCode == EXIT_THREAD_DEBUG_EVENT && ev.dwThreadId == tid) {
				exited = 1;
				ContinueDebugEvent(ev.dwProcessId, ev.dwThreadId, DBG_CONTINUE);
			} else if (is_av(&ev)) {
				answer_normal(&ev);
			} else if (answer_other(&ev)) {
				return 1;
			}
		}
		b_stale += stale;
		b_exit += exited;
		if (WaitForSingleObject(th, 500) != WAIT_OBJECT_0)
			b_alive++;
		CloseHandle(th);
	}
	printf("(b) 終わらせる %d 回: 途中だった知らせが後から届いた %lld 回。飲んだ後にまた知らせが来た %lld 回、終わりの知らせが来た %lld 回、"
	       "0.5 秒たっても終わっていない %lld 回\n", rounds, b_stale, b_again, b_exit, b_alive);
	printf("ふだんの答え %lld 回\n", stat_normal);
	TerminateProcess(proc, 0);
	return (a_moved || a_more || a_not_resumed || b_again || b_alive) ? 1 : 0;
}
