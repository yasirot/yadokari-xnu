/*
 * SPDX-License-Identifier: MIT
 *
 * e20: page fault をどこで受けると何 µs か (Windows だけ。ゲストは使わない)。
 * shared library のページを XNU を通さずに解く案 (internal/todo/decisions-2026-12-04.md の guestram の続き) の床を測る。
 *
 *   faultbench debug  [pages]   debugger (別の process) が page fault の debug event を受け、4KB を split + map して DBG_CONTINUE
 *                               (ydkd が XNU を起こさずに返す fast path の床)
 *   faultbench veh    [pages]   その process の中の VEH が受け、自分で 4KB を split + map して CONTINUE_EXECUTION
 *   faultbench premap [pages]   先に 1 本の大きい view を map しておき、中のページに初めて触る (Windows の soft fault だけ)
 *   faultbench bulk   [views]   別の process (止めたまま) に view を split + map する 1 本あたり (4KB、64KB、2MB)
 *
 * 中身は pagefile 裏の SEC_COMMIT の section (64MB)。親が全ページに書いて resident にしてから測る。
 */
#define _WIN32_WINNT 0x0A00
#include <windows.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef PVOID(WINAPI *VA2)(HANDLE, PVOID, SIZE_T, ULONG, ULONG, void *, ULONG);
typedef PVOID(WINAPI *MV3)(HANDLE, HANDLE, PVOID, ULONG64, SIZE_T, ULONG, ULONG, void *, ULONG);
static VA2 pVA2;
static MV3 pMV3;
#define RESERVE_PH 0x00040000u
#define REPLACE_PH 0x00004000u
#define PRESERVE_PH 0x00000002u
#define BASE ((uint8_t *)0x300000000000ull)
#define PG 4096u
#define SECSZ (64ull << 20)

static HANDLE sec;
static uint8_t *secview;
static size_t region;
static LARGE_INTEGER qpf;
static volatile LONG64 nmap;

static double now_us(void)
{
	LARGE_INTEGER t;
	QueryPerformanceCounter(&t);
	return (double)t.QuadPart * 1e6 / (double)qpf.QuadPart;
}

static void init(void)
{
	HMODULE kb = GetModuleHandleA("kernelbase.dll");
	pVA2 = (VA2)GetProcAddress(kb, "VirtualAlloc2");
	pMV3 = (MV3)GetProcAddress(kb, "MapViewOfFile3");
	QueryPerformanceFrequency(&qpf);
	if (!pVA2 || !pMV3) {
		printf("VirtualAlloc2 / MapViewOfFile3 が無い\n");
		exit(1);
	}
}

/* 名前付きの section (子からも開ける)。全ページに書いて resident にする */
static void make_section(const wchar_t *name)
{
	sec = CreateFileMappingW(INVALID_HANDLE_VALUE, NULL, PAGE_EXECUTE_READWRITE | SEC_COMMIT, (DWORD)(SECSZ >> 32), (DWORD)SECSZ, name);
	secview = MapViewOfFile(sec, FILE_MAP_WRITE, 0, 0, SECSZ);
	if (!sec || !secview) {
		printf("section を作れない %lu\n", GetLastError());
		exit(1);
	}
	for (size_t i = 0; i < SECSZ; i += PG)
		secview[i] = (uint8_t)(i >> 12);
}

/* proc の addr の placeholder から len を切り出し、section の off を map する */
static int map_at(HANDLE proc, uint8_t *addr, ULONG64 off, size_t len)
{
	VirtualFreeEx(proc, addr, len, MEM_RELEASE | PRESERVE_PH); /* 既に len ちょうどの placeholder なら失敗してよい */
	PVOID r = pMV3(sec, proc, addr, off, len, REPLACE_PH, PAGE_READONLY, NULL, 0);
	if (r == addr)
		InterlockedIncrement64(&nmap);
	return r == addr;
}

static uint8_t *reserve(HANDLE proc, size_t len)
{
	uint8_t *p = pVA2(proc, BASE, len, MEM_RESERVE | RESERVE_PH, PAGE_NOACCESS, NULL, 0);
	if (p != BASE) {
		printf("placeholder を取れない %lu\n", GetLastError());
		exit(1);
	}
	return p;
}

static double touch(uint8_t *b, size_t n)
{
	volatile uint8_t s = 0;
	double t0 = now_us();
	for (size_t i = 0; i < n; i++)
		s += b[i * PG];
	(void)s;
	return (now_us() - t0) / (double)n;
}

static LONG CALLBACK vh(EXCEPTION_POINTERS *ep)
{
	if (ep->ExceptionRecord->ExceptionCode != EXCEPTION_ACCESS_VIOLATION)
		return EXCEPTION_CONTINUE_SEARCH;
	uint8_t *a = (uint8_t *)ep->ExceptionRecord->ExceptionInformation[1];
	if (a < BASE || a >= BASE + region)
		return EXCEPTION_CONTINUE_SEARCH;
	uint8_t *pg = (uint8_t *)((uintptr_t)a & ~(uintptr_t)(PG - 1));
	return map_at(GetCurrentProcess(), pg, (ULONG64)(pg - BASE) % SECSZ, PG) ? EXCEPTION_CONTINUE_EXECUTION : EXCEPTION_CONTINUE_SEARCH;
}

int main(int argc, char **argv)
{
	init();
	const char *mode = argc > 1 ? argv[1] : "";
	size_t n = argc > 2 ? (size_t)atoll(argv[2]) : 8192;
	if (n * PG > SECSZ)
		n = SECSZ / PG;
	region = n * PG;

	if (!strcmp(mode, "veh")) {
		make_section(NULL);
		reserve(GetCurrentProcess(), region);
		AddVectoredExceptionHandler(1, vh);
		double us = touch(BASE, n);
		printf("veh: %zu pages, 1 page fault + split + map + 再開 = %.2f us (map %lld)\n", n, us, (long long)nmap);
		return 0;
	}
	if (!strcmp(mode, "premap")) {
		make_section(NULL);
		reserve(GetCurrentProcess(), region);
		double t0 = now_us();
		if (!pMV3(sec, GetCurrentProcess(), BASE, 0, region, REPLACE_PH, PAGE_READONLY, NULL, 0)) {
			printf("map できない %lu\n", GetLastError());
			return 1;
		}
		double tm = now_us() - t0;
		double us1 = touch(BASE, n), us2 = touch(BASE, n);
		printf("premap: %zu pages を 1 本の view で map %.1f us。初めて触る (soft fault) %.3f us/page、2 回目 %.3f us/page\n", n, tm, us1,
		       us2);
		return 0;
	}
	if (!strcmp(mode, "child")) {
		/* debug の子: placeholder を取って触るだけ。結果を argv[3] に書く */
		reserve(GetCurrentProcess(), region);
		double us = touch(BASE, n);
		FILE *f = fopen(argv[3], "w");
		if (f) {
			fprintf(f, "%.2f\n", us);
			fclose(f);
		}
		return 0;
	}
	if (!strcmp(mode, "debug")) {
		make_section(NULL);
		char exe[MAX_PATH], out[MAX_PATH], cmd[3 * MAX_PATH];
		GetModuleFileNameA(NULL, exe, sizeof exe);
		GetTempPathA(sizeof out, out);
		strcat(out, "faultbench-debug.txt");
		snprintf(cmd, sizeof cmd, "\"%s\" child %zu \"%s\"", exe, n, out);
		STARTUPINFOA si = {.cb = sizeof si};
		PROCESS_INFORMATION pi;
		if (!CreateProcessA(NULL, cmd, NULL, NULL, FALSE, DEBUG_ONLY_THIS_PROCESS, NULL, NULL, &si, &pi)) {
			printf("子を作れない %lu\n", GetLastError());
			return 1;
		}
		DEBUG_EVENT ev;
		double handler_us = 0;
		long long handled = 0;
		for (;;) {
			if (!WaitForDebugEvent(&ev, INFINITE))
				break;
			DWORD st = DBG_CONTINUE;
			if (ev.dwDebugEventCode == EXCEPTION_DEBUG_EVENT) {
				EXCEPTION_RECORD *r = &ev.u.Exception.ExceptionRecord;
				uint8_t *a = r->ExceptionCode == EXCEPTION_ACCESS_VIOLATION ? (uint8_t *)r->ExceptionInformation[1] : NULL;
				if (a >= BASE && a < BASE + region) {
					double t0 = now_us();
					uint8_t *pg = (uint8_t *)((uintptr_t)a & ~(uintptr_t)(PG - 1));
					if (!map_at(pi.hProcess, pg, (ULONG64)(pg - BASE) % SECSZ, PG))
						st = DBG_EXCEPTION_NOT_HANDLED;
					handler_us += now_us() - t0;
					handled++;
				} else if (r->ExceptionCode != EXCEPTION_BREAKPOINT) {
					st = DBG_EXCEPTION_NOT_HANDLED;
				}
			} else if (ev.dwDebugEventCode == CREATE_PROCESS_DEBUG_EVENT) {
				if (ev.u.CreateProcessInfo.hFile)
					CloseHandle(ev.u.CreateProcessInfo.hFile);
			} else if (ev.dwDebugEventCode == LOAD_DLL_DEBUG_EVENT) {
				if (ev.u.LoadDll.hFile)
					CloseHandle(ev.u.LoadDll.hFile);
			}
			ContinueDebugEvent(ev.dwProcessId, ev.dwThreadId, st);
			if (ev.dwDebugEventCode == EXIT_PROCESS_DEBUG_EVENT)
				break;
		}
		FILE *f = fopen(out, "r");
		double us = 0;
		if (f) {
			if (fscanf(f, "%lf", &us) != 1)
				us = 0;
			fclose(f);
		}
		printf("debug: %zu pages, 子から見た 1 page fault + 往復 + split + map + 再開 = %.2f us (うち debugger の中の split + map %.2f us、%lld 回)\n",
		       n, us, handled ? handler_us / (double)handled : 0.0, handled);
		return 0;
	}
	if (!strcmp(mode, "idle")) {
		Sleep(INFINITE);
		return 0;
	}
	if (!strcmp(mode, "bulk")) {
		make_section(NULL);
		char exe[MAX_PATH], cmd[2 * MAX_PATH];
		GetModuleFileNameA(NULL, exe, sizeof exe);
		snprintf(cmd, sizeof cmd, "\"%s\" idle", exe);
		STARTUPINFOA si = {.cb = sizeof si};
		PROCESS_INFORMATION pi;
		if (!CreateProcessA(NULL, cmd, NULL, NULL, FALSE, CREATE_SUSPENDED, NULL, NULL, &si, &pi)) {
			printf("子を作れない %lu\n", GetLastError());
			return 1;
		}
		size_t views = argc > 2 ? (size_t)atoll(argv[2]) : 500;
		static const size_t sizes[3] = {PG, 64u << 10, 2u << 20};
		ULONG64 base_off = 0;
		uint8_t *at = BASE;
		for (int k = 0; k < 3; k++) {
			size_t sz = sizes[k];
			size_t cnt = views;
			if (cnt * sz > SECSZ)
				cnt = (size_t)(SECSZ / sz);
			/* 子に placeholder を取り、間を空けて (隣と続かないように) map する */
			size_t span = cnt * sz * 2;
			PVOID got = pVA2(pi.hProcess, at, span, MEM_RESERVE | RESERVE_PH, PAGE_NOACCESS, NULL, 0);
			if (got != at) {
				printf("子の placeholder を取れない %p (%p、%zu MB) %lu\n", got, (void *)at, span >> 20, GetLastError());
				break;
			}
			double t0 = now_us();
			size_t ok = 0;
			for (size_t i = 0; i < cnt; i++)
				ok += (size_t)map_at(pi.hProcess, at + i * sz * 2, (base_off + i * sz) % SECSZ, sz);
			double us = (now_us() - t0) / (double)cnt;
			printf("bulk: 別の process に %zu KB の view を %zu 本 (成功 %zu): 1 本 %.2f us\n", sz >> 10, cnt, ok, us);
			at = (uint8_t *)(((uintptr_t)at + span + (64u << 20) + (2u << 20) - 1) & ~(uintptr_t)((2u << 20) - 1));
		}
		TerminateProcess(pi.hProcess, 0);
		return 0;
	}
	printf("usage: faultbench debug|veh|premap|bulk [n]\n");
	return 1;
}
