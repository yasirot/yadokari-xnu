/*
 * SPDX-License-Identifier: MIT
 *
 * E13: VEH の例外の記録がゲストの rsp の下のどこまで書くかを、この PC で測る (internal/design/redzone-veh.md の「実験 E13」)。
 * E8 (exp/e8-debug-trap) の測り直しに、XSTATE の機能 (GetEnabledXStateFeatures、例外ごとの GetXStateFeaturesMask、
 * LocateXStateFeature の番地の範囲) を足した。Microsoft の公開の文書の関数だけを使う。
 *
 *   xframe.exe            CPU と Windows の XSTATE の機能、状態ごと・rsp mod 64 ごとの表
 *   xframe.exe bench N    VEH で受けて戻る 1 回の時間 (int3 とページフォルト)
 *
 * 表の見方: 残り (実) = 印が rsp-8 から下へ続けて残ったバイト。残り (予) = Rsp − (VEH の中で見た、Windows が書いた
 * ものの一番上の端)。書いたものは CONTEXT、EXCEPTION_RECORD、XSAVE の見出し (64 バイト)、マスクの立った拡張の機能。
 * 予と実が合えば、例外ごとのマスクと Rsp から red zone との重なりを言える (ydkproc の YDK_RZ_COUNT と同じ式)。
 */
#define _WIN32_WINNT 0x0A00
#include <windows.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <cpuid.h>

uint64_t rz_probe(void *fault_addr, int nq, int mode, int adj);
extern uint64_t rz_xinuse;

static uint8_t *fault_page;
static uint64_t enabled;

/* VEH が見たもの (1 回分) */
static struct {
	uint64_t rsp, ctx, ctx_end, er, er_end, mask, flags, code;
	uint64_t fptr[64];
	DWORD flen[64];
	uint64_t top_written, top_alloc, hdr_end;
	int top_feature; /* 一番上の書いたもの: 機能の番号、-1 = CONTEXT か EXCEPTION_RECORD、-2 = XSAVE の見出し */
} seen;

static LONG CALLBACK veh(EXCEPTION_POINTERS *ep)
{
	CONTEXT *c = ep->ContextRecord;
	EXCEPTION_RECORD *er = ep->ExceptionRecord;
	memset(&seen, 0, sizeof seen);
	seen.rsp = c->Rsp;
	seen.code = er->ExceptionCode;
	seen.ctx = (uint64_t)(uintptr_t)c;
	seen.ctx_end = seen.ctx + sizeof(CONTEXT);
	seen.er = (uint64_t)(uintptr_t)er;
	seen.er_end = seen.er + sizeof(EXCEPTION_RECORD);
	seen.flags = c->ContextFlags;
	DWORD64 m = 0;
	if ((c->ContextFlags & CONTEXT_XSTATE) == CONTEXT_XSTATE && GetXStateFeaturesMask(c, &m))
		seen.mask = m;
	uint64_t top = seen.ctx_end > seen.er_end ? seen.ctx_end : seen.er_end;
	int topf = -1;
	uint64_t alloc = top, hdr = UINT64_MAX;
	for (int i = 0; i < 64; i++) {
		if (!(enabled >> i & 1))
			continue;
		DWORD len = 0;
		void *p = (c->ContextFlags & CONTEXT_XSTATE) == CONTEXT_XSTATE ? LocateXStateFeature(c, (DWORD)i, &len) : NULL;
		seen.fptr[i] = (uint64_t)(uintptr_t)p;
		seen.flen[i] = len;
		if (!p)
			continue;
		uint64_t e = (uint64_t)(uintptr_t)p + len;
		if (e > alloc)
			alloc = e;
		if (i >= 2 && (uint64_t)(uintptr_t)p < hdr)
			hdr = (uint64_t)(uintptr_t)p;
		if (i >= 2 && (seen.mask >> i & 1) && e > top) {
			top = e;
			topf = i;
		}
	}
	if (hdr != UINT64_MAX) {
		seen.hdr_end = hdr; /* 拡張の機能の最初の領域の頭 = 見出しの終わり */
		if (hdr > top) {
			top = hdr;
			topf = -2;
		}
	}
	seen.top_written = top;
	seen.top_alloc = alloc;
	seen.top_feature = topf;
	if (er->ExceptionCode == EXCEPTION_BREAKPOINT) {
		c->Rip += 1;
		return EXCEPTION_CONTINUE_EXECUTION;
	}
	if (er->ExceptionCode == EXCEPTION_ACCESS_VIOLATION) {
		DWORD old;
		VirtualProtect(fault_page, 4096, PAGE_READWRITE, &old);
		return EXCEPTION_CONTINUE_EXECUTION;
	}
	return EXCEPTION_CONTINUE_SEARCH;
}

static const char *fname(int i)
{
	static const char *n[] = {"x87", "SSE", "AVX(YMM_H)", "MPX_BNDREGS", "MPX_BNDCSR", "AVX512_KMASK", "AVX512_ZMM_H",
				  "AVX512_ZMM", "PT", "PKRU", "PASID", "CET_U", "CET_S", "HDC", "UINTR", "LBR", "HWP",
				  "AMX_TILECFG", "AMX_TILEDATA", "APX"};
	return i >= 0 && i < (int)(sizeof n / sizeof n[0]) ? n[i] : "?";
}

static void cpu_info(void)
{
	unsigned a, b, c, d;
	char brand[49] = {0};
	for (unsigned i = 0; i < 3; i++) {
		__cpuid(0x80000002 + i, a, b, c, d);
		memcpy(brand + 16 * i, &a, 4);
		memcpy(brand + 16 * i + 4, &b, 4);
		memcpy(brand + 16 * i + 8, &c, 4);
		memcpy(brand + 16 * i + 12, &d, 4);
	}
	printf("CPU: %s\n", brand);
	OSVERSIONINFOEXW v = {sizeof v};
	typedef LONG(WINAPI * rgv_fn)(OSVERSIONINFOEXW *);
	rgv_fn rgv = (rgv_fn)(void *)GetProcAddress(GetModuleHandleA("ntdll.dll"), "RtlGetVersion");
	if (rgv && !rgv(&v))
		printf("Windows: %lu.%lu build %lu\n", v.dwMajorVersion, v.dwMinorVersion, v.dwBuildNumber);
	unsigned x0a, x0d;
	__asm__ volatile("xgetbv" : "=a"(x0a), "=d"(x0d) : "c"(0));
	uint64_t xcr0 = (uint64_t)x0d << 32 | x0a;
	__cpuid_count(0xd, 0, a, b, c, d);
	printf("XCR0 = %#llx、cpuid(0xd,0): 今の XCR0 の xsave の大きさ %u、全部の機能で %u、対応のマスク %#llx\n",
	       (unsigned long long)xcr0, b, c, (unsigned long long)d << 32 | a);
	unsigned sa, sb, sc, sd;
	__cpuid_count(0xd, 1, sa, sb, sc, sd);
	printf("cpuid(0xd,1): eax %#x (XSAVEOPT %u、XSAVEC %u、XGETBV1 %u、XSAVES %u)、XCR0|XSS の大きさ %u、"
	       "XSS で使える %#llx\n", sa, sa & 1, sa >> 1 & 1, sa >> 2 & 1, sa >> 3 & 1, sb,
	       (unsigned long long)sd << 32 | sc);
	for (int i = 2; i < 20; i++) {
		unsigned fa, fb, fc, fd;
		__cpuid_count(0xd, (unsigned)i, fa, fb, fc, fd);
		if (fa)
			printf("  機能 %2d %-13s: 大きさ %4u、標準の形の位置 %4u、%s%s\n", i, fname(i), fa, fb,
			       fc & 1 ? "XSS (監督者)" : "XCR0 (利用者)", fc & 2 ? "、64 境界" : "");
	}
	enabled = GetEnabledXStateFeatures();
	printf("GetEnabledXStateFeatures = %#llx:", (unsigned long long)enabled);
	for (int i = 0; i < 64; i++)
		if (enabled >> i & 1)
			printf(" %d(%s)", i, fname(i));
	printf("\n");
	PROCESS_MITIGATION_USER_SHADOW_STACK_POLICY ss = {0};
	if (GetProcessMitigationPolicy(GetCurrentProcess(), ProcessUserShadowStackPolicy, &ss, sizeof ss))
		printf("このプロセスの CET の影のスタック: %s\n", ss.EnableUserShadowStack ? "有効" : "無効");
	printf("sizeof(CONTEXT) %zu、sizeof(EXCEPTION_RECORD) %zu\n", sizeof(CONTEXT), sizeof(EXCEPTION_RECORD));
}

static const char *mname[] = {"きれい (vzeroupper)", "YMM を汚す", "YMM を汚して vzeroupper", "VEX.128 だけ",
			      "SSE だけ"};

static void table(void)
{
	printf("\n状態 / 例外 / rsp%%64 / XINUSE / マスク / 残り (実) / 残り (予) / red zone の壊れ / 一番上の書いたもの / 配置の各部 (Rsp からの距離)\n");
	int bad = 0, n = 0;
	for (int mode = 0; mode < 5; mode++)
		for (int trap = 0; trap < 2; trap++)
			for (int adj = 0; adj < 64; adj += 8) {
				DWORD old;
				VirtualProtect(fault_page, 4096, PAGE_NOACCESS, &old);
				uint64_t r = rz_probe(fault_page, 512, mode | (trap ? 0x100 : 0), adj);
				unsigned keep = (unsigned)r * 8, rzbad = (unsigned)(r >> 32);
				uint64_t pred = seen.rsp - seen.top_written;
				unsigned pred8 = (unsigned)(pred / 8 * 8);
				if (pred8 > 4096)
					pred8 = 4096;
				int ok = pred8 == keep;
				bad += !ok;
				n++;
				char top[32];
				if (seen.top_feature == -1)
					snprintf(top, sizeof top, "CONTEXT/ER");
				else if (seen.top_feature == -2)
					snprintf(top, sizeof top, "XSAVE の見出し");
				else
					snprintf(top, sizeof top, "%s", fname(seen.top_feature));
				printf("%-24s %-5s %2llu xinuse %#5llx mask %#5llx 実 %4u 予 %4u %s rz壊れ %2u 上 %-14s ctx -%llu er -%llu",
				       mname[mode], trap ? "int3" : "PF", (unsigned long long)(seen.rsp % 64),
				       (unsigned long long)rz_xinuse, (unsigned long long)seen.mask, keep, pred8, ok ? "==" : "!!",
				       rzbad, top, (unsigned long long)(seen.rsp - seen.ctx),
				       (unsigned long long)(seen.rsp - seen.er));
				for (int i = 2; i < 64; i++)
					if (seen.fptr[i])
						printf(" %s[-%llu,+%lu]", fname(i), (unsigned long long)(seen.rsp - seen.fptr[i]),
						       (unsigned long)seen.flen[i]);
				printf(" 確保の上端 -%llu\n", (unsigned long long)(seen.rsp - seen.top_alloc));
			}
	printf("\n予と実の食い違い: %d / %d\n", bad, n);
}

static void bench(int n)
{
	LARGE_INTEGER f, t0, t1;
	QueryPerformanceFrequency(&f);
	for (int trap = 1; trap >= 0; trap--) {
		DWORD old;
		QueryPerformanceCounter(&t0);
		for (int i = 0; i < n; i++) {
			if (!trap)
				VirtualProtect(fault_page, 4096, PAGE_NOACCESS, &old);
			rz_probe(fault_page, 1, trap ? 0x100 : 0, 0);
		}
		QueryPerformanceCounter(&t1);
		(void)trap;
		printf("bench %s: %d 回、1 回 %.0f ns (ページフォルトは VirtualProtect を 2 回含む)\n", trap ? "int3" : "PF", n,
		       (double)(t1.QuadPart - t0.QuadPart) * 1e9 / (double)f.QuadPart / n);
	}
}

int main(int argc, char **argv)
{
	setvbuf(stdout, NULL, _IONBF, 0);
	fault_page = VirtualAlloc(NULL, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_NOACCESS);
	cpu_info();
	AddVectoredExceptionHandler(1, veh);
	if (argc > 1 && !strcmp(argv[1], "bench"))
		bench(argc > 2 ? atoi(argv[2]) : 20000);
	else
		table();
	return 0;
}
