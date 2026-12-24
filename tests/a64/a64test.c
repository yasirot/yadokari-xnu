/*
 * SPDX-License-Identifier: MIT
 *
 * arm64 のインタプリタ (src/a64) の答え合わせ: arm64 でビルドした cases.c (ELF) を決まった番地に置き、同じ入力をネイティブの cases.c にも
 * 入れて、戻り値、512 バイトのメモリ、呼び出しの決まり (x19〜x29、SP、d8〜d15) を比べる。
 *   a64test.exe <ELF> [回数] [名前の頭]      環境変数 A64_JIT=<KB> なら JIT (src/a64/jit.c) で走らせる。<KB> は
 *                                           コードの置き場の大きさ (小さくすると、使い切った時の道を通る)。A64_AOT=<ファイル> で AOT も使う
 *                                           (A64_DSC_OUT、A64_DSC: 共有キャッシュの分のファイルの形。main の中の説明)
 *   a64test.exe --diff [回数] [種]          でたらめな命令の並びを、インタプリタと JIT で走らせて比べる
 */
#include "../../src/a64/a64.h"
#include "../../src/a64/jit.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>

typedef uint64_t (*casefn)(uint64_t, uint64_t, uint64_t, uint8_t *);
extern const casefn a64_cases[], a64_ops[];
extern const char *const a64_names[], *const a64_opnames[];

static uint64_t seed = 0x1234567;
static uint64_t rnd(void)
{
	seed ^= seed << 13;
	seed ^= seed >> 7;
	seed ^= seed << 17;
	return seed * 0x2545f4914f6cdd1dull;
}
/* 境目の値を混ぜる */
static uint64_t val(void)
{
	static const uint64_t edge[] = {
		0, 1, 2, 31, 32, 63, 64, 0x7f, 0x80, 0xff, 0x7fff, 0x8000, 0xffff, 0x7fffffff, 0x80000000, 0xffffffff, 0x100000000ull, 0x7fffffffffffffffull,
		0x8000000000000000ull, ~0ull, ~0ull - 1, 0x3ff0000000000000ull, 0xbff0000000000000ull, 0x7ff0000000000000ull, 0xfff0000000000000ull, 0x7ff8000000000000ull, 0x7ff0000000000001ull,
		0x3f800000, 0xbf800000, 0x7f800000, 0xff800000, 0x7fc00000, 0x7f800001, 0x00800000, 0x007fffff, 0x0010000000000000ull, 0x000fffffffffffffull, 0x43e0000000000000ull, 0x41dfffffffc00000ull, 0x3fe0000000000000ull, 0x4004000000000000ull, 0x4f000000, 0x5f000000, 0x3f000000, 0x40200000};
	uint64_t r = rnd();
	switch (r & 7) {
	case 0: return edge[(r >> 8) % (sizeof edge / sizeof *edge)];
	case 1: return (uint64_t)(int64_t)(int8_t)(r >> 8);
	case 2: return r >> 8 & 0xffffffff;
	case 3: return 0x3c00000000000000ull + (rnd() >> 4) % 0x0800000000000000ull; /* ほどよい大きさの倍精度 */
	case 4: return 0x3c000000u + (uint32_t)(rnd() >> 8) % 0x08000000u;           /* 単精度 */
	default: return rnd();
	}
}

static uint64_t tabs[2]; /* arm の側の a64_cases と a64_ops の番地 */
/*
 * A64_PM=1: 先に変換する道具 (aottool.c) と同じく、入口の印を付けて、ページをまとめて 1 つのブロックに変換させる (jit.h の a64_jit_cut)。
 * 印は、実行できるセグメントの全部から。A64_PM=<2 以上> は、まとめる命令の数の上限 (数の限りで切る道と、切った続きのブロックを通す)
 */
static struct {
	uint64_t va, size;
} xseg[8];
static int nxseg;
static uint8_t *pm_bits, *pm_calls; /* pm_calls: そのうち、BL の先 (a64_jit_cut のビット 1)。A64_BB か A64_DSC_OUT の時だけ付ける (道具が、共有キャッシュの分のファイルを作る時の形) */
static uint64_t pm_lo, pm_hi, pm_skip = ~0ull;
static int pm_in(uint64_t pc)
{
	if ((pc & ~0xfffull) == pm_skip)
		return 0;
	for (int k = 0; k < nxseg; k++)
		if (pc - xseg[k].va < xseg[k].size)
			return 1;
	return 0;
}
static int pm_cut(uint64_t pc)
{
	if (pc < pm_lo || pc >= pm_hi || (pc & ~0xfffull) == pm_skip)
		return 0;
	return (pm_bits[(pc - pm_lo) / 32] >> ((pc - pm_lo) / 4 & 7) & 1) | (pm_calls[(pc - pm_lo) / 32] >> ((pc - pm_lo) / 4 & 7) & 1) << 1;
}
static int pm_canlink(uint64_t pc)
{
	return (pm_cut(pc) & 1) != 0;
}
static void pm_mark(uint64_t pc, int call)
{
	if (!pm_in(pc))
		return;
	pm_bits[(pc - pm_lo) / 32] |= (uint8_t)(1u << ((pc - pm_lo) / 4 & 7));
	if (call && (getenv("A64_BB") || getenv("A64_DSC_OUT") || getenv("A64_DMAP_OUT") || getenv("A64_BMAP_OUT") || getenv("A64_IMAP_OUT")))
		pm_calls[(pc - pm_lo) / 32] |= (uint8_t)(1u << ((pc - pm_lo) / 4 & 7));
}
static void pm_on(void)
{
	if (!nxseg)
		return;
	pm_lo = ~0ull;
	for (int k = 0; k < nxseg; k++) {
		pm_lo = xseg[k].va < pm_lo ? xseg[k].va : pm_lo;
		pm_hi = xseg[k].va + xseg[k].size > pm_hi ? xseg[k].va + xseg[k].size : pm_hi;
	}
	pm_lo &= ~0xfffull;
	if (getenv("A64_DMAP_SKIP"))
		pm_skip = pm_lo + (uint64_t)strtoull(getenv("A64_DMAP_SKIP"), NULL, 0) * 4096;
	pm_bits = calloc(2, (size_t)((pm_hi - pm_lo) / 32 + 64));
	pm_calls = pm_bits + (pm_hi - pm_lo) / 32 + 64;
	for (int k = 0; k < nxseg; k++)
		a64_jit_scan((const uint8_t *)(uintptr_t)xseg[k].va, xseg[k].va, xseg[k].size, pm_mark, pm_in);
	a64_jit_cut = pm_cut;
	if (getenv("A64_DMAP_OUT") || getenv("A64_BMAP_OUT") || getenv("A64_IMAP_OUT"))
		a64_jit_canlink = pm_canlink;
	a64_jit_pmax = (unsigned)atoi(getenv("A64_PM")) > 1 ? (unsigned)atoi(getenv("A64_PM")) : 0; /* A64_PM=<2 以上>: まとめる命令の数の上限 */
}
static int load(const char *path)
{
	FILE *f = fopen(path, "rb");
	if (!f)
		return -1;
	static uint8_t img[4 << 20];
	size_t n = fread(img, 1, sizeof img, f);
	fclose(f);
	uint64_t phoff, shoff;
	uint16_t phn, shn;
	memcpy(&phoff, img + 32, 8);
	memcpy(&shoff, img + 40, 8);
	memcpy(&phn, img + 56, 2);
	memcpy(&shn, img + 60, 2);
	if (n < 64 || memcmp(img, "\177ELF", 4))
		return -1;
	for (int k = 0; k < phn; k++) {
		uint8_t *p = img + phoff + 56 * k;
		uint32_t type;
		uint64_t off, va, fsz, msz;
		memcpy(&type, p, 4);
		memcpy(&off, p + 8, 8);
		memcpy(&va, p + 16, 8);
		memcpy(&fsz, p + 32, 8);
		memcpy(&msz, p + 40, 8);
		if (type != 1 || !msz)
			continue;
		uint64_t lo = va & ~0xffffull, hi = (va + msz + 0xffff) & ~0xffffull;
		for (uint64_t a = lo; a < hi; a += 0x10000)
			if (!VirtualAlloc((void *)(uintptr_t)a, 0x10000, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE) && GetLastError() != ERROR_INVALID_ADDRESS)
				return -2;
		memcpy((void *)(uintptr_t)va, img + off, fsz);
		uint32_t flags;
		memcpy(&flags, p + 4, 4);
		if ((flags & 1) && nxseg < 8) {
			xseg[nxseg].va = va;
			xseg[nxseg++].size = fsz & ~3ull;
		}
	}
	for (int k = 0; k < shn; k++) {
		uint8_t *s = img + shoff + 64 * k;
		uint32_t type, link;
		uint64_t off, size, stroff;
		memcpy(&type, s + 4, 4);
		memcpy(&off, s + 24, 8);
		memcpy(&size, s + 32, 8);
		memcpy(&link, s + 40, 4);
		if (type != 2)
			continue;
		memcpy(&stroff, img + shoff + 64 * link + 24, 8);
		for (uint64_t o = off; o < off + size; o += 24) {
			uint32_t nm;
			memcpy(&nm, img + o, 4);
			if (!strcmp((char *)img + stroff + nm, "a64_cases"))
				memcpy(&tabs[0], img + o + 8, 8);
			if (!strcmp((char *)img + stroff + nm, "a64_ops"))
				memcpy(&tabs[1], img + o + 8, 8);
		}
	}
	return tabs[0] && tabs[1] ? 0 : -3;
}

/* --- 止まり方と、でたらめな命令 --- */
static struct a64_cpu fc;
static struct a64_jthr jt;
static void *fj[5];
static volatile int armed;
static void landing(void)
{
	__builtin_longjmp(fj, 1);
}
/* 変換したコードが特権命令で知らせた所 (jit.h の a64_jit_priv: 戻り番地の積みすぎ、捨てたコードへの戻り)。ydkproc では main.c の VEH が同じことをする。on_fault も先にこれを呼ぶ */
static LONG CALLBACK on_ras(EXCEPTION_POINTERS *e)
{
	const DWORD code = e->ExceptionRecord->ExceptionCode;
	if ((code == EXCEPTION_PRIV_INSTRUCTION || (code == EXCEPTION_ACCESS_VIOLATION && e->ExceptionRecord->ExceptionInformation[1] == UINT64_MAX)) &&
	    a64_jit_priv(&jt, e->ContextRecord))
		return EXCEPTION_CONTINUE_EXECUTION;
	return EXCEPTION_CONTINUE_SEARCH;
}
/*
 * どの受け手も受けなかった例外: このまま落ちる。落ち方を書いておく (2026-12-19 に、--diff が何も出さずに落ち、--stops が Segmentation fault で落ちたことが
 * 1 回ずつあった。どちらも、やり直すと出ない)。main の頭で、受け手の並びの終わりに入れる
 */
static DWORD main_tid;
static LONG CALLBACK on_last(EXCEPTION_POINTERS *e)
{
	const EXCEPTION_RECORD *r = e->ExceptionRecord;
	const CONTEXT *x = e->ContextRecord;
	if (r->ExceptionCode >> 28 != 0xc)
		return EXCEPTION_CONTINUE_SEARCH;
	printf("NG 受けない例外 %#lx: rip %#llx (exe %#llx、JIT +%#llx)、番地 %#llx (種類 %llu)、armed %d、in_jit %d、rsp %#llx rbp %#llx rax %#llx、pc %#llx、命令 %08x、スレッド %lu (main %lu)\n",
	       (unsigned long)r->ExceptionCode, (unsigned long long)x->Rip, 0x140000000ull + x->Rip - (uintptr_t)GetModuleHandleA(NULL), (unsigned long long)(x->Rip - a64_jit_base()),
	       (unsigned long long)(r->NumberParameters > 1 ? r->ExceptionInformation[1] : 0), (unsigned long long)(r->NumberParameters > 0 ? r->ExceptionInformation[0] : 0), armed, jt.in_jit,
	       (unsigned long long)x->Rsp, (unsigned long long)x->Rbp, (unsigned long long)x->Rax, (unsigned long long)jt.cpu.pc, fc.insn, (unsigned long)GetCurrentThreadId(), (unsigned long)main_tid);
	uint8_t by[32] = {0};
	SIZE_T got = 0;
	ReadProcessMemory(GetCurrentProcess(), (const void *)(uintptr_t)(x->Rip - 16), by, sizeof by, &got);
	printf("  rip - 16 から:");
	for (SIZE_T k = 0; k < got; k++)
		printf(" %02x", by[k]);
	printf("\n");
	fflush(stdout);
	return EXCEPTION_CONTINUE_SEARCH;
}
static uint64_t fault_at; /* 最後のフォルトの番地 */
static LONG CALLBACK on_fault(EXCEPTION_POINTERS *e)
{
	if (on_ras(e) == EXCEPTION_CONTINUE_EXECUTION)
		return EXCEPTION_CONTINUE_EXECUTION;
	if (e->ExceptionRecord->ExceptionCode == EXCEPTION_ILLEGAL_INSTRUCTION) {
		printf("NG 未定義の動作: 命令 %08x、場所 %#llx (addr2line -e a64fuzz.exe)\n", fc.insn,
		       0x140000000ull + e->ContextRecord->Rip - (uintptr_t)GetModuleHandleA(NULL));
		/* 変換したコードの中なら、手がかりを (めったに出ないので、出た時に分かるように) */
		const CONTEXT *x = e->ContextRecord;
		uint8_t by[32] = {0};
		SIZE_T got = 0;
		ReadProcessMemory(GetCurrentProcess(), (const void *)(uintptr_t)(x->Rip - 16), by, sizeof by, &got);
		printf("  rip %#llx (JIT +%#llx) in_jit %d rsp %#llx rbp %#llx rax %#llx rcx %#llx rdx %#llx、pc %#llx、jt %p、ras_base %#llx\n  rip - 16 から:", (unsigned long long)x->Rip,
		       (unsigned long long)(x->Rip - a64_jit_base()), jt.in_jit, (unsigned long long)x->Rsp, (unsigned long long)x->Rbp, (unsigned long long)x->Rax, (unsigned long long)x->Rcx,
		       (unsigned long long)x->Rdx, (unsigned long long)jt.cpu.pc, (void *)&jt, (unsigned long long)jt.ras_base);
		for (SIZE_T k = 0; k < got; k++)
			printf(" %02x", by[k]);
		printf("\n  rsp から:");
		uint64_t st[8] = {0};
		got = 0;
		ReadProcessMemory(GetCurrentProcess(), (const void *)(uintptr_t)x->Rsp, st, sizeof st, &got);
		for (SIZE_T k = 0; k < got / 8; k++)
			printf(" %#llx", (unsigned long long)st[k]);
		printf("\n");
		fflush(stdout);
		ExitProcess(1);
	}
	if (!armed || e->ExceptionRecord->ExceptionCode != EXCEPTION_ACCESS_VIOLATION)
		return EXCEPTION_CONTINUE_SEARCH;
	if (jt.in_jit && e->ExceptionRecord->ExceptionInformation[1] == UINT64_MAX && a64_jit_tbi(&jt, e->ContextRecord))
		return EXCEPTION_CONTINUE_EXECUTION; /* 印の付いた番地 (TBI) */
	armed = 0;
	fault_at = e->ExceptionRecord->ExceptionInformation[1];
	if (getenv("A64_FAULT"))
		printf("フォルト: rip %#llx (exe %#llx、JIT +%#llx) 番地 %#llx rsp %#llx rax %#llx rbp %#llx\n", (unsigned long long)e->ContextRecord->Rip, 0x140000000ull + e->ContextRecord->Rip - (uintptr_t)GetModuleHandleA(NULL),
		       (unsigned long long)(e->ContextRecord->Rip - a64_jit_base()), (unsigned long long)e->ExceptionRecord->ExceptionInformation[1], (unsigned long long)e->ContextRecord->Rsp, (unsigned long long)e->ContextRecord->Rax, (unsigned long long)e->ContextRecord->Rbp);
	if (jt.in_jit)
		a64_jit_fault(&jt, e->ContextRecord);
	e->ContextRecord->Rip = (DWORD64)(uintptr_t)landing;
	e->ContextRecord->Rsp = (e->ContextRecord->Rsp & ~15ull) - 256 - 8;
	return EXCEPTION_CONTINUE_EXECUTION;
}
/* 1 命令を走らせる。メモリのフォルトなら -1 */
static __attribute__((noinline)) int guarded(void)
{
	if (__builtin_setjmp(fj))
		return -1;
	armed = 1;
	int r = a64_step(&fc);
	armed = 0;
	return r;
}
static int stops(uint64_t nfuzz)
{
	int bad = 0;
	AddVectoredExceptionHandler(1, on_fault);
	static uint32_t code[4];
	/*
	 * 離れた所に置く (--diff の dmem と同じ)。前は場所を任せていて、ヒープのすぐ隣になることがあった: でたらめな命令が「page + 番号のレジスタ」に書くと
	 * ヒープを壊し、終わりの片付け (C ランタイムがファイルの表をたどる所) で落ちた (2026-12-19。答えは「違い 0」まで出ていた)
	 */
	uint8_t *page = VirtualAlloc((void *)0x5b0000000000ull, 0x20000, MEM_RESERVE, PAGE_NOACCESS);
	if (!page || !VirtualAlloc(page, 0x10000, MEM_COMMIT, PAGE_READWRITE)) { /* 後ろの 64KB は無い所 */
		printf("NG 止まり方: メモリを取れない (%lu)\n", (unsigned long)GetLastError());
		return 1;
	}
	static const struct { uint32_t insn; int want, pcoff; const char *what; } t[] = {
		{0xd4001001, A64_SVC, 4, "svc #0x80"}, {0xd4200020, A64_BRK, 0, "brk #1"}, {0x00000000, A64_UNDEF, 0, "udf"}, {0x04200000, A64_UNDEF, 0, "SVE"}, {0xd503201f, A64_OK, 4, "nop"},
		{0xd69f03e0, A64_UNDEF, 0, "eret"}, {0xd5384240, A64_UNDEF, 0, "mrs CurrentEL"}, {0x2e42fc20, A64_UNDEF, 0, "bfdot"}, {0x4e82a420, A64_UNDEF, 0, "smmla"}, {0x1ac03000, A64_UNDEF, 0, "pacga の 32 ビット"},
		{0xa9400440, -1, 0, "ldp の 2 つ目が無い所"}, {0xa8c10440, -1, 0, "ldp の後で足す形"}, {0xf8408c40, -1, 0, "ldr の先に足す形"}, {0x4cdf2040, -1, 0, "ld1 4 本"}, {0xa9000440, -1, 0, "stp"}};
	for (unsigned k = 0; k < sizeof t / sizeof *t; k++) {
		a64_init(&fc);
		for (int r = 0; r < 31; r++)
			fc.x[r] = 0x1111111111111111ull * (r & 15);
		for (int r = 0; r < 32; r++)
			fc.v[r].d[0] = fc.v[r].d[1] = 0x77 + r;
		fc.x[2] = (uint64_t)(uintptr_t)page + 0x10000 - 8;
		fc.sp = (uint64_t)(uintptr_t)page + 0x8000;
		fc.pc = (uint64_t)(uintptr_t)code;
		code[0] = t[k].insn;
		struct a64_cpu was = fc;
		int r = guarded();
		was.insn = fc.insn;
		was.pc += t[k].pcoff;
		if (r != t[k].want || memcmp(&was, &fc, sizeof fc)) {
			printf("NG 止まり方: %s: %d (正しくは %d)、状態 %s\n", t[k].what, r, t[k].want, memcmp(&was, &fc, sizeof fc) ? "変わった" : "同じ");
			bad++;
		}
	}
	fc.pc = (uint64_t)(uintptr_t)code + 2;
	if (a64_step(&fc) != A64_ALIGN)
		printf("NG 止まり方: 揃っていない pc\n"), bad++;
	/* でたらめな命令: ホストごと落ちない、書いてよい所の外に書かない、知らない命令とフォルトで状態が変わらない */
	uint64_t n[3] = {0};
	memset(page, 0, 0x10000);
	for (uint64_t k = 0; k < nfuzz; k++) {
		uint32_t i = (uint32_t)(rnd() >> 32);
		if (k & 1) /* 半分は、データ処理とメモリの形に寄せる */
			i = (i & 0xe1ffffffu) | (uint32_t[]){0x0au, 0x1au, 0x0eu, 0x0cu, 0x1eu, 0x08u, 0x18u, 0x1cu}[rnd() >> 61] << 24;
		for (int r = 0; r < 31; r++)
			fc.x[r] = r & 1 ? (uint64_t)(uintptr_t)page + (rnd() >> 49 & ~15ull) : rnd() >> (rnd() & 63);
		fc.sp = (uint64_t)(uintptr_t)page + 0x8000;
		fc.pc = (uint64_t)(uintptr_t)code;
		fc.fpcr = k % 16 ? 0 : (uint32_t)rnd() & 0x03c00000u;
		code[0] = i;
		struct a64_cpu was = fc;
		int r = guarded();
		was.insn = fc.insn;
		n[r == A64_OK ? 0 : r == -1 ? 1 : 2]++;
		if (r > A64_LIMIT || ((r == A64_UNDEF || r == -1 || r == A64_BRK) && (was.fpsr = fc.fpsr, memcmp(&was, &fc, sizeof fc)))) {
			printf("NG でたらめ: 命令 %08x: %d、状態が変わった\n", i, r);
			if (++bad > 10)
				break;
		}
	}
	printf("止まり方 %d 種、でたらめな命令 %llu 個 (動いた %llu、フォルト %llu、知らない・止まる %llu)、違い %d\n", (int)(sizeof t / sizeof *t) + 1, (unsigned long long)nfuzz, (unsigned long long)n[0], (unsigned long long)n[1], (unsigned long long)n[2], bad);
	return bad;
}

/*
 * --- インタプリタと JIT の突き合わせ ---
 * 命令を 1〜10 個並べ (途中に前向きの条件分岐、終わりは brk)、同じ状態とメモリから両方で走らせて、レジスタ、フラグ、メモリを比べる。
 * 奇数番のレジスタと SP はメモリを指し、そのうちのいくつかは無いページの手前を指す (フォルトの時の状態も比べる)
 */
#define DMEM 0x4000
static uint8_t *dmem;
/*
 * JIT が直に変換する NEON、浮動小数点、CRC32、LD2〜LD4 の形。free の 1 のビット (レジスタの欄も) をでたらめにする。でたらめな命令だけだと、ここの多くは
 * めったに出ない (2026-12-25)
 */
static const struct { uint32_t base, free; } hot[] = {
	{0x0e20c400, 0x60ffffff & ~0x20fc00u}, {0x0e20f400, 0x60ffffff & ~0x20fc00u}, {0x0e20f400, 0x60ffffff & ~0x20fc00u}, /* FMAXNM、FMAX と隣どうし */
	{0x0e20d400, 0x60ffffff & ~0x20fc00u}, {0x0e20dc00, 0x60ffffff & ~0x20fc00u}, {0x0e20fc00, 0x60ffffff & ~0x20fc00u}, /* FADD / FADDP / FABD、FMUL / FMULX、FRECPS / FRSQRTS / FDIV */
	{0x0e20e400, 0x60ffffff & ~0x20fc00u}, {0x2e20ec00, 0x40ffffff & ~0x20fc00u}, {0x0e20cc00, 0x40ffffff & ~0x20fc00u}, /* FCMxx、FACxx、FMLA */
	{0x5e20c400, 0x20ffffff & ~0x20c400u}, {0x5e20c400, 0x20ffffff & ~0x20c400u}, /* スカラーの 3 つ */
	{0x0f801000, 0x60ffffff & ~0x803400u}, {0x5f801000, 0x20ffffff & ~0x803400u}, /* FMUL、FMLA、FMULX の要素 */
	{0x0e218800, 0x60c073ff & ~0x000c00u}, {0x0e218800, 0x60c073ff & ~0x000c00u}, {0x0e218800, 0x60c073ff & ~0x000c00u}, /* FRINT、FCVT、SCVTF (0x18〜0x1f) */
	{0x5e218800, 0x20c073ff & ~0x000c00u}, {0x0ea0c800, 0x604033ff & ~0x000c00u}, {0x5ea0c800, 0x204033ff & ~0x000c00u}, /* スカラー、0 と比べる */
	{0x0e216800, 0x60c013ff}, {0x2e30c800, 0x40c033ff}, {0x7e30c800, 0x00c033ff}, {0x7e30d800, 0x004003ff}, /* FCVTN / FCVTL、FMAXV、FMAXP、FADDP のスカラー */
	{0x0f00e400, 0x607f03ff}, {0x0f00fc00, 0x607f03ff}, {0x5f00e400, 0x207f1bff}, /* 固定小数点 */
	{0x1e204800, 0x00df33ff}, {0x1e204800, 0x00df33ff}, {0x1e204000, 0x00df83ff}, {0x1e200000, 0x80df03ff}, {0x1e180000, 0x80c1ffff}, {0x1ee24000, 0x000083ff}, {0x1e23c000, 0x000003ff}, /* スカラー: FMAX の仲間、FRINT、→ 整数 */
	{0x0c000000, 0x4040cfff}, {0x0c000000, 0x4040cfff}, {0x0c800000, 0x405fcfff}, {0x0c000000, 0x40400fff}, {0x0c004000, 0x40400fff}, {0x0c008000, 0x40400fff}, /* LD2〜LD4 */
	{0x0d000000, 0x4060ffff}, {0x0d800000, 0x407fffff}, {0x0d40c000, 0x40202fff}, {0x0dc0c000, 0x403f2fff}, /* レーン、LDnR */
	{0x0e20b400, 0x60dfffff & ~0x00fc00u}, {0x0f00c000, 0x40ff1bff}, {0x5e20b400, 0x20dfffff & ~0x00fc00u}, /* SQDMULH */
	{0x0e209400, 0x601f0bff}, {0x0e204400, 0x60df0bff & ~0x000800u}, {0x2e204800, 0x40c003ff}, {0x2e605800, 0x400003ff}, /* MLA / MUL .16B、SSHL / USHL、CLZ、RBIT */
	{0x0f000400, 0x607f33ff}, {0x0f080400, 0x600733ff}, {0x2f004400, 0x407f13ff}, {0x2f084400, 0x400713ff}, /* SSHR、SRI、SLI */
	{0x1ac04000, 0x001f1fff}, {0x9ac04c00, 0x001f13ff}, {0x1ac04000, 0x001f0fff}, {0x19000000, 0xc01ff3ff}, /* CRC32、STLUR */
	{0x0e809400, 0x601f03ff}, {0x0f80e000, 0x603f0bff}, {0x0e401400, 0x609f03ff}, {0x2e401c00, 0x401f03ff}, {0x0f009000, 0x403f0bff}, /* SDOT、半精度 */
};
static uint32_t pick(void)
{
	if (rnd() >> 63) {
		const uint64_t h = rnd();
		const uint32_t k = (uint32_t)(h >> 40) % (sizeof hot / sizeof *hot);
		return (hot[k].base & ~hot[k].free) | ((uint32_t)h & hot[k].free);
	}
	static const uint8_t grp[16] = {0x11, 0x12, 0x13, 0x0b, 0x0a, 0x1a, 0x1b, 0x0b, 0x38, 0x39, 0x29, 0x0e, 0x0f, 0x1e, 0x1f, 0x0c};
	uint64_t r = rnd();
	uint32_t i = (uint32_t)(r >> 32);
	switch (r & 15) {
	case 0: return i & 1 ? i : i & 2 ? 0x5e004000 | (i >> 5 & 0x1f3fff) : 0x5e282800 | (i >> 5 & 0x3ff); /* 半分は SHA-256 */
	case 1: return (i & 0xfff00000) >> 20 == 0 ? i : 0x1a800000 | (i & 0xc0ffffff & ~0x00000800u) | 0; /* CSEL の仲間 */
	case 2: return 0x7a400000 | (i & 0xc01ffbef); /* CCMP、CCMN */
	case 3: return 0x1e202000 | (i & 0x00dffc1f & ~0x7c00u) | (i & 0x3e0);    /* FCMP */
	case 4: return 0x1e200c00 | (i & 0x00dff3ff);                             /* FCSEL */
	case 5: return 0x1e200400 | (i & 0x00dff3ff);                             /* FCCMP */
	case 6: return 0x6b00001f | (i & 0x80df03e0) | (i & 0x1f0000);            /* CMP */
	case 7: return 0x0e200400 | (i & 0xb0fffbff);                             /* NEON の同じ形の 3 つ */
	case 8: return 0x0e200800 | (i & 0xb0fff3ff & ~0x001e0000u) | (i & 0x00100000 ? 0x00100000 : 0); /* 2 つ、まとめ */
	case 9: return 0x0f000400 | (i & 0xb07ffbff);                             /* 即値のシフト */
	case 10: return 0x38000000 | (i & 0xc7ffffff & ~0x04000000u);             /* 読み書き */
	default: return (i & 0xe0ffffffu) | (uint32_t)(grp[i >> 24 & 15] & 0x1f) << 24;
	}
}
static int skip_insn(uint32_t i)
{
	if ((i & 0xfff80000) == 0xd5380000) /* 読むたびに変わるもの */
		return 1;
	if ((i & 0xffffff00) == 0xd53be000)
		return 1;
	return 0;
}
/* 0〜: 止まり方、-1: フォルト */
static __attribute__((noinline)) int guarded_run(int jit)
{
	if (__builtin_setjmp(fj)) {
		if (jit)
			a64_jit_abandon(&jt);
		return -1;
	}
	armed = 1;
	int r;
	do
		r = jit ? a64_jit_run(&jt) : a64_run(&fc, 100000);
	while (r == A64_LIMIT);
	armed = 0;
	return r;
}
/* --diff で A64_PM=1 の時: 今の並びの中の分岐の先を入口にして、まとめた形 (中の入口、作る時に結ぶ分岐、入口の手前でフラグを揃える所) で変換させる */
static uint64_t dpm_lo, dpm_bits;
static uint32_t dpm_n;
static int dpm_in(uint64_t pc)
{
	return pc - dpm_lo < 4ull * dpm_n;
}
static int dpm_cut(uint64_t pc)
{
	return dpm_in(pc) && (dpm_bits >> ((pc - dpm_lo) / 4) & 1);
}
static void dpm_mark(uint64_t pc, int call)
{
	(void)call; /* この突き合わせは BL を作らない */
	dpm_bits |= 1ull << ((pc - dpm_lo) / 4);
}
static int diff(uint64_t count)
{
	const int dpm = getenv("A64_PM") != NULL;
	AddVectoredExceptionHandler(1, on_fault);
	if (!a64_jit_init(0, (size_t)512 << 20)) {
		printf("JIT を始められない\n");
		return 1;
	}
	a64_jit_thread(&jt, NULL);
	a64_jit_count = 1;
	/* 計算した番地がほかの割り当て (JIT の帳簿など) に当たらないように、離れた所に */
	uint8_t *res = VirtualAlloc((void *)0x5a0000000000ull, 0x40000, MEM_RESERVE, PAGE_NOACCESS);
	dmem = res + 0x10000;
	enum { CODE = 1 << 20 };
	uint32_t *code = VirtualAlloc(NULL, CODE, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
	if (!res || !VirtualAlloc(dmem, DMEM, MEM_COMMIT, PAGE_READWRITE) || !code) {
		printf("メモリを取れない (%lu)\n", (unsigned long)GetLastError());
		return 1;
	}
	if (getenv("A64_BB")) /* ゲストの番地を基点から作る形で (main の所の説明)。基点は、並びを置く所の頭から 8 分の 1 (その手前は届かないので、movabs の形も通る) */
		a64_jit_bbase((uint64_t)(uintptr_t)code + CODE / 8 + 1, 1);
	static uint8_t m0[DMEM], mi[DMEM];
	int bad = 0;
	uint64_t nf = 0, ni = 0, nfp = 0, noise = 0;
	uint32_t at = CODE;
	for (uint64_t n = 0; n < count && bad < 12; n++) {
		if (at + 64 > CODE / 4) {
			a64_jit_reset();
			for (uint32_t k = 0; k < CODE / 4; k++)
				code[k] = 0xd4200000;
			at = 0;
			for (int k = 0; k < DMEM / 8; k++) {
				uint64_t v = val();
				memcpy(m0 + 8 * k, &v, 8);
			}
			if (!n) {
				/*
				 * 置き場を空にした直後の最初のブロックが BRK で始まる時 (その 1 バイトがコードの置き場のちょうど頭に来る)。前は a64_jit_priv が
				 * 頭の 2 バイトを断っていて、受けない例外 (0xC0000096) で落ちた (2026-12-19、6 本に 1 本ほど)
				 */
				a64_init(&jt.cpu);
				jt.cpu.pc = (uint64_t)(uintptr_t)code;
				jt.cpu.sp = (uint64_t)(uintptr_t)dmem + 4096;
				a64_jit_thread(&jt, NULL);
				const int rb = guarded_run(1);
				if (rb != A64_BRK || jt.cpu.pc != (uint64_t)(uintptr_t)code) {
					printf("NG 置き場の頭の BRK: %d (正しくは %d)、pc %+lld\n", rb, A64_BRK, (long long)(jt.cpu.pc - (uint64_t)(uintptr_t)code));
					bad++;
				}
				a64_jit_reset();
			}
		}
		uint32_t *p = code + at, len = 1 + (uint32_t)(rnd() >> 40) % 10;
		static struct a64_cpu init;
		a64_init(&init);
		for (int r = 0; r < 31; r++)
			init.x[r] = r & 1 ? (uint64_t)(uintptr_t)dmem + 1024 + (rnd() >> 40) % (DMEM - 2048) : val();
		if (!(rnd() >> 60)) /* 無いページの手前 */
			init.x[1 + 2 * ((rnd() >> 40) % 15)] = (uint64_t)(uintptr_t)dmem + DMEM - (rnd() >> 40) % (rnd() >> 63 ? 20 : 72);
		if (!(rnd() >> 60)) /* 無いページから始まる */
			init.x[1 + 2 * ((rnd() >> 40) % 15)] = (uint64_t)(uintptr_t)dmem - 1 - (rnd() >> 40) % 70;
		if (!(rnd() >> 61)) /* 番号のレジスタ: 小さい数 */
			for (int r = 0; r < 31; r += 2)
				init.x[r] = (uint64_t)((int64_t)(rnd() >> 40) % 512 - 256);
		init.sp = (uint64_t)(uintptr_t)dmem + 4096;
		if (!(rnd() >> 61)) { /* 番地の上の 8 ビットに印 (TBI) */
			for (int r = 1; r < 31; r += 2)
				if (rnd() >> 63)
					init.x[r] |= rnd() & 0xff00000000000000ull;
			if (!(rnd() >> 61))
				init.sp |= 0x8000000000000000ull;
		}
		for (int r = 0; r < 32; r++)
			init.v[r].d[0] = val(), init.v[r].d[1] = val();
		if (rnd() >> 62 == 0) /* 単精度の並び */
			for (int r = 0; r < 32; r++)
				for (int k = 0; k < 4; k++)
					init.v[r].s[k] = 0x3f000000u + (uint32_t)(rnd() >> 40) % 0x02000000u;
		else if (rnd() >> 62 == 0) /* 倍精度の並び (整数に近いもの、半分のちょうど、大きいもの、符号) */
			for (int r = 0; r < 32; r++)
				for (int k = 0; k < 2; k++) {
					const uint64_t z = rnd();
					double d = (double)((int64_t)z >> (20 + (z & 31))) * 0.5;
					memcpy(&init.v[r].d[k], &d, 8);
				}
		else if (rnd() >> 62 == 0) /* 単精度の、整数に近いものと半分のちょうど */
			for (int r = 0; r < 32; r++)
				for (int k = 0; k < 4; k++) {
					const uint64_t z = rnd();
					float d = (z & 0x700) ? (float)((int32_t)(z >> 32) >> (z & 31)) * 0.5f : (z & 0x800) ? -0.0f : 0.0f;
					memcpy(&init.v[r].s[k], &d, 4);
				}
		else if (rnd() >> 62 == 0) /* 半精度 */
			for (int r = 0; r < 32; r++)
				for (int k = 0; k < 8; k++)
					init.v[r].h[k] = (uint16_t)(rnd() >> 40 & 0xbfff);
		init.nzcv = (uint32_t)(rnd() >> 60) << 28;
		init.fpcr = rnd() >> 61 ? 0 : (uint32_t)rnd() & 0x03c00000u;
		init.tpidrro_el0 = 0x1234;
		for (uint32_t k = 0; k < len; k++) {
			uint32_t i;
			uint64_t r = rnd();
			if (k + 1 < len && !(r & 7)) { /* 前向きの条件分岐 */
				uint32_t to = 1 + (uint32_t)(r >> 20) % (len - k), t2 = (uint32_t)(r >> 32);
				i = (r >> 10 & 3) < 2 ? 0x54000000 | to << 5 | (t2 & 15) : (r >> 10 & 3) == 2 ? 0x34000000 | (t2 & 0x8100001f) | to << 5 : 0x36000000 | (t2 & 0x81f8001f) | to << 5;
			} else {
				for (;;) { /* インタプリタの知っている命令になるまで */
					i = pick();
					if (k + 1 < len && (i & 0x1f000000) == 0x10000000)
						continue; /* ADR の作る番地は試験のコードを指す: 後の命令に書かせない */
					/*
					 * FZ の時に入力が非正規化数だと、前から答えの違う 2 つ: FSQRT の負 (手引きは -0 で、JIT がそう。インタプリタは無効な計算) と、
					 * FJCVTZS の Z (手引きは 1 で、インタプリタがそう。JIT は 0)
					 */
					if ((init.fpcr & 1u << 24) && ((i & 0xbfbffc00) == 0x2ea1f800 || (i & 0xffbffc00) == 0x1e21c000 || (i & 0xfffffc00) == 0x1e7e0000))
						continue;
					if (skip_insn(i) || (i & 0x7c000000) == 0x14000000 || (i & 0x7c000000) == 0x34000000 || i >> 24 == 0x54 || i >> 24 == 0xd4 || i >> 25 == 0x6b)
						continue;
					fc = init;
					fc.pc = (uint64_t)(uintptr_t)(p + k);
					p[k] = i;
					memcpy(dmem, m0, 64);
					int g = guarded();
					if (g == A64_OK || (g == -1 && !(rnd() >> 60)))
						break;
				}
			}
			p[k] = i;
		}
		at += len + 1;
		if (dpm) {
			dpm_lo = (uint64_t)(uintptr_t)p;
			dpm_n = len + 1;
			dpm_bits = 0;
			a64_jit_scan((const uint8_t *)p, dpm_lo, 4ull * dpm_n, dpm_mark, dpm_in);
			a64_jit_cut = dpm_cut;
		}
		init.pc = (uint64_t)(uintptr_t)p;
		memcpy(dmem, m0, DMEM);
		fc = init;
		int ri = guarded_run(0);
		const uint64_t fa_i = fault_at;
		memcpy(mi, dmem, DMEM);
		memcpy(dmem, m0, DMEM);
		jt.cpu = init;
		a64_jit_thread(&jt, NULL);
		int rj = guarded_run(1);
		jt.cpu.icache_inval = NULL;
		jt.cpu.insn = fc.insn;
		uint32_t fi = fc.fpsr, fjit = jt.cpu.fpsr;
		if (ri == -1 && rj == -1 && fc.pc == jt.cpu.pc && (*(uint32_t *)(uintptr_t)fc.pc & 0xbe000000) == 0x0c000000 && fa_i != fault_at) {
			printf("NG フォルトの番地 %08x: %#llx / %#llx\n", *(uint32_t *)(uintptr_t)fc.pc, (unsigned long long)fa_i, (unsigned long long)fault_at);
			bad++;
		}
		fc.fpsr = jt.cpu.fpsr = 0;
		fc.ex_val[1] = jt.cpu.ex_val[1]; /* 1 つの LDXR では使わない */
		ni += len;
		nf += ri == -1;
		nfp += fi != fjit;
		if (ri == -1 && rj == -1) { /* 組の読みの 1 つ目は、フォルトの時に書いてあってもよい (手引きでは「分からない値」) */
			uint32_t i = *(uint32_t *)(uintptr_t)fc.pc;
			const uint32_t so = i >> 12 & 15;
			if ((i & 0x3a400000) == 0x28400000 || (i & 0x3b400000) == 0x29400000 || ((i & 0xbf000000) == 0x0c000000 && (so == 2 || so == 6 || so == 10))) /* LD2〜LD4 は全部を読んでから書くので、除かない */
				for (int q = 0; q < 4; q++) {
					unsigned rt = (i + (unsigned)q) & 31;
					if (i >> 26 & 1)
						jt.cpu.v[rt] = fc.v[rt];
					else if (!q && rt != 31)
						jt.cpu.x[rt] = fc.x[rt];
				}
		}
		if (ri == -1 && rj == -1 && fc.nzcv != jt.cpu.nzcv && fc.pc == jt.cpu.pc) {
			/* もう使われないフラグは、フォルトの時に違ってよい: その命令を飛ばして続けて、終わりが同じかを見る */
			struct a64_cpu f1 = fc, r1;
			uint32_t jn = jt.cpu.nzcv;
			fc.pc += 4;
			int a1 = guarded_run(0);
			r1 = fc;
			fc = f1;
			fc.nzcv = jn;
			fc.pc += 4;
			memcpy(dmem, mi, DMEM);
			int a2 = guarded_run(0);
			if (a1 == a2 && a1 != -1 && !memcmp(&r1, &fc, sizeof fc))
				jt.cpu.nzcv = f1.nzcv;
			else if (a1 == -1)
				jt.cpu.nzcv = f1.nzcv; /* 続けてもまたフォルト: ここでは決められない */
			fc = f1;
			memcpy(dmem, mi, DMEM);
		}
		/* 書きの途中のフォルトでは、手前のどこまで書いたかは違ってよい */
		int same = ri == rj && !memcmp(&fc, &jt.cpu, sizeof fc) && !memcmp(mi, dmem, ri == -1 ? DMEM - 64 : DMEM);
		if (!same) { /* 計算した番地が試験の外を触ったか: インタプリタだけでもう一度走らせて、同じにならなければ数えない */
			struct a64_cpu f1 = fc;
			static uint8_t mj[DMEM];
			memcpy(mj, dmem, DMEM);
			memcpy(dmem, m0, DMEM);
			fc = init;
			(void)guarded_run(0);
			fc.fpsr = 0;
			same = memcmp(&f1, &fc, sizeof fc) || memcmp(mi, dmem, DMEM);
			noise += same;
			fc = f1;
			memcpy(dmem, mj, DMEM);
		}
		if (!same || (fi & ~fjit & 3) || ((fi ^ fjit) & 1u << 27)) {
			bad++;
			printf("NG %llu: 止まり方 %d / %d、fpsr %x / %x、fpcr %x\n", (unsigned long long)n, ri, rj, fi, fjit, init.fpcr);
			for (uint32_t k = 0; k < len; k++)
				printf("  %s%08x\n", (uint64_t)(uintptr_t)(p + k) == fc.pc ? "→ " : "   ", p[k]);
			if (fc.pc != jt.cpu.pc)
				printf("  pc +%lld / +%lld\n", (long long)(fc.pc - init.pc), (long long)(jt.cpu.pc - init.pc));
			if (fc.nzcv != jt.cpu.nzcv)
				printf("  nzcv %08x / %08x (初め %08x)\n", fc.nzcv, jt.cpu.nzcv, init.nzcv);
			for (int r = 0; r < 32; r++) {
				if ((r < 31 ? fc.x[r] : fc.sp) != (r < 31 ? jt.cpu.x[r] : jt.cpu.sp))
					printf("  x%d %#llx / %#llx (初め %#llx)\n", r, (unsigned long long)(r < 31 ? fc.x[r] : fc.sp), (unsigned long long)(r < 31 ? jt.cpu.x[r] : jt.cpu.sp), (unsigned long long)(r < 31 ? init.x[r] : init.sp));
				if (memcmp(&fc.v[r], &jt.cpu.v[r], 16))
					printf("  v%d %016llx%016llx / %016llx%016llx (初め %016llx%016llx)\n", r, (unsigned long long)fc.v[r].d[1], (unsigned long long)fc.v[r].d[0],
					       (unsigned long long)jt.cpu.v[r].d[1], (unsigned long long)jt.cpu.v[r].d[0], (unsigned long long)init.v[r].d[1], (unsigned long long)init.v[r].d[0]);
			}
			for (int k = 0; k < DMEM; k++)
				if (mi[k] != dmem[k]) {
					printf("  メモリ +%#x %02x / %02x\n", k, mi[k], dmem[k]);
					break;
				}
		}
	}
	printf("突き合わせ: 並び %llu、命令 %llu、フォルト %llu、fpsr の違い %llu、外を触った %llu、違い %d\n", (unsigned long long)count, (unsigned long long)ni, (unsigned long long)nf, (unsigned long long)nfp, (unsigned long long)noise, bad);
	if (getenv("A64_STAT"))
		a64_jit_print(stdout);
	return bad;
}

int main(int argc, char **argv)
{
	main_tid = GetCurrentThreadId();
	AddVectoredExceptionHandler(0, on_last);
	if (argc > 1 && !strcmp(argv[1], "--diff")) {
		setvbuf(stdout, NULL, _IONBF, 0);
		if (argc > 3)
			seed = strtoull(argv[3], NULL, 0) * 0x9e3779b97f4a7c15ull + 1;
		return diff(argc > 2 ? strtoull(argv[2], NULL, 0) : 300000) != 0;
	}
	const int jit = getenv("A64_JIT") ? atoi(getenv("A64_JIT")) : 0;
	static uint32_t home[2] = {0xd4200000, 0xd4200000}; /* JIT の戻り先 */
	if (argc > 1 && !strcmp(argv[1], "--stops"))
		return stops(argc > 2 ? strtoull(argv[2], NULL, 0) : 3000000) != 0;
	setvbuf(stdout, NULL, _IONBF, 0);
	int rounds = argc > 2 ? atoi(argv[2]) : 300, bad = 0, ran = 0;
	const char *only = argc > 3 ? argv[3] : "";
	int e = argc > 1 ? load(argv[1]) : -1;
	if (e) {
		printf("読み込めない (%d): %s\n", e, argc > 1 ? argv[1] : "");
		return 2;
	}
	uint8_t *stack = VirtualAlloc(NULL, 1 << 20, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
	static _Alignas(64) uint8_t in[512], na[512 + 64], ar[512 + 64];
	static struct a64_cpu cpu;
	const uint64_t ret = jit ? (uint64_t)(uintptr_t)home : 0x10; /* 戻り先。ここに来たら終わり */
	if (jit && !a64_jit_init(0, (size_t)jit << 10))
		return 2;
	AddVectoredExceptionHandler(1, on_ras);
	if (jit && getenv("A64_PM"))
		pm_on();
	/*
	 * A64_BB=1: ゲストの番地を基点から作る形 (jit.h の a64_jit_bbase。道具が共有キャッシュの分のファイルに書く形) で変換させる。基点は、実行できる所の
	 * 真ん中の 4 GB 手前に置く: 前の半分は 1 つ目の基点 (4 GB の内)、後ろの半分は 2 つ目の基点 (4〜8 GB) から作る。A64_AOT とは一緒に使わない
	 */
	if (jit && nxseg && getenv("A64_BB"))
		a64_jit_bbase(xseg[0].va + xseg[0].size / 2 + 1 - ((uint64_t)1 << 32), 1);
	if (jit && getenv("A64_AOT") && !a64_aot_open(getenv("A64_AOT"), 0)) {
		printf("AOT のファイルを開けない\n");
		return 2;
	}
	/*
	 * 共有キャッシュの分のファイルの形 (jit.h の a64_dsc_*)。試験のプログラムの実行できる所を「共有キャッシュ」に見立てる。
	 * A64_DSC_OUT=<ファイル>: 作る。A64_DSC=<ファイル>: 使う。A64_DSC_UUID=1: 違う UUID で開こうとする (使えないはず)
	 */
	uint8_t uuid[16] = {0xa6, 0x4d, 0x5c, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13};
	uint64_t dlo = ~0ull, dhi = 0;
	for (int k = 0; k < nxseg; k++) {
		dlo = xseg[k].va < dlo ? xseg[k].va : dlo;
		dhi = xseg[k].va + xseg[k].size > dhi ? xseg[k].va + xseg[k].size : dhi;
	}
	dlo &= ~0xfffull;
	const char *dout = jit && nxseg ? getenv("A64_DSC_OUT") : NULL;
	const char *dmout = jit && nxseg ? getenv("A64_DMAP_OUT") : NULL;
	const char *bmout = jit && nxseg ? getenv("A64_BMAP_OUT") : NULL;
	/*
	 * A64_IMAP_OUT=<フォルダ>、A64_IMAP=<フォルダ>: ふつうのプログラムの direct map (kind 3)。フォルダに <UUID>.dmaot と images.idx を置く。
	 * A64_FIXED=1 なら、いつも同じ番地に置く物 (kind 4。iOS シミュレーターの共有キャッシュ)
	 */
	const int fixed = getenv("A64_FIXED") != NULL;
	const char *imout = jit && nxseg ? getenv("A64_IMAP_OUT") : NULL;
	char impath[512] = "";
	if (imout) {
		int k = snprintf(impath, sizeof impath, "%s\\img\\images.idx", imout);
		const struct {
			uint64_t magic;
			uint32_t n, pad;
			uint8_t uuid[16];
			uint64_t hash;
			uint32_t npages, pad2;
		} ix = {0x31584449494d4159ull, 1, 0, {0xa6, 0x4d, 0x5c, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13}, 1, (uint32_t)((dhi - dlo + 0xfff) >> 12), 0};
		FILE *f = fopen(impath, "wb");
		if (!f || fwrite(&ix, sizeof ix, 1, f) != 1 || fclose(f))
			return 2;
		k = snprintf(impath, sizeof impath, "%s\\%s", imout, fixed ? "" : "img\\");
		for (int m = 0; m < 16; m++)
			k += snprintf(impath + k, sizeof impath - (size_t)k, "%02x", uuid[m]);
		snprintf(impath + k, sizeof impath - (size_t)k, ".dmaot");
	}
	if (dout && !a64_dsc_create(dout, uuid, dlo, (uint32_t)((dhi - dlo + 0xfff) >> 12))) {
		printf("共有キャッシュの分のファイルを作れない\n");
		return 2;
	}
	if (dmout || bmout || imout) {
		extern SRWLOCK jit_lock;
		struct jblk *jit_translate(uint64_t pc, const uint32_t *page);
		int jit_has(uint64_t pc);
		const uint32_t np = (uint32_t)((dhi - dlo + 0xfff) >> 12);
		uint64_t sig = 0;
		memcpy(&sig, (const void *)(uintptr_t)dlo, 8);
		const int okc = imout && fixed ? a64_dmap_create_fixed(impath, uuid, dlo, np) : imout ? a64_dmap_create_img(impath, uuid, dlo, np, 0, 1) : bmout ? a64_dmap_create_bin(bmout, uuid, dlo, np, 0, sig) : a64_dmap_create(dmout, uuid, dlo, np);
		if (!okc) {
			printf("direct map ファイルを作れない\n");
			return 2;
		}
		/* 実行可能セグメントの全ページ (pm_skip を除く) を変換して direct map を作る */
		for (int k = 0; k < nxseg; k++) {
			for (uint64_t pb = xseg[k].va & ~0xfffull; pb < xseg[k].va + xseg[k].size; pb += 4096) {
				if (pb == pm_skip)
					continue;
				AcquireSRWLockExclusive(&jit_lock);
				for (uint32_t w = 0; w < 1024; w++) {
					uint64_t pc = pb + 4ull * w;
					if ((pm_cut(pc) & 1) && !jit_has(pc))
						jit_translate(pc, (const uint32_t *)(uintptr_t)pb);
				}
				ReleaseSRWLockExclusive(&jit_lock);
			}
		}
		int saved = a64_dmap_save();
		int fin = saved > 0 && a64_dmap_finish();
		printf("direct map%s 作成: ページ %d、%s\n", imout ? " (img)" : bmout ? " (bin)" : "", saved, fin ? "OK" : "NG");
		return fin ? 0 : 1;
	}
	if (jit && nxseg && getenv("A64_DSC")) {
		uuid[15] ^= getenv("A64_DSC_UUID") != NULL;
		printf("共有キャッシュの分のファイル: %s\n", a64_dsc_attach(getenv("A64_DSC"), dlo, uuid) ? "開いた" : "使えない");
	}
	if (jit && nxseg && getenv("A64_DMAP")) {
		uuid[15] ^= getenv("A64_DSC_UUID") != NULL;
		a64_dmap_mode(1);
		printf("direct map: %s\n", a64_dmap_attach(getenv("A64_DMAP"), dlo, uuid) ? "開いた" : "使えない");
	}
	if (jit && nxseg && getenv("A64_BMAP")) {
		uuid[15] ^= getenv("A64_DSC_UUID") != NULL;
		a64_dmap_mode(1);
		printf("direct map (bin): %s\n", a64_dmap_bin_attach(getenv("A64_BMAP"), dlo, uuid) ? "開いた" : "使えない");
	}
	if (jit && nxseg && getenv("A64_IMAP")) {
		struct a64_imgref ref = {.va = dlo};
		uuid[15] ^= getenv("A64_DSC_UUID") != NULL;
		memcpy(ref.uuid, uuid, 16);
		a64_dmap_mode(1);
		a64_dsc_dir(getenv("A64_IMAP"));
		struct a64_imgref back[2];
		uint64_t bt = 0;
		if (fixed)
			a64_sim_note(dlo, dhi - dlo, uuid);
		else
			a64_img_import(&ref, 1);
		printf("direct map (%s): %s\n", fixed ? "fixed" : "img", (fixed ? a64_sim_export(&back[0].va, &bt, back[0].uuid) : (int)a64_img_export(back, 2)) == 1 && back[0].va == dlo ? "開いた" : "使えない");
	}
	const int dm_inval = jit && nxseg && getenv("A64_DMAP_INVAL") != NULL;
	uint64_t insns = 0;
	for (int set = 0; set < 2; set++)
	for (int t = 0; (set ? a64_ops : a64_cases)[t]; t++) {
		const casefn fn = (set ? a64_ops : a64_cases)[t];
		const char *name = (set ? a64_opnames : a64_names)[t];
		int wrong = 0;
		if (strncmp(name, only, strlen(only)))
			continue;
		ran++;
		if (dm_inval && ran == 5)
			a64_jit_inval(dlo, 4096);
		for (int r = 0; r < rounds && wrong < 1; r++) {
			uint64_t a = val(), b = val(), c = val();
			for (int k = 0; k < 64; k++) {
				uint64_t v = r & 1 ? val() : rnd();
				memcpy(in + 8 * k, &v, 8);
			}
			memset(na, 0xa5, sizeof na);
			memset(ar, 0xa5, sizeof ar);
			memcpy(na, in, 512);
			memcpy(ar, in, 512);
			uint64_t want = fn(a, b, c, na);
			a64_init(&cpu);
			for (int k = 0; k < 31; k++)
				cpu.x[k] = 0xdead000000000000ull + k;
			for (int k = 0; k < 32; k++)
				cpu.v[k].d[0] = cpu.v[k].d[1] = 0xbeef000000000000ull + k;
			cpu.x[0] = a;
			cpu.x[1] = b;
			cpu.x[2] = c;
			cpu.x[3] = (uint64_t)(uintptr_t)ar;
			cpu.x[30] = ret;
			uint64_t sp = cpu.sp = (uint64_t)(uintptr_t)stack + (1 << 20) - 64;
			memcpy(&cpu.pc, (void *)(uintptr_t)(tabs[set] + 8 * t), 8);
			enum a64_stop s = A64_OK;
			uint64_t n = 0;
			if (jit) {
				jt.cpu = cpu;
				a64_jit_thread(&jt, NULL);
				do
					s = a64_jit_run(&jt);
				while (s == A64_LIMIT);
				cpu = jt.cpu;
			}
			while (cpu.pc != ret && s == A64_OK && n++ < 20000000)
				s = a64_step(&cpu);
			insns += n;
			if (cpu.pc != ret) {
				printf("NG %s: 止まった (%d) pc %#llx 命令 %08x\n", name, s, (unsigned long long)cpu.pc, cpu.insn);
				wrong++;
				break;
			}
			int cc = cpu.sp != sp;
			for (int k = 19; k < 30; k++)
				cc |= cpu.x[k] != 0xdead000000000000ull + k;
			for (int k = 8; k < 16; k++)
				cc |= cpu.v[k].d[0] != 0xbeef000000000000ull + k;
			int at = -1;
			for (int k = 0; k < (int)sizeof na && at < 0; k++)
				if (na[k] != ar[k])
					at = k;
			if (cpu.x[0] != want || at >= 0 || cc) {
				printf("NG %s: 回 %d a=%#llx b=%#llx c=%#llx 戻り値 %#llx (正しくは %#llx)、違う buf の位置 %d (%02x、正しくは %02x)、呼び出しの決まり %s\n", name, r,
				       (unsigned long long)a, (unsigned long long)b, (unsigned long long)c, (unsigned long long)cpu.x[0], (unsigned long long)want, at, at >= 0 ? ar[at] : 0, at >= 0 ? na[at] : 0, cc ? "破れ" : "OK");
				if (at >= 0) {
					int o = at & ~15;
					printf("   入力 ");
					for (int k = 0; k < 48; k++)
						printf("%02x%s", in[k], k % 16 == 15 ? " " : "");
					printf("\n   arm  ");
					for (int k = 0; k < 16; k++)
						printf("%02x", ar[o + k]);
					printf("\n   正解 ");
					for (int k = 0; k < 16; k++)
						printf("%02x", na[o + k]);
					printf("\n");
				}
				wrong++;
			}
		}
		bad += wrong != 0;
	}
	printf("%s: %d 種 × %d 回、違い %d 種、%llu 命令\n", argv[1], ran, rounds, bad, (unsigned long long)insns);
	if (jit) {
		a64_aot_save(~0ull);
		if (dout && (a64_dsc_save() <= 0 || !a64_dsc_finish())) {
			printf("NG 共有キャッシュの分のファイルを書けない\n");
			bad++;
		}
		printf("  JIT: ブロック %llu (うち AOT から %llu)、direct map %llu、インタプリタへ %llu、あふれ %llu、AOT に書いたページ %llu、戻り番地の積みすぎ %llu、捨てたコードへの戻り %llu\n", (unsigned long long)a64_jstat.blocks, (unsigned long long)a64_jstat.aot_blocks,
		       (unsigned long long)a64_jstat.dmap_hits, (unsigned long long)a64_jstat.steps, (unsigned long long)a64_jstat.full, (unsigned long long)a64_jstat.aot_saved, (unsigned long long)a64_jstat.rasfull, (unsigned long long)a64_jstat.dead_ret);
	}
	return bad != 0;
}
