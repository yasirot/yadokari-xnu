/*
 * 実験 E7b: Windows のプロセスで、exe、DLL、スタック、ヒープがどこに置かれるかと、カーネルの窓の候補と macOS の
 * ユーザーのプロセスの番地 (共有キャッシュ、スタック、commpage) を予約できるか。
 *
 * ydkd-xnu (カーネルの窓) と ydkproc (ゲストのプロセス) の両方に関わる。何回か起動して比べる (exe の番地は起動ごとに
 * 変わる。DLL は Windows を起動するごとに変わる)。
 *
 * ビルド: x86_64-w64-mingw32-gcc -D_WIN32_WINNT=0x0A00 -O1 -o layout.exe layout.c
 */
#include <windows.h>
#include <tlhelp32.h>
#include <stdio.h>
#include <stdlib.h>

struct range {
	const char *name;
	unsigned long long lo, size;
};

static const struct range tries[] = {
	{"窓 0x0F7F80000000 (514GB)", 0x0F7F80000000ull, 0x8080000000ull},
	{"窓 0x7F7F80000000 (514GB)", 0x7F7F80000000ull, 0x8080000000ull},
	{"窓 0x500000000000 (514GB)", 0x500000000000ull, 0x8080000000ull},
	{"macOS の共有キャッシュ 0x7FF800000000 (32GB)", 0x7FF800000000ull, 0x7FE000000ull},
	{"macOS のスタック 0x7FF7B0000000〜0x7FF7C0000000", 0x7FF7B0000000ull, 0x10000000ull},
	{"macOS の commpage 0x7FFFFFE00000", 0x7FFFFFE00000ull, 0x10000ull},
	{"macOS の実行ファイル 0x100000000 (4GB)", 0x100000000ull, 0x100000000ull},
};

int main(void)
{
	HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE, GetCurrentProcessId());
	MODULEENTRY32W me = {sizeof me};
	printf("モジュール:\n");
	if (snap != INVALID_HANDLE_VALUE && Module32FirstW(snap, &me)) {
		do {
			printf("  %#014llx +%#9lx %ls\n", (unsigned long long)(uintptr_t)me.modBaseAddr, me.modBaseSize, me.szModule);
		} while (Module32NextW(snap, &me));
		CloseHandle(snap);
	}
	ULONG_PTR lo, hi;
	GetCurrentThreadStackLimits(&lo, &hi);
	void *m = malloc(1 << 20);
	void *v = VirtualAlloc(NULL, 1 << 20, MEM_RESERVE, PAGE_NOACCESS);
	printf("スタック %#014llx〜%#014llx、ヒープ %p、malloc %p、VirtualAlloc %p\n", (unsigned long long)lo,
	       (unsigned long long)hi, GetProcessHeap(), m, v);
	printf("予約できるか:\n");
	for (size_t i = 0; i < sizeof tries / sizeof tries[0]; i++) {
		void *p = VirtualAlloc((void *)tries[i].lo, tries[i].size, MEM_RESERVE, PAGE_NOACCESS);
		printf("  %-48s %s", tries[i].name, p == (void *)tries[i].lo ? "OK" : "NG");
		if (p == (void *)tries[i].lo) {
			VirtualFree(p, 0, MEM_RELEASE);
		} else {
			/* 何が邪魔をしているか */
			MEMORY_BASIC_INFORMATION mbi;
			unsigned long long a = tries[i].lo, end = tries[i].lo + tries[i].size;
			while (a < end && VirtualQuery((void *)a, &mbi, sizeof mbi)) {
				if (mbi.State != MEM_FREE) {
					printf(" (使われている: %#llx +%#llx, type %#lx)", (unsigned long long)(uintptr_t)mbi.BaseAddress,
					       (unsigned long long)mbi.RegionSize, mbi.Type);
					break;
				}
				a = (unsigned long long)(uintptr_t)mbi.BaseAddress + mbi.RegionSize;
			}
		}
		printf("\n");
	}
	return 0;
}
