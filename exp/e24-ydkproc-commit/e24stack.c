/* E24 の続き: arm64 のスレッドのスタック (200 KB を前もって触ったもの) が、上端から何 KB 下まで使われたか。前もって触る時は 0 を書くだけなので、
   0 でない一番低い所を使った深さとみなす (中身は出さない)。止めない、書かない。e24stack.exe <パスの一部> */
#include <windows.h>
#include <tlhelp32.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
int main(int argc, char **argv)
{
	SetConsoleOutputCP(CP_UTF8);
	static uint64_t buf[65536];
	uint32_t hist[33] = {0}, n = 0;
	HANDLE s = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
	PROCESSENTRY32 e = {.dwSize = sizeof e};
	for (BOOL ok = Process32First(s, &e); ok; ok = Process32Next(s, &e)) {
		HANDLE h = _stricmp(e.szExeFile, "ydkproc.exe") ? NULL : OpenProcess(PROCESS_QUERY_INFORMATION | PROCESS_VM_READ, FALSE, e.th32ProcessID);
		if (!h)
			continue;
		char p[MAX_PATH] = "";
		DWORD l = sizeof p;
		QueryFullProcessImageNameA(h, 0, p, &l);
		MEMORY_BASIC_INFORMATION m;
		uint64_t gbase = 0;
		for (uint64_t a = 0; strstr(p, argv[1]) && a < 0x100000000ull && VirtualQueryEx(h, (void *)(uintptr_t)a, &m, sizeof m); a = (uint64_t)(uintptr_t)m.BaseAddress + m.RegionSize) {
			const uint64_t ab = (uint64_t)(uintptr_t)m.AllocationBase;
			if (m.State == MEM_COMMIT && (m.Protect & PAGE_GUARD)) {
				gbase = ab;
				continue;
			}
			SIZE_T g = 0;
			if (m.State != MEM_COMMIT || m.Type != MEM_PRIVATE || ab != gbase || m.RegionSize < 190 << 10 || m.RegionSize > sizeof buf ||
			    !ReadProcessMemory(h, m.BaseAddress, buf, m.RegionSize, &g) || g != m.RegionSize)
				continue;
			size_t i = 0;
			while (i < g / 8 && !buf[i])
				i++;
			const uint32_t deep = (uint32_t)((g - i * 8 + 1023) >> 10);
			hist[deep / 8 > 32 ? 32 : deep / 8]++;
			n++;
		}
		CloseHandle(h);
	}
	printf("調べたスタック %u 本。使った深さ (KB 以上: 本数、累計)\n", n);
	for (uint32_t i = 0, c = 0; i < 33; i++)
		if (hist[i])
			c += hist[i], printf("  %3u: %5u  %5.1f %%\n", i * 8, hist[i], 100.0 * c / n);
	return 0;
}
