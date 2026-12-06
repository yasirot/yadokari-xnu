/*
 * E8: トラップをデバッガーの口 (WaitForDebugEvent) で受ける試し (internal/design/x1-plan.md、debug-trap の前提の確かめ)。
 *   debugger.exe redzone|bench N|suspend
 * debuggee.exe を DEBUG_ONLY_THIS_PROCESS で起動し、int3 は rip を 1 つ進めて、ページフォルトはページを読み書きできるように
 * して続ける。suspend では、int3 のスレッドを SuspendThread してからすぐ ContinueDebugEvent し、後でレジスタを書いて
 * ResumeThread する (カーネルが後で答える形)。
 */
#include <windows.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAXT 64
static DWORD tids[MAXT];
static HANDLE ths[MAXT];
static int nt;

/* bench2 の後ろのスレッド (カーネルの代わり): 止めたスレッドのレジスタを書いて再開する */
static HANDLE w_ev, w_th;
static uint64_t w_rip;
static DWORD WINAPI worker(void *arg)
{
	(void)arg;
	for (;;) {
		WaitForSingleObject(w_ev, INFINITE);
		CONTEXT c = {.ContextFlags = CONTEXT_CONTROL};
		GetThreadContext(w_th, &c);
		c.Rip = w_rip + 1;
		SetThreadContext(w_th, &c);
		ResumeThread(w_th);
	}
	return 0;
}

static HANDLE thread_of(DWORD tid)
{
	for (int i = 0; i < nt; i++)
		if (tids[i] == tid)
			return ths[i];
	return NULL;
}

int main(int argc, char **argv)
{
	char cmd[512];
	snprintf(cmd, sizeof cmd, "debuggee.exe %s %s", argc > 1 ? (strcmp(argv[1], "bench2") ? argv[1] : "bench") : "redzone",
		 argc > 2 ? argv[2] : "");
	int suspend_mode = argc > 1 && !strcmp(argv[1], "suspend");
	int bench2 = argc > 1 && !strcmp(argv[1], "bench2");
	if (bench2) {
		w_ev = CreateEventA(NULL, FALSE, FALSE, NULL);
		CloseHandle(CreateThread(NULL, 0, worker, NULL, 0, NULL));
	}
	STARTUPINFOA si = {sizeof si};
	PROCESS_INFORMATION pi;
	if (!CreateProcessA(NULL, cmd, NULL, NULL, FALSE, DEBUG_ONLY_THIS_PROCESS, NULL, NULL, &si, &pi)) {
		printf("起動できない %lu\n", GetLastError());
		return 1;
	}
	HANDLE proc = pi.hProcess;
	int loader_bp = 1, reported = 0, done = 0;
	HANDLE pending = NULL; /* suspend: 止めたまま答えを待つスレッド */
	uint64_t pending_rip = 0;
	while (!done) {
		DEBUG_EVENT ev;
		if (!WaitForDebugEvent(&ev, pending ? 5 : INFINITE)) {
			if (pending) {
				/* カーネルが答えた: レジスタを書いて再開する */
				CONTEXT c = {.ContextFlags = CONTEXT_CONTROL};
				GetThreadContext(pending, &c);
				if (reported < 2) {
					printf("suspend: 止めたスレッドの rip %#llx (int3 の番地 %#llx)\n", (unsigned long long)c.Rip,
					       (unsigned long long)pending_rip);
					reported++;
				}
				c.Rip = pending_rip + 1;
				SetThreadContext(pending, &c);
				ResumeThread(pending);
				pending = NULL;
			}
			continue;
		}
		DWORD status = DBG_CONTINUE;
		switch (ev.dwDebugEventCode) {
		case CREATE_PROCESS_DEBUG_EVENT:
			if (ev.u.CreateProcessInfo.hFile)
				CloseHandle(ev.u.CreateProcessInfo.hFile);
			tids[nt] = ev.dwThreadId;
			ths[nt++] = ev.u.CreateProcessInfo.hThread;
			break;
		case CREATE_THREAD_DEBUG_EVENT:
			if (nt < MAXT) {
				tids[nt] = ev.dwThreadId;
				ths[nt++] = ev.u.CreateThread.hThread;
			}
			break;
		case LOAD_DLL_DEBUG_EVENT:
			if (ev.u.LoadDll.hFile)
				CloseHandle(ev.u.LoadDll.hFile);
			break;
		case EXIT_PROCESS_DEBUG_EVENT:
			done = 1;
			break;
		case EXCEPTION_DEBUG_EVENT: {
			EXCEPTION_RECORD *er = &ev.u.Exception.ExceptionRecord;
			HANDLE th = thread_of(ev.dwThreadId);
			if (er->ExceptionCode == EXCEPTION_BREAKPOINT) {
				if (loader_bp) {
					loader_bp = 0; /* ntdll の最初のブレークポイント */
					break;
				}
				CONTEXT c = {.ContextFlags = CONTEXT_CONTROL};
				GetThreadContext(th, &c);
				if (!reported) {
					printf("int3: ExceptionAddress %p、GetThreadContext の rip %#llx\n", er->ExceptionAddress,
					       (unsigned long long)c.Rip);
					reported = 1;
				}
				if (bench2) {
					SuspendThread(th);
					w_th = th;
					w_rip = (uint64_t)(uintptr_t)er->ExceptionAddress;
					ContinueDebugEvent(ev.dwProcessId, ev.dwThreadId, DBG_CONTINUE);
					SetEvent(w_ev);
					continue;
				}
				if (suspend_mode) {
					SuspendThread(th);
					pending = th;
					pending_rip = (uint64_t)(uintptr_t)er->ExceptionAddress;
				} else {
					c.Rip = (uint64_t)(uintptr_t)er->ExceptionAddress + 1;
					SetThreadContext(th, &c);
				}
			} else if (er->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && ev.u.Exception.dwFirstChance) {
				DWORD old;
				void *page = (void *)(er->ExceptionInformation[1] & ~(ULONG_PTR)0xfff);
				if (!VirtualProtectEx(proc, page, 4096, PAGE_READWRITE, &old))
					status = DBG_EXCEPTION_NOT_HANDLED;
			} else {
				status = DBG_EXCEPTION_NOT_HANDLED;
			}
			break;
		}
		default:
			break;
		}
		ContinueDebugEvent(ev.dwProcessId, ev.dwThreadId, status);
	}
	DWORD code = 0;
	GetExitCodeProcess(proc, &code);
	printf("debuggee の終了コード %lu\n", code);
	return 0;
}
