/*
 * SPDX-License-Identifier: MIT
 *
 * 実験 E15: デバッガーを付けたプロセス (ydkproc と同じ形) を RtlCloneUserProcess で複製できるか
 * (internal/design/perf-3.md の 27。fork_exit を Mac の 1.5 倍 614 µs に入れるには、子を 1 回の呼び出しでページが置かれた
 * 形で生む複製が要るかもしれない。internal/todo/yadokari-priv.md の fork)。
 *   1. 親 (デバッガー) が子を DEBUG_ONLY_THIS_PROCESS で起こし、ゲストの RAM と同じ形の区画 (ページファイルの SEC_COMMIT) の
 *      4KB のビュー 300 枚と 64KB のビュー 4 枚を子の placeholder に置く (ydkd-xnu の umap と同じ)
 *   2. 子が RtlCloneUserProcess で自分を複製し、複製 (孫) はビューの中身を読んで確かめて終わる
 *   3. 見るもの: 成功するか、孫にビューが中身ごと残るか、デバッグの知らせ、1 回の時間 (複製 + 孫の確かめと終わり)
 *     e15.exe        測る
 * 作り: gcc -O2 -Wall -o e15.exe e15.c
 */
#include <windows.h>
#include <intrin.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#ifndef MEM_RESERVE_PLACEHOLDER
#define MEM_RESERVE_PLACEHOLDER 0x00040000
#define MEM_REPLACE_PLACEHOLDER 0x00004000
#define MEM_PRESERVE_PLACEHOLDER 0x00000002
#endif

typedef PVOID(WINAPI *VirtualAlloc2_t)(HANDLE, PVOID, SIZE_T, ULONG, ULONG, void *, ULONG);
typedef PVOID(WINAPI *MapViewOfFile3_t)(HANDLE, HANDLE, PVOID, ULONG64, SIZE_T, ULONG, ULONG, void *, ULONG);
typedef struct {
	HANDLE UniqueProcess;
	HANDLE UniqueThread;
} CLIENT_ID_;
typedef struct {
	ULONG Length;
	HANDLE Process;
	HANDLE Thread;
	CLIENT_ID_ ClientId;
	BYTE ImageInformation[64];
} RTL_USER_PROCESS_INFORMATION_;
typedef LONG(NTAPI *RtlCloneUserProcess_t)(ULONG, PSECURITY_DESCRIPTOR, PSECURITY_DESCRIPTOR, HANDLE,
					    RTL_USER_PROCESS_INFORMATION_ *);
#define RTL_CLONE_PROCESS_FLAGS_INHERIT_HANDLES 0x00000002
#define RTL_CLONE_CHILD 0x00000129

#define PG 0x1000ull
#define NV4 300
#define NV64 4
#define SECSIZE (16ull << 20)
#define REGION (8ull << 20)
#define REPS 10

struct ctl {
	volatile LONG cmd;  /* 1: 複製する、2: 終わる */
	volatile LONG done; /* 子: 1 回の複製が終わった */
	uint64_t base;
	volatile LONG grand_ok, grand_bad; /* 孫が確かめた数 */
	double clone_us;                   /* 子が測った RtlCloneUserProcess の時間 */
	double total_us;                   /* 子が測った、複製から孫が終わるまで */
	volatile LONG err;
};

static uint64_t va_of(uint64_t base, int i)
{
	if (i < NV4)
		return base + (uint64_t)i * 3 * PG; /* 4KB のビュー: 3 ページおき */
	return base + 0x400000 + (uint64_t)(i - NV4) * 0x10000; /* 64KB のビュー */
}

static uint64_t expect(int i)
{
	return 0xC10E000000000000ull | (uint64_t)i;
}

static double tsc_per_us;

static void calib(void)
{
	LARGE_INTEGER f, a, b;
	QueryPerformanceFrequency(&f);
	QueryPerformanceCounter(&a);
	uint64_t t0 = __rdtsc();
	Sleep(100);
	QueryPerformanceCounter(&b);
	tsc_per_us = (double)(__rdtsc() - t0) / ((double)(b.QuadPart - a.QuadPart) * 1e6 / (double)f.QuadPart);
}

static int child_main(const char *name)
{
	calib();
	HANDLE m = OpenFileMappingA(FILE_MAP_ALL_ACCESS, FALSE, name);
	struct ctl *c = MapViewOfFile(m, FILE_MAP_ALL_ACCESS, 0, 0, sizeof *c);
	RtlCloneUserProcess_t clone =
		(RtlCloneUserProcess_t)(void *)GetProcAddress(GetModuleHandleA("ntdll.dll"), "RtlCloneUserProcess");
	for (;;) {
		while (c->cmd == 0)
			Sleep(0);
		if (c->cmd == 2)
			return 0;
		c->cmd = 0;
		RTL_USER_PROCESS_INFORMATION_ pi;
		memset(&pi, 0, sizeof pi);
		pi.Length = sizeof pi;
		uint64_t t0 = __rdtsc();
		LONG st = clone(RTL_CLONE_PROCESS_FLAGS_INHERIT_HANDLES, NULL, NULL, NULL, &pi);
		if (st == RTL_CLONE_CHILD) {
			/* 孫: ビューを読んで確かめて終わる (Win32 は呼ばない。複製の子は CSRSS に登録されていない) */
			LONG ok = 0, bad = 0;
			for (int i = 0; i < NV4 + NV64; i++) {
				uint64_t v = *(volatile uint64_t *)(uintptr_t)va_of(c->base, i);
				if (v == expect(i))
					ok++;
				else
					bad++;
			}
			c->grand_ok = ok;
			c->grand_bad = bad;
			TerminateProcess((HANDLE)-1, 0);
		}
		uint64_t t1 = __rdtsc();
		if (st < 0) {
			c->err = st;
		} else {
			WaitForSingleObject(pi.Process, 5000);
			CloseHandle(pi.Process);
			CloseHandle(pi.Thread);
		}
		uint64_t t2 = __rdtsc();
		c->clone_us = (double)(t1 - t0) / tsc_per_us;
		c->total_us = (double)(t2 - t0) / tsc_per_us;
		InterlockedExchange(&c->done, 1);
	}
}

static HANDLE child;
static volatile LONG dbg_events[16], dbg_procs;

/* デバッガーの輪 (ydkd-xnu のデバッグのスレッドと同じく、全部 DBG_CONTINUE、例外は渡さずに返す) */
static DWORD WINAPI dbg_loop(void *arg)
{
	char *cmd = arg;
	STARTUPINFOA si = {.cb = sizeof si};
	PROCESS_INFORMATION pi;
	if (!CreateProcessA(NULL, cmd, NULL, NULL, FALSE, DEBUG_ONLY_THIS_PROCESS, NULL, NULL, &si, &pi)) {
		printf("子を起こせない (err=%lu)\n", GetLastError());
		return 1;
	}
	child = pi.hProcess;
	for (;;) {
		DEBUG_EVENT ev;
		if (!WaitForDebugEvent(&ev, INFINITE))
			return 1;
		if (ev.dwDebugEventCode < 16)
			InterlockedIncrement(&dbg_events[ev.dwDebugEventCode]);
		DWORD cont = DBG_CONTINUE;
		if (ev.dwDebugEventCode == EXCEPTION_DEBUG_EVENT &&
		    ev.u.Exception.ExceptionRecord.ExceptionCode != EXCEPTION_BREAKPOINT)
			cont = DBG_EXCEPTION_NOT_HANDLED;
		if (ev.dwDebugEventCode == CREATE_PROCESS_DEBUG_EVENT)
			InterlockedIncrement(&dbg_procs);
		ContinueDebugEvent(ev.dwProcessId, ev.dwThreadId, cont);
		if (ev.dwDebugEventCode == EXIT_PROCESS_DEBUG_EVENT && ev.dwProcessId == pi.dwProcessId)
			return 0;
	}
}

int main(int argc, char **argv)
{
	if (argc > 2 && !strcmp(argv[1], "child"))
		return child_main(argv[2]);
	calib();
	HMODULE k = GetModuleHandleA("kernelbase.dll");
	VirtualAlloc2_t va2 = (VirtualAlloc2_t)(void *)GetProcAddress(k, "VirtualAlloc2");
	MapViewOfFile3_t mv3 = (MapViewOfFile3_t)(void *)GetProcAddress(k, "MapViewOfFile3");
	HANDLE sec = CreateFileMappingA(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE | SEC_COMMIT, 0, (DWORD)SECSIZE, NULL);
	uint8_t *mine = MapViewOfFile(sec, FILE_MAP_ALL_ACCESS, 0, 0, SECSIZE);
	char name[64], exe[MAX_PATH], cmd[MAX_PATH + 80];
	snprintf(name, sizeof name, "Local\\e15ctl_%lu", GetCurrentProcessId());
	HANDLE cm = CreateFileMappingA(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0, 4096, name);
	struct ctl *c = MapViewOfFile(cm, FILE_MAP_ALL_ACCESS, 0, 0, sizeof *c);
	GetModuleFileNameA(NULL, exe, sizeof exe);
	snprintf(cmd, sizeof cmd, "\"%s\" child %s", exe, name);
	CreateThread(NULL, 0, dbg_loop, cmd, 0, NULL);
	while (!child)
		Sleep(1);
	Sleep(300); /* 子が起きて輪に入るまで */
	/* 子に placeholder を作り、ビューを置く (区画の中身は番号の模様) */
	uint8_t *base = va2(child, NULL, REGION, MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS, NULL, 0);
	if (!base) {
		printf("子に placeholder を作れない (err=%lu)\n", GetLastError());
		return 1;
	}
	c->base = (uint64_t)(uintptr_t)base;
	/* 4KB のビューの所を切り出す (64KB のビューの所は 64KB に) */
	for (int i = 0; i < NV4 + NV64; i++) {
		uint64_t v = va_of(c->base, i), sz = i < NV4 ? PG : 0x10000;
		uint64_t off = i < NV4 ? (uint64_t)i * 2 * PG : 0x800000 + (uint64_t)(i - NV4) * 0x10000; /* 区画 16MB の中 */
		if (!VirtualFreeEx(child, (void *)(uintptr_t)v, sz, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER) && v != c->base) {
			printf("placeholder を切れない %d (err=%lu)\n", i, GetLastError());
			return 1;
		}
		*(uint64_t *)(mine + off) = expect(i);
		if (mv3(sec, child, (void *)(uintptr_t)v, off, sz, MEM_REPLACE_PLACEHOLDER, PAGE_READWRITE, NULL, 0) !=
		    (void *)(uintptr_t)v) {
			printf("ビューを置けない %d (err=%lu)\n", i, GetLastError());
			return 1;
		}
	}
	printf("E15: 子 (デバッガーつき) に 4KB のビュー %d 枚と 64KB のビュー %d 枚を置いた。複製を %d 回\n", NV4, NV64, REPS);
	for (int r = 0; r < REPS; r++) {
		c->done = 0;
		c->grand_ok = c->grand_bad = -1;
		c->err = 0;
		InterlockedExchange(&c->cmd, 1);
		ULONGLONG t0 = GetTickCount64();
		while (!c->done && GetTickCount64() - t0 < 10000)
			Sleep(0);
		if (!c->done) {
			printf("  %d: 終わらない (10 秒)\n", r);
			break;
		}
		if (c->err) {
			printf("  %d: RtlCloneUserProcess が失敗 (status %#lx)\n", r, (unsigned long)c->err);
			break;
		}
		printf("  %d: 複製 %8.1f µs、孫が終わるまで %8.1f µs、孫が読めたビュー %ld / 違った %ld\n", r, c->clone_us,
		       c->total_us, c->grand_ok, c->grand_bad);
	}
	InterlockedExchange(&c->cmd, 2);
	Sleep(500);
	printf("デバッグの知らせ: 例外 %ld、スレッド作成 %ld、プロセス作成 %ld、スレッド終了 %ld、プロセス終了 %ld、DLL %ld\n",
	       dbg_events[EXCEPTION_DEBUG_EVENT], dbg_events[CREATE_THREAD_DEBUG_EVENT], dbg_events[CREATE_PROCESS_DEBUG_EVENT],
	       dbg_events[EXIT_THREAD_DEBUG_EVENT], dbg_events[EXIT_PROCESS_DEBUG_EVENT], dbg_events[LOAD_DLL_DEBUG_EVENT]);
	return 0;
}
