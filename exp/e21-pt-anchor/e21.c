// SPDX-License-Identifier: MIT
/*
 * 実験 E21: 2MB の中の最後のビューを外す時だけ UnmapViewOfFile2 が重いか (Windows がページの表を解放するか)。
 * 同じ 2MB に錨 (読み書き不可のページ。PTE が 0 でないまま残る) を 1 枚置くと軽くなるか。
 *
 * ydkd-xnu と同じ形: 親が、子のプロセスの placeholder に 4KB のビューを置き (MapViewOfFile3)、子が触り、親が外す
 * (UnmapViewOfFile2)。子はほかに空回りのスレッドを SPIN 本動かす (TLB の知らせの相手)。
 *   e21.exe [空回りのスレッドの数]
 */
#define _WIN32_WINNT 0x0A00
#include <windows.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

typedef PVOID(WINAPI *VA2)(HANDLE, PVOID, SIZE_T, ULONG, ULONG, void *, ULONG);
typedef PVOID(WINAPI *MV3)(HANDLE, HANDLE, PVOID, ULONG64, SIZE_T, ULONG, ULONG, void *, ULONG);
typedef BOOL(WINAPI *UV2)(HANDLE, PVOID, ULONG);
#define PRESERVE 0x2 /* MEM_PRESERVE_PLACEHOLDER */
#define REPLACE 0x4000
#define RESERVE_PH 0x40000
#define PG 0x1000ull
#define BASE 0x70000d400000ull
#define N 3000

struct sh {
	volatile LONG64 va; /* 0 でなければ子が触る */
	volatile LONG quit;
};

static double us_per;
static uint64_t qpc(void)
{
	LARGE_INTEGER t;
	QueryPerformanceCounter(&t);
	return (uint64_t)t.QuadPart;
}
static int cmp(const void *a, const void *b)
{
	double x = *(const double *)a, y = *(const double *)b;
	return x < y ? -1 : x > y;
}
static double med(double *v, int n)
{
	qsort(v, n, sizeof *v, cmp);
	return v[n / 2];
}
static DWORD WINAPI spinner(void *p)
{
	struct sh *s = p;
	while (!s->quit)
		YieldProcessor();
	return 0;
}
static int child(const char *name, int spin)
{
	HANDLE m = OpenFileMappingA(FILE_MAP_ALL_ACCESS, FALSE, name);
	struct sh *s = MapViewOfFile(m, FILE_MAP_ALL_ACCESS, 0, 0, 0);
	if (!s)
		return 3;
	for (int i = 0; i < spin; i++)
		CreateThread(NULL, 0, spinner, s, 0, NULL);
	while (!s->quit) {
		LONG64 va = s->va;
		if (va) {
			*(volatile uint32_t *)(uintptr_t)va += 1;
			InterlockedExchange64(&s->va, 0);
		}
		YieldProcessor();
	}
	return 0;
}
static void touch(struct sh *s, uint64_t va)
{
	InterlockedExchange64(&s->va, (LONG64)va);
	while (s->va)
		YieldProcessor();
}

int main(int argc, char **argv)
{
	if (argc >= 4 && !strcmp(argv[1], "child"))
		return child(argv[2], atoi(argv[3]));
	int spin = argc > 1 ? atoi(argv[1]) : 2;
	HMODULE k = GetModuleHandleA("kernelbase.dll");
	VA2 va2 = (VA2)(void *)GetProcAddress(k, "VirtualAlloc2");
	MV3 mv3 = (MV3)(void *)GetProcAddress(k, "MapViewOfFile3");
	UV2 uv2 = (UV2)(void *)GetProcAddress(k, "UnmapViewOfFile2");
	LARGE_INTEGER f;
	QueryPerformanceFrequency(&f);
	us_per = 1e6 / (double)f.QuadPart;

	char name[64], cmd[600], self[400];
	snprintf(name, sizeof name, "e21-%lu", GetCurrentProcessId());
	HANDLE ms = CreateFileMappingA(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0, 4096, name);
	struct sh *s = MapViewOfFile(ms, FILE_MAP_ALL_ACCESS, 0, 0, 0);
	HANDLE ram = CreateFileMappingA(INVALID_HANDLE_VALUE, NULL, PAGE_EXECUTE_READWRITE, 0, 1 << 20, NULL);
	char *rw = MapViewOfFile(ram, FILE_MAP_ALL_ACCESS, 0, 0, 0);
	memset(rw, 1, 1 << 20);
	GetModuleFileNameA(NULL, self, sizeof self);
	snprintf(cmd, sizeof cmd, "\"%s\" child %s %d", self, name, spin);
	STARTUPINFOA si = {.cb = sizeof si};
	PROCESS_INFORMATION pi;
	if (!CreateProcessA(NULL, cmd, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi))
		return 1;
	HANDLE p = pi.hProcess;
	if (!va2(p, (void *)BASE, 0x200000, MEM_RESERVE | RESERVE_PH, PAGE_NOACCESS, NULL, 0)) {
		printf("予約に失敗 %lu\n", GetLastError());
		goto out;
	}
	/* 4KB の placeholder を 3 つ切り出す (0x4f000、0x50000、錨の 0x100000) */
	uint64_t A = BASE + 0x4f000, B = BASE + 0x50000, C = BASE + 0x100000;
	uint64_t cut[3] = {A, B, C};
	for (int i = 0; i < 3; i++)
		if (!VirtualFreeEx(p, (void *)cut[i], PG, MEM_RELEASE | PRESERVE))
			printf("切り出しに失敗 %#llx %lu\n", (unsigned long long)cut[i], GetLastError());
	static double m1[N], m2[N], t1[N], u1[N], u2[N];
	for (int anchor = 0; anchor < 2; anchor++) {
		if (anchor) {
			/* 錨: 自分のメモリを 1 枚置き、書いて PTE を作ってから触れなくする */
			if (!va2(p, (void *)C, PG, MEM_RESERVE | MEM_COMMIT | REPLACE, PAGE_READWRITE, NULL, 0))
				printf("錨に失敗 %lu\n", GetLastError());
			touch(s, C);
			DWORD old;
			if (!VirtualProtectEx(p, (void *)C, PG, PAGE_NOACCESS, &old))
				printf("錨の保護に失敗 %lu\n", GetLastError());
		}
		for (int i = 0; i < N; i++) {
			uint64_t t = qpc();
			void *a = mv3(ram, p, (void *)A, 0, PG, REPLACE, PAGE_READWRITE, NULL, 0);
			m1[i] = (double)(qpc() - t) * us_per;
			t = qpc();
			void *b = mv3(ram, p, (void *)B, PG, PG, REPLACE, PAGE_READWRITE, NULL, 0);
			m2[i] = (double)(qpc() - t) * us_per;
			if (!a || !b) {
				printf("置けない %lu\n", GetLastError());
				goto out;
			}
			t = qpc();
			touch(s, A);
			t1[i] = (double)(qpc() - t) * us_per;
			touch(s, B);
			t = qpc();
			uv2(p, (void *)A, PRESERVE);
			u1[i] = (double)(qpc() - t) * us_per;
			t = qpc();
			uv2(p, (void *)B, PRESERVE);
			u2[i] = (double)(qpc() - t) * us_per;
		}
		printf("錨%s 空回り %d 本: 置く %.2f / %.2f、初めの触り %.2f、外す 1 枚目 %.2f、最後の 1 枚 %.2f µs (中央値)\n", anchor ? "あり" : "なし", spin,
		       med(m1, N), med(m2, N), med(t1, N), med(u1, N), med(u2, N));
	}
out:
	s->quit = 1;
	WaitForSingleObject(p, 2000);
	return 0;
}
