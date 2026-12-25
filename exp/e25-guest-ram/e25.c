/*
 * 実験 E25: 動いているゲスト (ydkd-xnu) の RAM のうち、macOS が使っている量を外から読む。止めない、書かない。
 *
 *   gcc -O2 -Wall -o e25.exe e25.c && e25.exe <xnu.dylib の番地の表 (nm の出力)> scan          1 回。カーネルの数と、RAM の中身の走査
 *   e25.exe <番地の表> log <出力.tsv> <秒おき> <秒間>                                             カーネルの数だけを続けて
 *
 * - カーネルの数: vm_page_free_count など (ページ = 4 KB)。XNU の image は 0xF8000100000 に置かれる (window.h の YDK_KERNEL_IMAGE_BASE)
 * - 走査: physmap (0xE8000000000 から) を読み、0 でないページを数える。Windows の渡すページは 0 で、XNU は返されたページを 0 に戻さないので、
 *   「一度でも中身を書いた所」に近い (0 だけを書いた所は数えないので、少なめに出る)。64 KB〜64 MB の区画ごとに、1 ページでも使った区画も数える
 */
#include <windows.h>
#include <tlhelp32.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define IMG 0xF8000100000ull
#define PHYSMAP 0xE8000000000ull
#define GBP (262144.0) /* 1 GB のページ数 */
static const char *const names[] = {"_vm_page_pages", "_vm_page_free_count", "_vm_page_active_count", "_vm_page_inactive_count", "_vm_page_speculative_count",
	"_vm_page_wire_count", "_vm_page_throttled_count", "_vm_page_pageable_external_count", "_vm_page_pageable_internal_count", "_vm_page_purgeable_count",
	"_c_segment_pages_compressed", "_vm_page_stolen_count", "_vm_page_free_target"};
static const char *const label[] = {"XNU の持つページ", "空き", "active", "inactive", "speculative (先読み)", "wired (外せない)", "throttled", "ファイルのキャッシュ (捨てられる)",
	"アプリのデータなど", "purgeable (捨ててよい)", "圧縮したページ", "XNU が初めに取った分", "空きの目標"};
#define NV 13
static uint64_t addr[NV];
static HANDLE h;
static uint64_t ram;
#define THREADS 6
static uint8_t *used; /* 4 KB ごと */
static volatile LONG64 next_mb;
static DWORD WINAPI scan_main(void *p)
{
	(void)p;
	uint8_t *b = VirtualAlloc(NULL, 4 << 20, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
	for (;;) {
		uint64_t o = (uint64_t)InterlockedAdd64(&next_mb, 4) - 4;
		if ((o <<= 20) >= ram)
			break;
		SIZE_T g = 0;
		int whole = ReadProcessMemory(h, (void *)(uintptr_t)(PHYSMAP + o), b, 4 << 20, &g) && g == 4 << 20;
		for (int i = 0; i < 1024; i++) {
			uint64_t *w = (uint64_t *)(void *)(b + i * 4096), x = 0;
			if (!whole && !ReadProcessMemory(h, (void *)(uintptr_t)(PHYSMAP + o + i * 4096ull), w, 4096, &g)) {
				used[(o >> 12) + i] = 2; /* 読めない (image の下など) */
				continue;
			}
			for (int k = 0; k < 512; k++)
				x |= w[k];
			used[(o >> 12) + i] = x != 0;
		}
	}
	return 0;
}
static int counts(uint32_t *v)
{
	for (int i = 0; i < NV; i++) {
		SIZE_T g;
		v[i] = 0;
		if (addr[i] && !ReadProcessMemory(h, (void *)(uintptr_t)(IMG + addr[i]), &v[i], 4, &g))
			return 0;
	}
	return 1;
}
int main(int argc, char **argv)
{
	SetConsoleOutputCP(CP_UTF8);
	setvbuf(stdout, NULL, _IONBF, 0);
	FILE *f = argc > 2 ? fopen(argv[1], "r") : NULL;
	char line[512], t, nm[400];
	unsigned long long a;
	while (f && fgets(line, sizeof line, f))
		if (sscanf(line, "%llx %c %399s", &a, &t, nm) == 3)
			for (int i = 0; i < NV; i++)
				if (!strcmp(nm, names[i]))
					addr[i] = a;
	HANDLE s = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
	PROCESSENTRY32 e = {.dwSize = sizeof e};
	for (BOOL ok = Process32First(s, &e); ok && !h; ok = Process32Next(s, &e))
		if (!_stricmp(e.szExeFile, "ydkd-xnu.exe"))
			h = OpenProcess(PROCESS_QUERY_INFORMATION | PROCESS_VM_READ | SYNCHRONIZE, FALSE, e.th32ProcessID);
	uint32_t v[NV];
	if (!h || !addr[1] || !counts(v) || !v[0]) {
		printf("ゲストが無いか、カーネルの数を読めない\n");
		return 1;
	}
	if (!strcmp(argv[2], "log") && argc > 5) {
		FILE *o = fopen(argv[3], "a");
		fprintf(o, "s\tfree\tactive\tinactive\tspec\twire\texternal\tinternal\tpurgeable\tcompressed\n");
		const DWORD t0 = GetTickCount();
		while (GetTickCount() - t0 < 1000u * (DWORD)atoi(argv[5]) && counts(v)) {
			fprintf(o, "%lu\t%.0f\t%.0f\t%.0f\t%.0f\t%.0f\t%.0f\t%.0f\t%.0f\t%.0f\n", (GetTickCount() - t0) / 1000, v[1] / 256.0, v[2] / 256.0, v[3] / 256.0, v[4] / 256.0,
				v[5] / 256.0, v[7] / 256.0, v[8] / 256.0, v[9] / 256.0, v[10] / 256.0);
			fflush(o);
			if (WaitForSingleObject(h, 1000u * (DWORD)atoi(argv[4])) == WAIT_OBJECT_0)
				break;
		}
		return 0;
	}
	for (int i = 0; i < NV; i++)
		printf("%8.2f GB  %s\n", v[i] / GBP, label[i]);
	MEMORY_BASIC_INFORMATION m;
	for (uint64_t p = PHYSMAP; ram < 1ull << 36 && VirtualQueryEx(h, (void *)(uintptr_t)p, &m, sizeof m) && m.State == MEM_COMMIT; p += m.RegionSize)
		ram = p + m.RegionSize - PHYSMAP; /* RAM の後ろは region (1 GB 境目) と空き */
	uint64_t total = (uint64_t)v[0] * 4096;
	ram = argc > 3 ? strtoull(argv[3], NULL, 10) << 20 : (total + (1ull << 30) - 1) & ~((1ull << 30) - 1);
	used = calloc(ram >> 12, 1);
	HANDLE th[THREADS];
	const DWORD t0 = GetTickCount();
	for (int i = 0; i < THREADS; i++)
		th[i] = CreateThread(NULL, 0, scan_main, NULL, 0, NULL);
	WaitForMultipleObjects(THREADS, th, TRUE, INFINITE);
	uint64_t n = 0, bad = 0;
	for (uint64_t i = 0; i < ram >> 12; i++)
		n += used[i] == 1, bad += used[i] == 2;
	printf("走査 %.0f GB、%lu ms: 中身のあるページ %.2f GB (%.0f %%)、読めない %.2f GB\n", ram / 1073741824.0, GetTickCount() - t0, n / GBP, 100.0 * n / (ram >> 12), bad / GBP);
	for (int sh = 4; sh <= 14; sh += sh == 4 ? 5 : sh == 9 ? 3 : 2) {
		uint64_t u = 0, all = ram >> 12 >> sh;
		for (uint64_t i = 0; i < all; i++)
			for (uint64_t k = 0; k < 1ull << sh; k++)
				if (used[i << sh | k]) {
					u++;
					break;
				}
		printf("  %6u KB の区画: 使ったもの %.2f GB\n", 4u << sh, (u << sh) / GBP);
	}
	printf("番地の順 (1 GB ごとの、中身のある割合 %%):");
	for (uint64_t g = 0; g < ram >> 30; g++) {
		uint64_t c = 0;
		for (uint64_t i = g << 18; i < (g + 1) << 18; i++)
			c += used[i] == 1;
		printf(" %.0f", c / 2621.44);
	}
	printf("\n");
	return 0;
}
