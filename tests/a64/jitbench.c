/*
 * SPDX-License-Identifier: MIT
 *
 * JIT の速さ (tests/a64/jitbench.sh)。1 命令ずつ (ループの中で 8 回) の時間とコードの大きさ、インタプリタへ渡した数と、本物に近い計算 (kern.c)。
 *   jitbench.exe <CPU のマスク> <kern.bin>    結果は 1 行に「種類 名前 ns バイト 渡した割合」か「計算 名前 μs 答え」
 */
#include "../../src/a64/a64.h"
#include "../../src/a64/jit.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>
extern uint8_t *jit_ptr;
static struct a64_jthr jt;
static double freq;
static double now(void)
{
	LARGE_INTEGER t;
	QueryPerformanceCounter(&t);
	return (double)t.QuadPart * 1e9 / freq;
}
static int run(uint64_t pc)
{
	int r;
	jt.cpu.pc = pc;
	do
		r = (int)a64_jit_run(&jt);
	while (r == A64_LIMIT);
	return r;
}
enum { VI, VF, VH, VM, GP };
static const struct { const char *name; uint32_t i; int kind; } ins[] = {
	{"NOP", 0xd503201f, VI}, {"ADD .4s", 0x4ea28420, VI},
	{"FMAX .4s", 0x4e22f420, VF}, {"FMINNM .2d", 0x4ee2c420, VF}, {"FMAXP .4s", 0x6e22f420, VF}, {"FMAX s", 0x1e224820, VF}, {"FMAX s (等しい)", 0x1e214820, VF}, {"FMAXV .4s", 0x6e30f820, VF},
	{"FADDP .4s", 0x6e22d420, VF}, {"FADDP s", 0x7e30d820, VF}, {"FADDP d", 0x7e70d820, VF},
	{"FRINTN .4s", 0x4e218820, VF}, {"FRINTA .4s", 0x6e218820, VF}, {"FRINTA s", 0x1e264020, VF}, {"FCVTNS .4s", 0x4e21a820, VF}, {"FCVTAS .4s", 0x4e21c820, VF}, {"FCVTAS w, s", 0x1e240020, VF}, {"FCVTZS w, s, #16", 0x1e18c020, VF}, {"FCVTZS .2d", 0x4ee1b820, VF}, {"SCVTF .2d", 0x4e61d820, VI}, {"SCVTF .4s #8", 0x4f38e420, VI}, {"FCVTZS .4s #8", 0x4f38fc20, VF},
	{"FABD .4s", 0x6ea2d420, VF}, {"FABD s", 0x7ea2d420, VF}, {"FACGE .4s", 0x6e22ec20, VF}, {"FCMGT s", 0x7ea2e420, VF}, {"FRECPS .4s", 0x4e22fc20, VF}, {"FRSQRTS .4s", 0x4ea2fc20, VF}, {"FMULX .4s", 0x4e22dc20, VF},
	{"LD2 .16b", 0x4c408020, VM}, {"LD3 .16b", 0x4c404020, VM}, {"LD3 .8h", 0x4c404420, VM}, {"LD3 .4s", 0x4c404820, VM}, {"LD4 .16b", 0x4c400020, VM}, {"LD4 .4s", 0x4c400820, VM}, {"LD4 .8b", 0x0c400020, VM}, {"ST2 .16b", 0x4c008020, VM}, {"ST3 .16b", 0x4c004020, VM}, {"ST4 .16b", 0x4c000020, VM}, {"ST4 .8b", 0x0c000020, VM}, {"LD4R .4s", 0x4d60e820, VM}, {"LD3 レーン .b", 0x4d402020, VM}, {"ST4 レーン .s", 0x4d20a020, VM},
	{"LD4 .16b v20", 0x4c400034, VM}, {"ST4 .16b v20", 0x4c000034, VM},
	{"SSHL .8h", 0x4e624420, VI}, {"USHL .8h", 0x6e624420, VI}, {"SQDMULH .8h", 0x4e62b420, VI}, {"SQRDMULH .4s", 0x6ea2b420, VI}, {"SQRDMULH .8h 要素", 0x4f42d020, VI},
	{"FCVTL .4s", 0x0e217820, VH}, {"FCVTN .4h", 0x0e216820, VF}, {"FCVT s, h", 0x1ee24020, VH}, {"FADD .8h", 0x4e421420, VH}, {"FMUL .8h", 0x6e421c20, VH},
	{"MUL .16b", 0x4e229c20, VI}, {"MLA .16b", 0x4e229420, VI}, {"CLZ .4s", 0x6ea04820, VI}, {"RBIT .16b", 0x6e605820, VI}, {"SSHR .16b #3", 0x4f0d0420, VI}, {"SRI .8b #4", 0x2f0c4420, VI}, {"SLI .16b #4", 0x6f0c5420, VI},
	{"CRC32X", 0x9ac24c21, GP}, {"CRC32W", 0x1ac24821, GP}, {"CRC32B", 0x1ac24021, GP}, {"SDOT .4s", 0x4e829420, VI}, {"UDOT .4s 要素", 0x6f82e020, VI}, {"STLUR x", 0xd9000022, VM}};
int main(int argc, char **argv)
{
	static const char *const kn[] = {"画像を半分に (LD4、ST4)", "ASTC 風の端点と重み", "zlib の CRC32", "プレーン → RGBA (ST4)", "RGB → BGRA (LD3、ST4)", "RGBA16F の掛け算", "SDOT", "座標の丸めと逆数"};
	LARGE_INTEGER q;
	QueryPerformanceFrequency(&q);
	freq = (double)q.QuadPart;
	if (argc < 3 || !a64_jit_init(0, (size_t)64 << 20))
		return 2;
	SetProcessAffinityMask(GetCurrentProcess(), strtoull(argv[1], NULL, 0));
	SetPriorityClass(GetCurrentProcess(), HIGH_PRIORITY_CLASS);
	uint32_t *code = VirtualAlloc((void *)0x200000000ull, 1 << 20, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
	uint8_t *buf = VirtualAlloc((void *)0x210000000ull, 1 << 20, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
	FILE *f = fopen(argv[2], "rb");
	if (!code || !buf || !f)
		return 2;
	const size_t kb = fread(code + 0x10000 / 4, 1, 0x40000, f);
	fclose(f);
	uint32_t *p = code;
	for (unsigned k = 0; k < sizeof ins / sizeof *ins; k++, p += 1024) {
		if (p >= code + 0x10000 / 4) { /* コードのページを使い回す */
			p = code;
			a64_jit_reset();
		}
		enum { U = 8, N = 2000 };
		uint32_t n = 0;
		for (int j = 0; j < U; j++)
			p[n++] = ins[k].i;
		p[n] = 0xf1000529; /* subs x9, x9, #1 */
		p[n + 1] = 0x54000001 | (uint32_t)(-(int)(n + 1) & 0x7ffff) << 5;
		p[n + 2] = 0xd4000001; /* svc: 止まる */
		double best = 1e18;
		uint8_t *j0 = jit_ptr;
		size_t bytes = 0;
		uint64_t steps = 0;
		for (int t = 0; t < 30; t++) {
			a64_init(&jt.cpu);
			for (int r = 0; r < 32; r++)
				for (int j = 0; j < 4; j++)
					jt.cpu.v[r].s[j] = ins[k].kind == VH ? 0x38003a00u + (uint32_t)(r * 0x00100021 + j) : ins[k].kind == VF ? (j & 1 ? 0x3ff80000u : 0x3fc00000u) + (uint32_t)(r * 0x1357) : 0x12345678u * (uint32_t)(r + 3 * j + 1);
			for (int r = 0; r < 31; r++)
				jt.cpu.x[r] = 0x123456789abcdefull * (uint64_t)(r + 1);
			if (ins[k].kind == VM)
				jt.cpu.x[1] = (uint64_t)(uintptr_t)buf;
			jt.cpu.x[9] = N;
			jt.cpu.sp = (uint64_t)(uintptr_t)buf + 0x80000;
			a64_jit_thread(&jt, NULL);
			const uint64_t s0 = a64_jstat.steps;
			const double t0 = now();
			run((uint64_t)(uintptr_t)p);
			const double t1 = (now() - t0) / (N * U);
			steps = a64_jstat.steps - s0;
			if (!t)
				bytes = (size_t)(jit_ptr - j0);
			best = t1 < best ? t1 : best;
		}
		printf("命令\t%s\t%.2f\t%.1f\t%.0f\n", ins[k].name, best, (double)bytes / U, 100.0 * (double)steps / (N * U));
	}
	(void)kb;
	enum { SRC = 65536 };
	for (int k = 0; k < SRC + 64; k++)
		buf[k] = (uint8_t)((k * 2654435761u) >> 13 ^ k >> 3);
	for (unsigned k = 0; k < sizeof kn / sizeof *kn; k++) {
		double best = 1e18;
		uint64_t h = 0;
		for (int t = 0; t < 40; t++) {
			memset(buf + 0x20000, 0, 0x20000);
			a64_init(&jt.cpu);
			jt.cpu.x[0] = (uint64_t)(uintptr_t)buf + 0x20000;
			jt.cpu.x[1] = (uint64_t)(uintptr_t)buf;
			jt.cpu.x[2] = SRC;
			code[0x8000 / 4] = 0xd4000001; /* 戻り先 */
			jt.cpu.x[30] = (uint64_t)(uintptr_t)(code + 0x8000 / 4);
			jt.cpu.sp = (uint64_t)(uintptr_t)buf + 0x80000;
			if (!t)
				a64_jit_reset();
			a64_jit_thread(&jt, NULL);
			const double t0 = now();
			run((uint64_t)(uintptr_t)(code + 0x10000 / 4 + k));
			const double t1 = now() - t0;
			best = t1 < best ? t1 : best;
		}
		h = jt.cpu.x[0] + 0xcbf29ce484222325ull;
		for (int j = 0; j < 0x20000; j++)
			h = (h ^ buf[0x20000 + j]) * 0x100000001b3ull;
		printf("計算\t%s\t%.2f\t%016llx\n", kn[k], best / 1000, (unsigned long long)h);
	}
	return 0;
}