/*
 * SPDX-License-Identifier: MIT
 *
 * 実験 E14: ゲストの RAM と同じ形の区画 (ページファイルの SEC_COMMIT。親が全部に触ってある) のページを、ほかの
 * プロセス (子) の placeholder に置く時の、ビューの大きさごとの費用 (internal/design/perf-3.md の 20 の後。計画の 5 番の関門)。
 *   1. 4KB / 64KB / 2MB のビューで、4MB を置く・子が初めて触る・外す、1 ページあたりの時間
 *   2. 区画の位置が 4KB の境だが 64KB の境でない所から、64KB と 2MB のビューを置けるか
 *   3. 置いた後に親から NtLockVirtualMemory (MAP_PROCESS) で子の PTE を先に埋められるか、その費用と、子の初めての触りが
 *      安くなるか
 *   4. 64KB のビューの中の 4KB だけ VirtualProtectEx で保護を変えられるか
 *     e14.exe            測る (子は自分で起こす)
 * 作り: gcc -O2 -o e14.exe e14.c  (MSYS2。Windows の新しい API は GetProcAddress で引く)
 */
#include <windows.h>
#include <intrin.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef MEM_RESERVE_PLACEHOLDER
#define MEM_RESERVE_PLACEHOLDER 0x00040000
#define MEM_REPLACE_PLACEHOLDER 0x00004000
#define MEM_PRESERVE_PLACEHOLDER 0x00000002
#define MEM_COALESCE_PLACEHOLDERS 0x00000001
#endif

typedef PVOID(WINAPI *VirtualAlloc2_t)(HANDLE, PVOID, SIZE_T, ULONG, ULONG, void *, ULONG);
typedef PVOID(WINAPI *MapViewOfFile3_t)(HANDLE, HANDLE, PVOID, ULONG64, SIZE_T, ULONG, ULONG, void *, ULONG);
typedef BOOL(WINAPI *UnmapViewOfFile2_t)(HANDLE, PVOID, ULONG);
typedef LONG(NTAPI *NtLockVirtualMemory_t)(HANDLE, PVOID *, PSIZE_T, ULONG);
static VirtualAlloc2_t pVA2;
static MapViewOfFile3_t pMV3;
static UnmapViewOfFile2_t pUV2;
static NtLockVirtualMemory_t pLock, pUnlock;

#define PG 0x1000ull
#define REGION (4ull << 20) /* 置く範囲 4MB */
#define SECSIZE (64ull << 20)
#define REPS 15

/* 親と子の取り決め (名前付きの小さな区画) */
struct ctl {
	volatile LONG cmd; /* 1: 触る、2: 終わる */
	uint64_t base, npages;
	uint64_t cycles;
	volatile LONG done;
};

static double tsc_per_us;

static void calib(void)
{
	LARGE_INTEGER f, a, b;
	QueryPerformanceFrequency(&f);
	QueryPerformanceCounter(&a);
	uint64_t t0 = __rdtsc();
	Sleep(200);
	QueryPerformanceCounter(&b);
	uint64_t t1 = __rdtsc();
	tsc_per_us = (double)(t1 - t0) / ((double)(b.QuadPart - a.QuadPart) * 1e6 / (double)f.QuadPart);
}

static int child_main(const char *name)
{
	HANDLE m = OpenFileMappingA(FILE_MAP_ALL_ACCESS, FALSE, name);
	if (!m)
		return 1;
	struct ctl *c = MapViewOfFile(m, FILE_MAP_ALL_ACCESS, 0, 0, sizeof *c);
	for (;;) {
		while (c->cmd == 0)
			YieldProcessor();
		LONG cmd = c->cmd;
		if (cmd == 2)
			return 0;
		uint64_t t0 = __rdtsc();
		for (uint64_t i = 0; i < c->npages; i++)
			*(volatile uint8_t *)(uintptr_t)(c->base + i * PG) += 1;
		c->cycles = __rdtsc() - t0;
		c->cmd = 0;
		InterlockedExchange(&c->done, 1);
	}
}

static struct ctl *ctl;
static HANDLE child;

static double child_touch(uint64_t base, uint64_t npages)
{
	ctl->base = base;
	ctl->npages = npages;
	ctl->done = 0;
	InterlockedExchange(&ctl->cmd, 1);
	while (!ctl->done)
		YieldProcessor();
	return (double)ctl->cycles / tsc_per_us / (double)npages;
}

static int cmp_d(const void *a, const void *b)
{
	double x = *(const double *)a, y = *(const double *)b;
	return x < y ? -1 : x > y;
}

static double median(double *v, int n)
{
	qsort(v, (size_t)n, sizeof *v, cmp_d);
	return v[n / 2];
}

/* placeholder の 4MB を、view の大きさの placeholder に切る */
static int split(uint8_t *base, uint64_t view)
{
	for (uint64_t o = 0; o + view < REGION; o += view)
		if (!VirtualFreeEx(child, base + o, view, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER))
			return -1;
	return 0;
}

static int coalesce(uint8_t *base)
{
	return VirtualFreeEx(child, base, REGION, MEM_RELEASE | MEM_COALESCE_PLACEHOLDERS) ? 0 : -1;
}

/*
 * view の大きさのビューで 4MB を置き、子が触り、外す。secoff は区画の頭の位置 (4KB の境で 64KB の境でない 0x3000 も)。
 * lock なら置いた後に NtLockVirtualMemory で子の PTE を埋めてから触らせ、外す前に解く
 */
static void run(const char *label, uint8_t *base, HANDLE sec, uint64_t view, uint64_t secoff, int lock)
{
	uint64_t nv = REGION / view, np = REGION / PG;
	double tmap[REPS], ttouch[REPS], tunmap[REPS], tlock[REPS], ttouch2[REPS];
	int ok = 1;
	char err[160] = "";
	for (int r = 0; r < REPS && ok; r++) {
		if (split(base, view) < 0) {
			snprintf(err, sizeof err, "placeholder を切れない (err=%lu)", GetLastError());
			ok = 0;
			break;
		}
		uint64_t t0 = __rdtsc();
		for (uint64_t i = 0; i < nv; i++) {
			if (pMV3(sec, child, base + i * view, secoff + i * view, view, MEM_REPLACE_PLACEHOLDER, PAGE_READWRITE, NULL, 0) !=
			    base + i * view) {
				snprintf(err, sizeof err, "MapViewOfFile3 が断った (区画の位置 %#llx、大きさ %#llx、err=%lu)",
					 (unsigned long long)(secoff + i * view), (unsigned long long)view, GetLastError());
				ok = 0;
				break;
			}
		}
		if (!ok)
			break;
		tmap[r] = (double)(__rdtsc() - t0) / tsc_per_us / (double)np;
		tlock[r] = 0;
		if (lock) {
			PVOID a = base;
			SIZE_T sz = REGION;
			uint64_t t1 = __rdtsc();
			LONG st = pLock(child, &a, &sz, 1);
			tlock[r] = (double)(__rdtsc() - t1) / tsc_per_us / (double)np;
			if (st < 0) {
				snprintf(err, sizeof err, "NtLockVirtualMemory が断った (status %#lx)", (unsigned long)st);
				ok = 0;
			}
		}
		ttouch[r] = ok ? child_touch((uint64_t)(uintptr_t)base, np) : 0;
		ttouch2[r] = ok ? child_touch((uint64_t)(uintptr_t)base, np) : 0; /* 2 回目 (PTE がある時) */
		if (lock && ok) {
			PVOID a = base;
			SIZE_T sz = REGION;
			pUnlock(child, &a, &sz, 1);
		}
		uint64_t t2 = __rdtsc();
		for (uint64_t i = 0; i < nv; i++)
			pUV2(child, base + i * view, MEM_PRESERVE_PLACEHOLDER);
		tunmap[r] = (double)(__rdtsc() - t2) / tsc_per_us / (double)np;
		if (coalesce(base) < 0) {
			snprintf(err, sizeof err, "placeholder をまとめられない (err=%lu)", GetLastError());
			ok = 0;
		}
	}
	if (!ok) {
		printf("%-34s 失敗: %s\n", label, err);
		return;
	}
	printf("%-34s 置く %6.3f  触る %6.3f  2 回目 %6.3f  外す %6.3f%s", label, median(tmap, REPS), median(ttouch, REPS),
	       median(ttouch2, REPS), median(tunmap, REPS), lock ? "" : "\n");
	if (lock)
		printf("  PTE を埋める %6.3f\n", median(tlock, REPS));
}

int main(int argc, char **argv)
{
	if (argc > 2 && !strcmp(argv[1], "child"))
		return child_main(argv[2]);
	HMODULE k = GetModuleHandleA("kernelbase.dll"), nt = GetModuleHandleA("ntdll.dll");
	pVA2 = (VirtualAlloc2_t)(void *)GetProcAddress(k, "VirtualAlloc2");
	pMV3 = (MapViewOfFile3_t)(void *)GetProcAddress(k, "MapViewOfFile3");
	pUV2 = (UnmapViewOfFile2_t)(void *)GetProcAddress(k, "UnmapViewOfFile2");
	pLock = (NtLockVirtualMemory_t)(void *)GetProcAddress(nt, "NtLockVirtualMemory");
	pUnlock = (NtLockVirtualMemory_t)(void *)GetProcAddress(nt, "NtUnlockVirtualMemory");
	if (!pVA2 || !pMV3 || !pUV2 || !pLock || !pUnlock) {
		printf("API が無い\n");
		return 1;
	}
	calib();
	/* ゲストの RAM と同じ形の区画。親が全部に触って、ページを持たせておく */
	HANDLE sec = CreateFileMappingA(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE | SEC_COMMIT, (DWORD)(SECSIZE >> 32),
					(DWORD)SECSIZE, NULL);
	uint8_t *mine = MapViewOfFile(sec, FILE_MAP_ALL_ACCESS, 0, 0, SECSIZE);
	if (!sec || !mine) {
		printf("区画を作れない (err=%lu)\n", GetLastError());
		return 1;
	}
	for (uint64_t o = 0; o < SECSIZE; o += PG)
		mine[o] = 1;
	/* 子 */
	char name[64];
	snprintf(name, sizeof name, "Local\\e14ctl_%lu", GetCurrentProcessId());
	HANDLE cm = CreateFileMappingA(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0, 4096, name);
	ctl = MapViewOfFile(cm, FILE_MAP_ALL_ACCESS, 0, 0, sizeof *ctl);
	char exe[MAX_PATH], cmd[MAX_PATH + 80];
	GetModuleFileNameA(NULL, exe, sizeof exe);
	snprintf(cmd, sizeof cmd, "\"%s\" child %s", exe, name);
	STARTUPINFOA si = {.cb = sizeof si};
	PROCESS_INFORMATION pi;
	if (!CreateProcessA(NULL, cmd, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi)) {
		printf("子を起こせない (err=%lu)\n", GetLastError());
		return 1;
	}
	child = pi.hProcess;
	/* 子の working set を広げる (NtLockVirtualMemory の MAP_PROCESS は working set の最小の大きさまでしか錠を掛けない) */
	if (!SetProcessWorkingSetSizeEx(child, 64ull << 20, 256ull << 20, QUOTA_LIMITS_HARDWS_MIN_DISABLE | QUOTA_LIMITS_HARDWS_MAX_DISABLE))
		printf("注意: 子の working set を広げられない (err=%lu)\n", GetLastError());
	uint8_t *base = pVA2(child, NULL, REGION, MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS, NULL, 0);
	if (!base) {
		printf("子に placeholder を作れない (err=%lu)\n", GetLastError());
		return 1;
	}
	printf("E14: 4MB を置く。1 ページ (4KB) あたりの µs の中央値 (%d 回)。TSC %.0f MHz\n", REPS, tsc_per_us);
	run("4KB のビュー", base, sec, 0x1000, 0x100000, 0);
	run("64KB のビュー (区画の位置 64KB 境)", base, sec, 0x10000, 0x100000, 0);
	run("64KB のビュー (区画の位置 +0x3000)", base, sec, 0x10000, 0x103000, 0);
	run("1MB のビュー (区画の位置 +0x3000)", base, sec, 0x100000, 0x103000, 0);
	run("2MB のビュー (区画の位置 2MB 境)", base, sec, 0x200000, 0x200000, 0);
	run("2MB のビュー (区画の位置 +0x3000)", base, sec, 0x200000, 0x203000, 0);
	run("4KB のビュー + NtLock", base, sec, 0x1000, 0x100000, 1);
	run("64KB のビュー + NtLock", base, sec, 0x10000, 0x100000, 1);
	run("2MB のビュー + NtLock", base, sec, 0x200000, 0x200000, 1);
	/* 64KB のビューの中の 4KB だけ保護を変える */
	split(base, 0x10000);
	if (pMV3(sec, child, base, 0x100000, 0x10000, MEM_REPLACE_PLACEHOLDER, PAGE_READWRITE, NULL, 0) == base) {
		DWORD old;
		BOOL p1 = VirtualProtectEx(child, base + 0x3000, PG, PAGE_READONLY, &old);
		DWORD e1 = GetLastError();
		BOOL p2 = VirtualProtectEx(child, base + 0x3000, PG, PAGE_READWRITE, &old);
		printf("64KB のビューの中の 4KB を読むだけにする: %s、戻す: %s\n", p1 ? "できる" : "できない", p2 ? "できる" : "できない");
		if (!p1)
			printf("  err=%lu\n", e1);
		pUV2(child, base, MEM_PRESERVE_PLACEHOLDER);
	}
	coalesce(base);
	/* 1MB のビューの途中 (頭から 64KB) の番地で UnmapViewOfFile2 を呼ぶと、断られるか、ビュー全体が外れるか */
	if (VirtualFreeEx(child, base, 0x100000, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER) &&
	    pMV3(sec, child, base, 0x100000, 0x100000, MEM_REPLACE_PLACEHOLDER, PAGE_READWRITE, NULL, 0) == base) {
		BOOL u1 = pUV2(child, base + 0x10000, MEM_PRESERVE_PLACEHOLDER);
		DWORD e1 = GetLastError();
		MEMORY_BASIC_INFORMATION mbi = {0};
		VirtualQueryEx(child, base, &mbi, sizeof mbi);
		printf("1MB のビューの途中 (+64KB) で外す: %s (err=%lu)。その後の頭: state %#lx type %#lx 大きさ %#llx\n",
		       u1 ? "成功" : "断られた", u1 ? 0 : e1, mbi.State, mbi.Type, (unsigned long long)mbi.RegionSize);
		if (mbi.Type == MEM_MAPPED)
			pUV2(child, base, MEM_PRESERVE_PLACEHOLDER);
		/* 外した跡 (1MB の placeholder) を 64KB に割る費用 (15 回の切り出し) */
		uint64_t t0 = __rdtsc();
		int ok = 1;
		for (uint64_t o = 0; o + 0x10000 < 0x100000 && ok; o += 0x10000)
			ok = VirtualFreeEx(child, base + o, 0x10000, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER) != 0;
		printf("1MB の placeholder を 64KB に割る: %s、%.1f µs\n", ok ? "できる" : "できない",
		       (double)(__rdtsc() - t0) / tsc_per_us);
	}
	InterlockedExchange(&ctl->cmd, 2);
	WaitForSingleObject(child, 5000);
	return 0;
}
