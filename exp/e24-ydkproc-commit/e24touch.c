/* E24 の続き: 共有キャッシュの帯 (64 GB より下) と JIT の帯の、2 MB 以上のビューのうち、触った (作業セットにある) ページのある 2 MB を数える。
   見本は ydkproc の N 個おき。止めない、書かない。e24touch.exe <パスの一部> <何個おき> */
#include <windows.h>
#include <psapi.h>
#include <tlhelp32.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
int main(int argc, char **argv)
{
	SetConsoleOutputCP(CP_UTF8);
	const int step = argc > 2 ? atoi(argv[2]) : 20;
	double units[2] = {0}, touched[2] = {0}, few[2] = {0}, pages[2] = {0};
	int n = 0, k = 0;
	static PSAPI_WORKING_SET_EX_INFORMATION w[512];
	HANDLE s = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
	PROCESSENTRY32 e = {.dwSize = sizeof e};
	for (BOOL ok = Process32First(s, &e); ok; ok = Process32Next(s, &e)) {
		if (_stricmp(e.szExeFile, "ydkproc.exe") || k++ % step)
			continue;
		HANDLE h = OpenProcess(PROCESS_QUERY_INFORMATION | PROCESS_VM_READ, FALSE, e.th32ProcessID);
		if (!h)
			continue;
		char p[MAX_PATH] = "";
		DWORD l = sizeof p;
		QueryFullProcessImageNameA(h, 0, p, &l);
		int u0 = 0;
		MEMORY_BASIC_INFORMATION m;
		for (uint64_t a = 0; strstr(p, argv[1]) && a < 0x7e1000000000ull && VirtualQueryEx(h, (void *)(uintptr_t)a, &m, sizeof m); a = (uint64_t)(uintptr_t)m.BaseAddress + m.RegionSize) {
			const uint64_t b = (uint64_t)(uintptr_t)m.BaseAddress;
			const int z = b >= 0x7e0000000000ull;
			if (m.State != MEM_COMMIT || m.Type != MEM_MAPPED || (!z && b >> 36))
				continue;
			for (uint64_t u = (b + 0x1fffff) & ~0x1fffffull; u + 0x200000 <= b + m.RegionSize; u += 0x200000) {
				for (int i = 0; i < 512; i++)
					w[i].VirtualAddress = (void *)(uintptr_t)(u + i * 4096ull);
				int v = 0;
				if (QueryWorkingSetEx(h, w, sizeof w))
					for (int i = 0; i < 512; i++)
						v += w[i].VirtualAttributes.Valid;
				units[z]++, touched[z] += v > 0, few[z] += v > 0 && v <= 4, pages[z] += v;
				u0++;
			}
		}
		CloseHandle(h);
		n += u0 > 0;
	}
	printf("見本 %d 個 (1 プロセスあたり)\n", n);
	for (int z = 0; z < 2 && n; z++)
		printf("  %s: 2 MB の窓 %.0f 個、触ったもの %.0f 個 (4 ページ以下だけ %.0f 個)、触ったページ %.0f\n", z ? "変換したコード" : "共有キャッシュ", units[z] / n,
		       touched[z] / n, few[z] / n, pages[z] / n);
	return 0;
}
