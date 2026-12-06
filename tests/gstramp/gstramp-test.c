/*
 * SPDX-License-Identifier: MIT
 * %gs のトランポリン (src/ydkd-xnu/gstramp.c の gs_plan) の差分試験。実の CPU で、同じレジスター、フラグ、メモリから
 *   参照: 元の命令から 0x65 を除き、変位を disp32 + B にしたもの (B は 2 GB より下に取った領域の中の番地)
 *   トランポリン: サイト (jmp rel32 と cc の詰め物) → gs_plan の本体 → サイトの次へ jmp rel32。TEB の TlsSlots[63] = B
 * を走らせ、16 個の GPR、xmm0〜15、算術のフラグ (CF PF AF ZF SF OF)、領域のバイト、試験用のスタック (red zone を
 * 含む) を比べる。
 * 例外 (#DE など) は VEH で受けて戻り、例外の種類と番地が同じなら同じ振る舞いとする。internal/design/x1-plan.md の
 * 「2: %gs のトランポリン」の段取り 4。
 *   gstramp-test.exe build/gstramp/cache-forms.txt [seed]   (ファイルが無ければその部分を SKIP)
 * 入力は 3 種: cache-forms.txt (tests/gstramp/mkforms.sh が mac_data から作る。共有キャッシュと dyld に現れる
 * バイト列。屑も入るので gs_plan が GS_COMPACT / GS_GENERIC にしたものだけ走らせる)、下の手書きの形、gs_parse の表の opcode とアドレスの形の組み合わせ (sweep)。
 * 参照の側の命令の読み方は gstramp.c を使わずに、ここで別に書く。
 * sidt のトランポリン (gstramp.c の sidt_plan) も試す (run_sidt。参照は C で書いた 10 バイト)。
 */
#include <windows.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../../src/ydkd-xnu/gstramp.h"

/* --- exec.S との取り決め --- */
struct regs {
	uint64_t r[16]; /* rax rcx rdx rbx rsp rbp rsi rdi r8 .. r15 */
	uint64_t fl;
};
struct regs gx_in, gx_out;
uint8_t gx_in_x[256], gx_out_x[256], gx_host_x[160]; /* xmm0〜15、ホストの xmm6〜15 */
uint64_t gx_host_rsp;
void *gx_code;
extern void gs_exec(void);
extern char gs_exec_ret[], gs_exec_done[];

#define FLAGS 0x8d5ULL /* CF PF AF ZF SF OF */
#define DATA_SZ 0x8000
#define DATA_B 0x4000  /* B = data + DATA_B */
#define DISP_MAX 0x3000 /* これより遠い disp32 は符号を残して縮める */
#define STK_SZ 0x30000
#define STK_TOP 0x20000 /* 試験の rsp (下に 128 KB: 例外の枠が乗る) */
#define STK_CHK 0x200   /* rsp の前後のこの範囲を模様で埋めて比べる */
#define PAT 0x5a

static const char *rname[16] = {"rax", "rcx", "rdx", "rbx", "rsp", "rbp", "rsi", "rdi",
				"r8",  "r9",  "r10", "r11", "r12", "r13", "r14", "r15"};

static volatile int g_running, g_exc;
static volatile DWORD g_code;
static volatile ULONG_PTR g_info0, g_info1;

static LONG CALLBACK veh(EXCEPTION_POINTERS *e)
{
	if (!g_running)
		return EXCEPTION_CONTINUE_SEARCH;
	g_running = 0;
	g_exc = 1;
	g_code = e->ExceptionRecord->ExceptionCode;
	g_info0 = e->ExceptionRecord->NumberParameters > 0 ? e->ExceptionRecord->ExceptionInformation[0] : 0;
	g_info1 = e->ExceptionRecord->NumberParameters > 1 ? e->ExceptionRecord->ExceptionInformation[1] : 0;
	e->ContextRecord->Rip = (DWORD64)(uintptr_t)gs_exec_done;
	e->ContextRecord->Rsp = gx_host_rsp;
	e->ContextRecord->EFlags &= ~0x500u; /* TF DF */
	return EXCEPTION_CONTINUE_EXECUTION;
}

struct result {
	struct regs out;
	uint8_t x[256];
	int exc;
	DWORD code;
	ULONG_PTR info0, info1;
};

static void run(void *code, struct result *res)
{
	gx_code = code;
	g_exc = 0;
	g_running = 1;
	gs_exec();
	g_running = 0;
	res->out = gx_out;
	memcpy(res->x, gx_out_x, 256);
	res->exc = g_exc;
	res->code = g_code;
	res->info0 = g_info0;
	res->info1 = g_info1;
}

/* --- 乱数 (種を固定。失敗したときに種を出す) --- */
static uint64_t rs;
static uint64_t rnd(void)
{
	rs ^= rs >> 12;
	rs ^= rs << 25;
	rs ^= rs >> 27;
	return rs * 0x2545f4914f6cdd1dULL;
}

/*
 * --- 参照の側の命令の読み方 (gstramp.c とは別に書く) ---
 * 接頭辞、REX、opcode (0f なら 2 バイト)、ModRM、SIB、変位、残り (即値) に分ける。
 */
struct walk {
	int ok;
	int pfx_end, rex, modrm_at, sib_at, disp_at, disp_size, rest_at;
	int mod, rm, absolute; /* absolute: SIB の base が 101 で mod が 0 (base 無し) */
	int base, index, scale; /* base / index は -1 なら無し */
	int64_t disp;
};

static int is_pfx(uint8_t b)
{
	return b == 0x66 || b == 0x67 || b == 0xf0 || b == 0xf2 || b == 0xf3 || b == 0x2e || b == 0x36 || b == 0x3e ||
	       b == 0x26 || b == 0x64 || b == 0x65;
}

static struct walk walk(const uint8_t *p, int len)
{
	struct walk w = {0};
	int i = 0;
	while (i < len && is_pfx(p[i]))
		i++;
	w.pfx_end = i;
	if (i < len && (p[i] & 0xf0) == 0x40)
		w.rex = p[i++];
	if (i < len && p[i] == 0x0f)
		i++;
	i++; /* opcode */
	if (i >= len)
		return w;
	w.modrm_at = i;
	uint8_t m = p[i++];
	w.mod = m >> 6;
	w.rm = m & 7;
	if (w.mod == 3 || (w.mod == 0 && w.rm == 5))
		return w; /* レジスター / rip 相対 */
	w.sib_at = -1;
	w.base = w.index = -1;
	if (w.rm == 4) {
		if (i >= len)
			return w;
		w.sib_at = i;
		uint8_t s = p[i++];
		int idx = ((s >> 3) & 7) | (w.rex & 2 ? 8 : 0);
		w.scale = s >> 6;
		if (idx != 4)
			w.index = idx;
		if ((s & 7) == 5 && w.mod == 0)
			w.absolute = 1;
		else
			w.base = (s & 7) | (w.rex & 1 ? 8 : 0);
	} else {
		w.base = w.rm | (w.rex & 1 ? 8 : 0);
	}
	w.disp_at = i;
	w.disp_size = w.mod == 1 ? 1 : (w.mod == 2 || w.absolute) ? 4 : 0;
	if (i + w.disp_size > len)
		return w;
	if (w.disp_size == 1)
		w.disp = (int8_t)p[i];
	else if (w.disp_size == 4) {
		int32_t d;
		memcpy(&d, p + i, 4);
		w.disp = d;
	}
	w.rest_at = i + w.disp_size;
	w.ok = 1;
	return w;
}

/* 参照: 0x65 を除き、メモリの operand を [base + index*s + disp + B] (disp32) にする。長さを返す */
static int ref_encode(const uint8_t *p, int len, int64_t B, uint8_t *out)
{
	struct walk w = walk(p, len);
	if (!w.ok)
		return -1;
	int n = 0;
	for (int i = 0; i < w.modrm_at; i++)
		if (!(i < w.pfx_end && p[i] == 0x65)) /* 接頭辞の並びの中の 0x65 だけ除く */
			out[n++] = p[i];
	uint8_t m = p[w.modrm_at];
	out[n++] = w.absolute ? m : (uint8_t)((m & 0x3f) | 0x80);
	if (w.sib_at >= 0)
		out[n++] = p[w.sib_at];
	int64_t d = w.disp + B;
	if (d != (int32_t)d)
		return -1;
	int32_t d32 = (int32_t)d;
	memcpy(out + n, &d32, 4);
	n += 4;
	for (int i = w.rest_at; i < len; i++)
		out[n++] = p[i];
	return n;
}

/* --- 形 --- */
struct form {
	uint8_t b[16];
	int len;
	const char *src; /* cache / dyld / hand / sweep */
	const char *name;
};

static int parse_hex(const char *h, uint8_t *b)
{
	int n = 0;
	while (h[0] && h[1] && n < 16) {
		unsigned v;
		if (sscanf(h, "%2x", &v) != 1)
			return -1;
		b[n++] = (uint8_t)v;
		h += 2;
		while (*h == ' ')
			h++;
	}
	return *h ? -1 : n;
}

static void hex(const uint8_t *b, int n, char *out)
{
	for (int i = 0; i < n; i++)
		sprintf(out + 2 * i, "%02x", b[i]);
	out[2 * n] = 0;
}

/* 手書きの形 (端の場合) */
static const struct {
	const char *hex, *name;
} hand[] = {
	{"65488b042518000000", "mov %gs:0x18,%rax"},
	{"658b042518000000", "movl %gs:0x18,%eax"},
	{"65488b0425f8ffffff", "mov %gs:-8,%rax (負の絶対番地)"},
	{"654c8b2c2518000000", "mov %gs:0x18,%r13"},
	{"654c8b242518000000", "mov %gs:0x18,%r12"},
	{"65488b2c2518000000", "mov %gs:0x18,%rbp"},
	{"654b8b042518000000", "mov %gs:0x18,%rax (REX.B は base 無しで効かない)"},
	{"65488b04c510000000", "mov %gs:0x10(,%rax,8),%rax (行き先 = 添字)"},
	{"65488b0cc510000000", "mov %gs:0x10(,%rax,8),%rcx"},
	{"654a8b04e510000000", "mov %gs:0x10(,%r12,8),%rax (添字 r12)"},
	{"654a8b04ed10000000", "mov %gs:0x10(,%r13,8),%rax (添字 r13)"},
	{"654e8b2ced10000000", "mov %gs:0x10(,%r13,8),%r13 (行き先 = 添字 = r13)"},
	{"654e8b24e510000000", "mov %gs:0x10(,%r12,8),%r12"},
	{"654a8b040d10000000", "mov %gs:0x10(,%r9,1),%rax"},
	{"654a891c5510000000", "mov %rbx,%gs:0x10(,%r10,2)"},
	{"65488b4008", "mov %gs:8(%rax),%rax (行き先 = base)"},
	{"65488b48f8", "mov %gs:-8(%rax),%rcx"},
	{"65488b4b10", "mov %gs:0x10(%rbx),%rcx"},
	{"65498b442408", "mov %gs:8(%r12),%rax (base r12)"},
	{"65498b4500", "mov %gs:0(%r13),%rax (base r13)"},
	{"654d8b6d08", "mov %gs:8(%r13),%r13"},
	{"65488b8000010000", "mov %gs:0x100(%rax),%rax"},
	{"65488b8800ffffff", "mov %gs:-0x100(%rax),%rcx"},
	{"65488b442408", "mov %gs:8(%rsp),%rax (base rsp)"},
	{"65488b0424", "mov %gs:(%rsp),%rax (base rsp)"},
	{"65488b4508", "mov %gs:8(%rbp),%rax"},
	{"65488b0408", "mov %gs:(%rax,%rcx),%rax (base と添字)"},
	/* 書き込み */
	{"654889042518000000", "mov %rax,%gs:0x18"},
	{"654c893c2518000000", "mov %r15,%gs:0x18"},
	{"6548891c2518000000", "mov %rbx,%gs:0x18"},
	{"65891c2518000000", "movl %ebx,%gs:0x18"},
	{"6566890c2518000000", "movw %cx,%gs:0x18"},
	{"6665890c2518000000", "movw %cx,%gs:0x18 (66 が 65 の前)"},
	{"65880c2518000000", "movb %cl,%gs:0x18"},
	{"6588242518000000", "movb %ah,%gs:0x18"},
	{"65883c2518000000", "movb %bh,%gs:0x18"},
	{"65881c2518000000", "movb %bl,%gs:0x18"},
	{"6540883c2518000000", "movb %dil,%gs:0x18"},
	{"654488042518000000", "movb %r8b,%gs:0x18"},
	{"6548c7042518000000ffffffff", "movq $-1,%gs:0x18"},
	{"65c704251800000078563412", "movl $0x12345678,%gs:0x18"},
	{"6566c70425180000003412", "movw $0x1234,%gs:0x18"},
	{"65c6042518000000ab", "movb $0xab,%gs:0x18"},
	{"6548c740080000ffff", "movq $-0x10000,%gs:8(%rax)"},
	/* 16 ビット、8 ビットの読み */
	{"65668b042518000000", "mov %gs:0x18,%ax"},
	{"6566448b2c2518000000", "mov %gs:0x18,%r13w"},
	{"658a042518000000", "mov %gs:0x18,%al"},
	{"658a242518000000", "mov %gs:0x18,%ah"},
	{"658a3c2518000000", "mov %gs:0x18,%bh"},
	{"658a2c2518000000", "mov %gs:0x18,%ch"},
	{"658a1c2518000000", "mov %gs:0x18,%bl"},
	{"65448a3c2518000000", "mov %gs:0x18,%r15b"},
	{"65408a342518000000", "mov %gs:0x18,%sil"},
	{"658a3cc510000000", "mov %gs:0x10(,%rax,8),%bh"},
	{"658a3cdd10000000", "mov %gs:0x10(,%rbx,8),%bh"},
	{"658a7b08", "mov %gs:8(%rbx),%bh (4 バイト)"},
	/* 比べる、フラグ */
	{"65483b042518000000", "cmp %gs:0x18,%rax"},
	{"6548391c2518000000", "cmp %rbx,%gs:0x18"},
	{"654c393c2518000000", "cmp %r15,%gs:0x18"},
	{"6548833c251800000000", "cmpq $0,%gs:0x18"},
	{"65813c251800000078563412", "cmpl $0x12345678,%gs:0x18"},
	{"65803c25180000007f", "cmpb $0x7f,%gs:0x18"},
	{"6566833c251800000005", "cmpw $5,%gs:0x18"},
	{"6538242518000000", "cmp %ah,%gs:0x18"},
	{"65383c2518000000", "cmp %bh,%gs:0x18"},
	{"653a3c2518000000", "cmp %gs:0x18,%bh"},
	{"654885042518000000", "test %rax,%gs:0x18"},
	{"65843c2518000000", "test %bh,%gs:0x18"},
	{"65f6042518000000 01", "testb $1,%gs:0x18"},
	{"65f704251800000000ff00ff", "testl $0xff00ff00,%gs:0x18"},
	{"6548f704251800000000000080", "testq $0x80000000,%gs:0x18"},
	{"654833042518000000", "xor %gs:0x18,%rax"},
	{"654831042518000000", "xor %rax,%gs:0x18"},
	{"65303c2518000000", "xor %bh,%gs:0x18"},
	{"654803042518000000", "add %gs:0x18,%rax"},
	{"654801042518000000", "add %rax,%gs:0x18"},
	{"6548830425180000007f", "addq $0x7f,%gs:0x18"},
	{"65f0488304251800000001", "lock addq $1,%gs:0x18"},
	{"f065488304251800000001", "lock addq $1,%gs:0x18 (f0 が 65 の前)"},
	{"65f0480fc1042518000000", "lock xadd %rax,%gs:0x18 (表に無い)"},
	{"65482b042518000000", "sub %gs:0x18,%rax"},
	{"654829042518000000", "sub %rax,%gs:0x18"},
	{"6548832c2518000000 01", "subq $1,%gs:0x18"},
	{"654823042518000000", "and %gs:0x18,%rax"},
	{"654821042518000000", "and %rax,%gs:0x18"},
	{"6548832425180000000f", "andq $0xf,%gs:0x18"},
	{"65480b042518000000", "or %gs:0x18,%rax"},
	{"654809042518000000", "or %rax,%gs:0x18"},
	{"6548830c2518000000 01", "orq $1,%gs:0x18"},
	{"654813042518000000", "adc %gs:0x18,%rax"},
	{"654811042518000000", "adc %rax,%gs:0x18"},
	{"65481b042518000000", "sbb %gs:0x18,%rax"},
	{"654819042518000000", "sbb %rax,%gs:0x18"},
	{"6548811c251800000000000080", "sbbq $-0x80000000,%gs:0x18"},
	{"6548ff042518000000", "incq %gs:0x18"},
	{"6548ff0c2518000000", "decq %gs:0x18"},
	{"65fe042518000000", "incb %gs:0x18"},
	{"65fe0c2518000000", "decb %gs:0x18"},
	{"654c01242518000000", "add %r12,%gs:0x18"},
	{"654c2b2c2518000000", "sub %gs:0x18,%r13"},
	/* f6 / f7 (mul / imul / div / idiv は rax と rdx を暗に使う) */
	{"6548f7142518000000", "notq %gs:0x18"},
	{"6548f71c2518000000", "negq %gs:0x18"},
	{"6548f7242518000000", "mulq %gs:0x18"},
	{"6548f72c2518000000", "imulq %gs:0x18"},
	{"6548f7342518000000", "divq %gs:0x18"},
	{"6548f73c2518000000", "idivq %gs:0x18"},
	{"65f7242518000000", "mull %gs:0x18"},
	{"65f7342518000000", "divl %gs:0x18"},
	{"6566f7242518000000", "mulw %gs:0x18"},
	{"65f6242518000000", "mulb %gs:0x18"},
	{"65f62c2518000000", "imulb %gs:0x18"},
	{"65f6342518000000", "divb %gs:0x18"},
	{"65f63c2518000000", "idivb %gs:0x18"},
	{"6548f724c510000000", "mulq %gs:0x10(,%rax,8)"},
	{"6548f724d510000000", "mulq %gs:0x10(,%rdx,8)"},
	{"6548f734dd10000000", "divq %gs:0x10(,%rbx,8)"},
	{"6548f76208", "mulq %gs:8(%rdx)"},
	{"6548f76308", "mulq %gs:8(%rbx)"},
	{"6548f77308", "divq %gs:8(%rbx)"},
	{"6549f76008", "mulq %gs:8(%r8)"},
	{"65664cf67910", "idivb %gs:0x10(%rcx) (66 と REX.W.R は効かない)"},
	/* imul、movzx / movsx、movsxd、xchg */
	{"65480faf042518000000", "imul %gs:0x18,%rax"},
	{"654c0faf2c2518000000", "imul %gs:0x18,%r13"},
	{"65480fb6042518000000", "movzbq %gs:0x18,%rax"},
	{"650fb70c2518000000", "movzwl %gs:0x18,%ecx"},
	{"65480fbe142518000000", "movsbq %gs:0x18,%rdx"},
	{"65480fbf1c2518000000", "movswq %gs:0x18,%rbx"},
	{"654c0fb62c2518000000", "movzbq %gs:0x18,%r13"},
	{"654c0fb6242518000000", "movzbq %gs:0x18,%r12"},
	{"65480fb604c510000000", "movzbq %gs:0x10(,%rax,8),%rax"},
	{"65660fb6042518000000", "movzbw %gs:0x18,%ax"},
	{"650fbe3c2518000000", "movsbl %gs:0x18,%edi"},
	{"65480fb64008", "movzbq %gs:8(%rax),%rax"},
	{"654863042518000000", "movslq %gs:0x18,%rax"},
	{"654c63242518000000", "movslq %gs:0x18,%r12"},
	{"654863040d10000000", "movslq %gs:0x10(,%rcx,1),%rax"},
	{"6563042518000000", "movsxd %gs:0x18,%eax (W 無し)"},
	{"654887042518000000", "xchg %rax,%gs:0x18"},
	{"6548871c2518000000", "xchg %rbx,%gs:0x18"},
	{"6586242518000000", "xchg %ah,%gs:0x18"},
	{"65863c2518000000", "xchg %bh,%gs:0x18"},
	{"65863cdd10000000", "xchg %bh,%gs:0x10(,%rbx,8)"},
	/* SSE (共有キャッシュの %gs:0xa0 の形と、その仲間) */
	{"650f290425a0000000", "movaps %xmm0,%gs:0xa0"},
	{"650f280425a0000000", "movaps %gs:0xa0,%xmm0"},
	{"650f292425a0000000", "movaps %xmm4,%gs:0xa0 (reg 4 は rsp でない)"},
	{"65440f293c25a0000000", "movaps %xmm15,%gs:0xa0"},
	{"65440f282425a0000000", "movaps %gs:0xa0,%xmm12"},
	{"65660f280c25a0000000", "movapd %gs:0xa0,%xmm1"},
	{"65660f7f0c25a0000000", "movdqa %xmm1,%gs:0xa0"},
	{"66650f7f0c25a0000000", "movdqa %xmm1,%gs:0xa0 (66 が 65 の前)"},
	{"6566440f7f2425a0000000", "movdqa %xmm12,%gs:0xa0"},
	{"65660f6f0425a0000000", "movdqa %gs:0xa0,%xmm0"},
	{"6566450f6f6c2410", "movdqa %gs:0x10(%r12),%xmm13"},
	{"65f30f6f0c25a0000000", "movdqu %gs:0xa0,%xmm1"},
	{"65f30f7f1c25a8000000", "movdqu %xmm3,%gs:0xa8 (揃っていない)"},
	{"65f3440f7f3c25a8000000", "movdqu %xmm15,%gs:0xa8"},
	{"65f30f7e0c25a0000000", "movq %gs:0xa0,%xmm1"},
	{"65f3440f7e2c25a0000000", "movq %gs:0xa0,%xmm13"},
	{"65660fd60c25a0000000", "movq %xmm1,%gs:0xa0"},
	{"6566440fd63425a0000000", "movq %xmm14,%gs:0xa0"},
	{"650f100425a0000000", "movups %gs:0xa0,%xmm0"},
	{"650f111c25a4000000", "movups %xmm3,%gs:0xa4"},
	{"65660f100425a0000000", "movupd %gs:0xa0,%xmm0"},
	{"65f20f100425a0000000", "movsd %gs:0xa0,%xmm0"},
	{"65f2440f113c25a0000000", "movsd %xmm15,%gs:0xa0"},
	{"65f30f100425a0000000", "movss %gs:0xa0,%xmm0"},
	{"65f30f110c25a4000000", "movss %xmm1,%gs:0xa4"},
	{"650f2904dda0000000", "movaps %xmm0,%gs:0xa0(,%rbx,8)"},
	{"65420f2804e5a0000000", "movaps %gs:0xa0(,%r12,8),%xmm0"},
	{"65460f283ceda0000000", "movaps %gs:0xa0(,%r13,8),%xmm15"},
	{"65f3420f6f0c35a0000000", "movdqu %gs:0xa0(,%r14,1),%xmm1"},
	{"650f284010", "movaps %gs:0x10(%rax),%xmm0"},
	{"65410f297d10", "movaps %xmm7,%gs:0x10(%r13)"},
	{"65450f297c2410", "movaps %xmm15,%gs:0x10(%r12)"},
	{"650f298300010000", "movaps %xmm0,%gs:0x100(%rbx)"},
	{"65660fd64bf8", "movq %xmm1,%gs:-8(%rbx)"},
	/* SSE で表に無いもの (書き換えない) */
	{"650f6f0425a0000000", "movq %gs:0xa0,%mm0 (MMX)"},
	{"65660f7e0425a0000000", "movd %xmm0,%gs:0xa0 (表に無い)"},
	{"65f20f280425a0000000", "f2 0f 28 (決まっていない接頭辞)"},
	{"6566f30f6f0425a0000000", "66 f3 0f 6f (接頭辞が 2 個)"},
	{"65c5f9d60425a0000000", "vmovq %xmm0,%gs:0xa0 (VEX)"},
	/* 表に無い / 書き換えないもの (走らせずに分類だけ見る) */
	{"65488d042518000000", "lea %gs:0x18,%rax (メモリを読まない)"},
	{"65488b0518000000", "mov %gs:0x18(%rip),%rax (rip 相対)"},
	{"65ff142518000000", "call *%gs:0x18"},
	{"65ff342518000000", "push %gs:0x18"},
	{"65488b242518000000", "mov %gs:0x18,%rsp"},
	{"6548c7442418ffffffff", "movq $-1,%gs:0x18(%rsp)"},
};

/* --- sweep: gs_parse の表の opcode とアドレスの形の組み合わせ --- */
struct opspec {
	uint8_t op[2];
	int nop;
	int ext;  /* グループの命令の /n。-1 なら reg がレジスター */
	int imm;  /* 即値の大きさ (32 ビットの operand のとき)。-2 は「/0 /1 だけ 4」(f7)、-3 は「/0 /1 だけ 1」(f6) */
	int imm66; /* 0x66 の接頭辞のときの即値の大きさ */
	uint8_t mp; /* SSE の必須の接頭辞 (0 なら無し。sweep では 0x66 を足す代わりに 65 の前に置く形を作る) */
	int sse;
};

static int sweep_specs(struct opspec *s)
{
	static const uint8_t plain[] = {0x8b, 0x89, 0x8a, 0x88, 0x3b, 0x39, 0x3a, 0x38, 0x33, 0x31, 0x32, 0x30, 0x03,
					0x01, 0x02, 0x00, 0x2b, 0x29, 0x2a, 0x28, 0x0b, 0x09, 0x0a, 0x08, 0x23, 0x21,
					0x22, 0x20, 0x13, 0x11, 0x1b, 0x19, 0x85, 0x84, 0x63, 0x87, 0x86};
	static const uint8_t two[] = {0xb6, 0xb7, 0xbe, 0xbf, 0xaf};
	int n = 0;
	for (size_t k = 0; k < sizeof plain; k++)
		s[n++] = (struct opspec){{plain[k]}, 1, -1, 0, 0};
	for (size_t k = 0; k < sizeof two; k++)
		s[n++] = (struct opspec){{0x0f, two[k]}, 2, -1, 0, 0};
	s[n++] = (struct opspec){{0xc7}, 1, 0, 4, 2};
	s[n++] = (struct opspec){{0xc6}, 1, 0, 1, 1};
	for (int e = 0; e < 8; e++) {
		if (e == 1)
			continue; /* f6 / f7 の /1 は文書に無い */
		s[n++] = (struct opspec){{0xf6}, 1, e, e == 0 ? 1 : 0, e == 0 ? 1 : 0};
		s[n++] = (struct opspec){{0xf7}, 1, e, e == 0 ? 4 : 0, e == 0 ? 2 : 0};
		s[n++] = (struct opspec){{0x83}, 1, e, 1, 1};
		s[n++] = (struct opspec){{0x81}, 1, e, 4, 2};
		s[n++] = (struct opspec){{0x80}, 1, e, 1, 1};
	}
	s[n++] = (struct opspec){{0x83}, 1, 1, 1, 1};
	s[n++] = (struct opspec){{0x81}, 1, 1, 4, 2};
	s[n++] = (struct opspec){{0x80}, 1, 1, 1, 1};
	for (int e = 0; e < 2; e++) {
		s[n++] = (struct opspec){{0xff}, 1, e, 0, 0};
		s[n++] = (struct opspec){{0xfe}, 1, e, 0, 0};
	}
	/* SSE: XMM とメモリの間で写すもの (gs_parse の表と同じ組み合わせ) */
	static const struct {
		uint8_t o2, mp;
	} sse[] = {{0x10, 0}, {0x10, 0x66}, {0x10, 0xf2}, {0x10, 0xf3}, {0x11, 0}, {0x11, 0x66}, {0x11, 0xf2},
		   {0x11, 0xf3}, {0x28, 0}, {0x28, 0x66}, {0x29, 0}, {0x29, 0x66}, {0x6f, 0x66}, {0x6f, 0xf3},
		   {0x7f, 0x66}, {0x7f, 0xf3}, {0x7e, 0xf3}, {0xd6, 0x66}};
	for (size_t k = 0; k < sizeof sse / sizeof sse[0]; k++)
		s[n++] = (struct opspec){{0x0f, sse[k].o2}, 2, -1, 0, 0, sse[k].mp, 1};
	return n;
}

/* アドレスの形: 0 絶対、1..8 絶対 + 添字 (SIB の index 0..7、scale は index & 3)、9..16 base + disp8 (rm 0..7。4 は
 * SIB で base を 0..7 に順に)、17..24 base + disp32、25..32 base (mod 0)、33 base と添字 */
#define NSHAPE 34
static int emit_shape(uint8_t *b, int n, int shape, int reg, int seq)
{
	int8_t d8 = (seq & 1) ? -8 : 0x10;
	int32_t d32 = (seq & 1) ? -0x40 : 0x18;
	if (shape == 0) {
		b[n++] = (uint8_t)(0x04 | (reg << 3));
		b[n++] = 0x25;
	} else if (shape <= 8) {
		int idx = shape - 1;
		b[n++] = (uint8_t)(0x04 | (reg << 3));
		b[n++] = (uint8_t)(((idx & 3) << 6) | (idx << 3) | 5);
	} else if (shape <= 32) {
		int mod = shape <= 16 ? 1 : shape <= 24 ? 2 : 0;
		int rm = (shape - 9) & 7;
		if (mod == 0 && rm == 5)
			return -1; /* rip 相対 */
		b[n++] = (uint8_t)((mod << 6) | (reg << 3) | rm);
		if (rm == 4)
			b[n++] = (uint8_t)(0x20 | ((seq >> 1) & 7)); /* index 無し、base は形ごとに変える */
		if (rm == 4 && mod == 0 && (b[n - 1] & 7) == 5)
			b[n - 1] = 0x24; /* mod 0 の base 101 は base 無しになるので rsp にする */
		if (mod == 1)
			b[n++] = (uint8_t)d8;
		else if (mod == 2) {
			memcpy(b + n, &d32, 4);
			n += 4;
		}
		return n;
	} else {
		b[n++] = (uint8_t)(0x44 | (reg << 3));
		b[n++] = 0x08; /* (%rax,%rcx,1) + disp8 */
		b[n++] = (uint8_t)d8;
		return n;
	}
	memcpy(b + n, &d32, 4);
	return n + 4;
}

/* --- 走らせて比べる --- */
static uint8_t *data, *code, *stk_rsp;
static int64_t Bv;
static uint8_t init_data[DATA_SZ], ref_data[DATA_SZ];
static uint8_t init_stk[2 * STK_CHK], ref_stk[2 * STK_CHK];
static int verbose_all; /* GSTRAMP_VERBOSE があればすべて出す。無ければ種類ごとに 20 個まで */
static int shown_in_kind;

struct stat {
	int read, compact, generic, int3, unsupported, normalized, planned_bad, tested, pass, fail, never_clean, de_class;
};

/* nonzero なら各バイトの最下位を立てる (div の割る数を 0 にしない) */
static void fill_data(int nonzero)
{
	for (int i = 0; i < DATA_SZ; i += 8) {
		uint64_t v = rnd() | (nonzero ? 0x0101010101010101ULL : 0);
		memcpy(data + i, &v, 8);
	}
}

/* disp32 が領域の外に出るなら符号を残して縮める (バイト列を書き換える)。縮めたら 1 */
static int normalize(uint8_t *b, int len)
{
	struct walk w = walk(b, len);
	if (!w.ok || w.disp_size != 4 || (w.disp >= -DISP_MAX && w.disp <= DISP_MAX))
		return 0;
	int32_t a = (int32_t)((w.disp < 0 ? -w.disp : w.disp) & 0x1ff8);
	int32_t d = w.disp < 0 ? -a : a;
	memcpy(b + w.disp_at, &d, 4);
	return 1;
}

static void emit_jmp_back(uint8_t *at)
{
	at[0] = 0xff;
	at[1] = 0x25;
	memset(at + 2, 0, 4);
	uint64_t a = (uint64_t)(uintptr_t)gs_exec_ret;
	memcpy(at + 6, &a, 8);
}

static void emit_rel32(uint8_t *at, uint8_t *to)
{
	at[0] = 0xe9;
	int32_t r = (int32_t)(to - (at + 5));
	memcpy(at + 1, &r, 4);
}

static void diffprint(const struct form *f, const char *kind, const uint8_t *t, int tlen, int it, const char *why)
{
	if (it >= 0 && !verbose_all && shown_in_kind++ >= 20)
		return;
	char h1[40], h2[160];
	hex(f->b, f->len, h1);
	hex(t, tlen, h2);
	printf("FAIL %s %s [%s] %s: 回 %d: %s\n     トランポリン %s\n", f->src, h1, f->name ? f->name : "", kind, it,
	       why, h2);
}

/*
 * 1 つの形を試す。戻り値: 0 合う、1 食い違い、2 走らせない (GS_COMPACT / GS_GENERIC でない)。
 * slot_delta は負の対照のためのずらし (TlsSlots[63] = B + slot_delta)。
 */
static int test_form(struct form *f, int iters, struct stat *st, int64_t slot_delta, int quiet)
{
	uint8_t t[GS_TRAMP_MAX + 16];
	int tlen = 0;
	st->read++;
	int cls = gs_plan(f->b, f->len, t, &tlen);
	if (cls == GS_INT3) {
		st->int3++;
		return 2;
	}
	if (cls != GS_COMPACT && cls != GS_GENERIC) {
		st->unsupported++;
		return 2;
	}
	if (cls == GS_COMPACT)
		st->compact++;
	else
		st->generic++;
	const char *kind = cls == GS_COMPACT ? "COMPACT" : "GENERIC";
	struct walk w = walk(f->b, f->len);
	char why[512];
	if (!w.ok || tlen <= 0 || tlen > GS_TRAMP_MAX || w.base == 4) {
		snprintf(why, sizeof why, "書き換えてはいけない形: %s",
			 !w.ok ? "参照の側で読めない"
			 : w.base == 4 ? "base が rsp (トランポリンの中では rsp が違うか、rsp を落とす)"
				       : "本体の長さが範囲の外");
		st->fail++;
		if (!quiet && (verbose_all || st->planned_bad < 5)) /* 静かな食い違いを隠さないよう、別に 5 個まで */
			diffprint(f, kind, t, tlen, -1, why);
		st->planned_bad++;
		return 1;
	}
	if (normalize(f->b, f->len)) {
		st->normalized++;
		cls = gs_plan(f->b, f->len, t, &tlen);
		w = walk(f->b, f->len);
	}
	uint8_t ref[32];
	int rlen = ref_encode(f->b, f->len, Bv, ref);
	if (rlen < 0) {
		st->planned_bad++;
		st->fail++;
		if (!quiet)
			diffprint(f, kind, t, tlen, -1, "参照を作れない");
		return 1;
	}
	/* 参照: code+0、サイト: code+0x100、トランポリン: code+0x200 */
	uint8_t *rc = code, *site = code + 0x100, *tr = code + 0x200;
	memset(code, 0xcc, 0x300);
	memcpy(rc, ref, (size_t)rlen);
	emit_jmp_back(rc + rlen);
	emit_rel32(site, tr);
	emit_jmp_back(site + f->len);
	memcpy(tr, t, (size_t)tlen);
	emit_rel32(tr + tlen, site + f->len);
	FlushInstructionCache(GetCurrentProcess(), code, 0x300);
	int S = -1;
	if (cls == GS_GENERIC)
		S = t[5] == 0x41 ? 8 + (t[6] - 0x50) : t[5] - 0x50;
	TlsSetValue(63, (void *)(uintptr_t)(Bv + slot_delta));

	st->tested++;
	int clean = 0;
	DWORD last_code = 0;
	for (int it = 0; it < iters; it++) {
		int mode = it & 3;
		struct regs in;
		static const uint64_t edge[] = {0, 1, ~0ULL, 0x7f, 0x80, 0x7fffffff, 0x80000000, 0x8000000000000000ULL};
		for (int k = 0; k < 16; k++) {
			uint64_t v = rnd();
			if (mode == 1)
				v &= 0xffff;
			else if (mode == 3 && (v & 1))
				v = edge[(v >> 1) & 7];
			in.r[k] = v;
		}
		if (mode == 2) {
			in.r[2] = 0; /* div が溢れないように rdx = 0、rax を小さく */
			in.r[0] &= 0x7f;
		}
		if (w.base >= 0)
			in.r[w.base] = mode == 1 ? 0 : rnd() & 15; /* mode 1 は 0 (movaps などの 16 バイトの揃え) */
		if (w.index >= 0)
			in.r[w.index] = mode == 1 ? 0 : rnd() & 15;
		in.r[4] = (uint64_t)(uintptr_t)stk_rsp;
		in.fl = rnd() & FLAGS;
		uint8_t inx[256];
		for (int k = 0; k < 256; k += 8) {
			uint64_t v = rnd();
			memcpy(inx + k, &v, 8);
		}
		fill_data(mode == 2);
		memcpy(init_data, data, DATA_SZ);
		memset(stk_rsp - STK_CHK, PAT, 2 * STK_CHK);
		memcpy(init_stk, stk_rsp - STK_CHK, 2 * STK_CHK);

		struct result a, b;
		gx_in = in;
		memcpy(gx_in_x, inx, 256);
		run(rc, &a);
		if (a.exc)
			last_code = a.code;
		memcpy(ref_data, data, DATA_SZ);
		memcpy(ref_stk, stk_rsp - STK_CHK, 2 * STK_CHK);
		memcpy(data, init_data, DATA_SZ);
		memset(stk_rsp - STK_CHK, PAT, 2 * STK_CHK);
		gx_in = in;
		memcpy(gx_in_x, inx, 256);
		run(site, &b);

		char *o = why;
		size_t left = sizeof why;
#define ADD(...)                                                     \
	do {                                                         \
		int m_ = snprintf(o, left, __VA_ARGS__);             \
		if (m_ > 0 && (size_t)m_ < left) {                   \
			o += m_;                                     \
			left -= (size_t)m_;                          \
		}                                                    \
	} while (0)
		*o = 0;
		if (a.exc != b.exc)
			ADD("例外が片方だけ (参照 %s %08lx、トランポリン %s %08lx); ", a.exc ? "あり" : "無し",
			    (unsigned long)a.code, b.exc ? "あり" : "無し", (unsigned long)b.code);
		else if (a.exc) {
			/*
			 * #DE: Windows は命令を読み直して 0 で割ったか (c0000094) 溢れたか (c0000095) を決めるが、アドレスの形で
			 * 答えが変わる (de_class に数える)。どちらも #DE なので同じとみなす
			 */
			int de_a = a.code == EXCEPTION_INT_DIVIDE_BY_ZERO || a.code == EXCEPTION_INT_OVERFLOW;
			int de_b = b.code == EXCEPTION_INT_DIVIDE_BY_ZERO || b.code == EXCEPTION_INT_OVERFLOW;
			if (de_a && de_b && a.code != b.code) {
				if (st->de_class++ < 3 && !quiet) {
					int64_t ea = w.disp + (w.base >= 0 ? (int64_t)in.r[w.base] : 0) +
						     (w.index >= 0 ? (int64_t)in.r[w.index] << w.scale : 0);
					uint64_t dv = 0;
					if (ea >= -DATA_B && ea + 8 <= DATA_SZ - DATA_B)
						memcpy(&dv, init_data + DATA_B + ea, 8);
					char h1[40];
					hex(f->b, f->len, h1);
					printf("NOTE %s %s [%s]: #DE の分類が違う (参照 %08lx、トランポリン %08lx。割る数のバイト "
					       "%016llx、rdx:rax %llx:%llx)\n",
					       f->src, h1, f->name ? f->name : "", (unsigned long)a.code, (unsigned long)b.code,
					       (unsigned long long)dv, (unsigned long long)in.r[2], (unsigned long long)in.r[0]);
				}
			} else if (a.code != b.code || (a.code == EXCEPTION_ACCESS_VIOLATION &&
						 (a.info0 != b.info0 || a.info1 != b.info1)))
				ADD("例外が違う (参照 %08lx %llx %llx、トランポリン %08lx %llx %llx); ", (unsigned long)a.code,
				    (unsigned long long)a.info0, (unsigned long long)a.info1, (unsigned long)b.code,
				    (unsigned long long)b.info0, (unsigned long long)b.info1);
		} else {
			clean = 1;
			for (int k = 0; k < 16; k++)
				if (a.out.r[k] != b.out.r[k])
					ADD("%s: 入 %llx 参照 %llx トランポリン %llx; ", rname[k],
					    (unsigned long long)in.r[k], (unsigned long long)a.out.r[k],
					    (unsigned long long)b.out.r[k]);
			for (int k = 0; k < 16; k++)
				if (memcmp(a.x + 16 * k, b.x + 16 * k, 16)) {
					uint64_t q[6];
					memcpy(q, inx + 16 * k, 16);
					memcpy(q + 2, a.x + 16 * k, 16);
					memcpy(q + 4, b.x + 16 * k, 16);
					ADD("xmm%d: 入 %016llx%016llx 参照 %016llx%016llx トランポリン %016llx%016llx; ", k,
					    (unsigned long long)q[1], (unsigned long long)q[0], (unsigned long long)q[3],
					    (unsigned long long)q[2], (unsigned long long)q[5], (unsigned long long)q[4]);
				}
			if ((a.out.fl ^ b.out.fl) & FLAGS)
				ADD("フラグ: 入 %llx 参照 %llx トランポリン %llx; ", (unsigned long long)in.fl,
				    (unsigned long long)(a.out.fl & FLAGS), (unsigned long long)(b.out.fl & FLAGS));
			if (memcmp(ref_stk, init_stk, sizeof init_stk))
				ADD("参照がスタックを書いた; ");
			/* トランポリン: GS_GENERIC の push S の 8 バイト (rsp-136) だけ書いてよく、そこは S の入りの値 */
			uint8_t *sp = stk_rsp - STK_CHK;
			for (int k = 0; k < 2 * STK_CHK; k++) {
				int off = k - STK_CHK;
				if (S >= 0 && off >= -136 && off < -128)
					continue;
				if (sp[k] != PAT) {
					ADD("トランポリンがスタックの rsp%+d を書いた; ", off);
					break;
				}
			}
			if (S >= 0) {
				uint64_t v;
				memcpy(&v, stk_rsp - 136, 8);
				if (v != in.r[S])
					ADD("rsp-136 が S (%s) の値でない; ", rname[S]);
			}
		}
		if (memcmp(ref_data, data, DATA_SZ)) {
			int k = 0;
			while (ref_data[k] == data[k])
				k++;
			ADD("領域が違う (B%+d: 参照 %02x トランポリン %02x); ", k - DATA_B, ref_data[k], data[k]);
		}
		if (o != why) {
			st->fail++;
			if (!quiet)
				diffprint(f, kind, t, tlen, it, why);
			return 1;
		}
	}
	if (!clean) {
		st->never_clean++;
		if (!quiet && (verbose_all || shown_in_kind++ < 20)) {
			char h1[40];
			hex(f->b, f->len, h1);
			printf("NOTE %s %s [%s]: どの回も例外 (例外の種類だけを比べた。最後は %08lx)\n", f->src, h1,
			       f->name ? f->name : "", (unsigned long)last_code);
		}
	}
	st->pass++;
	return 0;
}

static void report(const char *what, const struct stat *s)
{
	printf("%s: 読んだ %d、COMPACT %d、GENERIC %d、INT3 %d、書き換えない %d / 走らせた %d (disp を縮めた %d)、"
	       "合う %d、食い違い %d (書き換えてはいけない形 %d)、どの回も例外 %d、#DE の分類だけ違う %d\n",
	       what, s->read, s->compact, s->generic, s->int3, s->unsupported, s->tested, s->normalized, s->pass,
	       s->fail, s->planned_bad, s->never_clean, s->de_class);
}

static void *alloc_low(size_t size, DWORD prot, uintptr_t from)
{
	for (uintptr_t a = from; a < 0x78000000; a += 0x1000000) {
		void *p = VirtualAlloc((void *)a, size, MEM_RESERVE | MEM_COMMIT, prot);
		if (p)
			return p;
	}
	return NULL;
}

/* TlsAlloc を 63 が出るまで呼び、ほかを返す (ydkproc と同じ取り方) */
static int reserve_tls63(void)
{
	DWORD got[TLS_MINIMUM_AVAILABLE + 8];
	int n = 0, ok = 0;
	for (;;) {
		DWORD i = TlsAlloc();
		if (i == TLS_OUT_OF_INDEXES)
			break;
		if (i == 63) {
			ok = 1;
			break;
		}
		got[n++] = i;
		if (i > 63 || n >= (int)(sizeof got / sizeof got[0]))
			break;
	}
	for (int k = 0; k < n; k++)
		TlsFree(got[k]);
	printf("TlsAlloc: %d 個を取って返した、63 番 %s\n", n, ok ? "取れた" : "取れない");
	return ok;
}

/*
 * --- sidt (gstramp.c の sidt_plan) ---
 * 参照: 番地 EA を ModRM / SIB からここで計算し、本物の XNU の形の 10 バイト (src/xnu-arch/user_ydk.c の
 * ydk_sidt_int3_emulate が書く大きさ 0x1000 と番地 0xffffff8000100000。gstramp.h の値を使わずにここに書く) を C で
 * 書いてから、後ろの命令 (tail。hostfs が 5 バイトに足りない sidt で写すもの) だけを走らせる。
 * トランポリン: サイト (jmp rel32 と cc の詰め物) → sidt_plan の本体 → tail → サイトの次へ jmp rel32。
 * レジスター、xmm、フラグ、領域、試験用のスタック (red zone を含む) を比べる。
 */
static const uint8_t sidt_expect[10] = {0x00, 0x10, 0x00, 0x00, 0x10, 0x00, 0x80, 0xff, 0xff, 0xff};

/* p[0..len) の sidt の EA (in のレジスター)。rip 相対や読めない形は -1 */
static int sidt_ea(const uint8_t *p, int len, const struct regs *in, uint64_t *ea)
{
	struct walk w = walk(p, len);
	if (!w.ok || w.rest_at != len || p[0] != 0x0f || p[1] != 0x01)
		return -1;
	uint64_t a = (uint64_t)w.disp;
	if (w.base >= 0)
		a += in->r[w.base];
	if (w.index >= 0)
		a += in->r[w.index] << w.scale;
	*ea = a;
	return 0;
}

/* 戻り値: 0 合う、1 食い違い。expect_plan が 0 なら sidt_plan が断ることを確かめる。bad_limit は負の対照 */
static int test_sidt(const uint8_t *b, int len, const uint8_t *tail, int tlen_tail, int iters, int expect_plan,
		     int bad_limit, const char *name)
{
	uint8_t t[SIDT_TRAMP_MAX + 64];
	char h1[64];
	hex(b, len, h1);
	int tn = sidt_plan(b, len, t);
	if (!expect_plan) {
		if (tn >= 0) {
			printf("FAIL sidt %s [%s]: 断るはずの形をトランポリンにした\n", h1, name);
			return 1;
		}
		return 0;
	}
	if (tn < 0 || tn > SIDT_TRAMP_MAX) {
		printf("FAIL sidt %s [%s]: トランポリンにできない (%d)\n", h1, name, tn);
		return 1;
	}
	struct walk w = walk(b, len);
	uint8_t *rc = code, *site = code + 0x100, *tr = code + 0x200;
	int sl = len + tlen_tail; /* サイトの長さ (sidt と写した tail) */
	memset(code, 0xcc, 0x300);
	memcpy(rc, tail, (size_t)tlen_tail);
	emit_jmp_back(rc + tlen_tail);
	emit_rel32(site, tr);
	emit_jmp_back(site + sl);
	memcpy(tr, t, (size_t)tn);
	memcpy(tr + tn, tail, (size_t)tlen_tail);
	emit_rel32(tr + tn + tlen_tail, site + sl);
	FlushInstructionCache(GetCurrentProcess(), code, 0x300);
	char why[512];
	for (int it = 0; it < iters; it++) {
		struct regs in;
		for (int k = 0; k < 16; k++)
			in.r[k] = (it & 1) ? rnd() : (rnd() & 0xff);
		/* base は領域の中 (rsp は試験のスタック)、添字は小さく */
		if (w.index >= 0)
			in.r[w.index] = rnd() & 0x1f;
		if (w.base >= 0 && w.base != 4)
			in.r[w.base] = (uint64_t)Bv + (rnd() & 0x7f0);
		in.r[4] = (uint64_t)(uintptr_t)stk_rsp;
		in.fl = rnd() & FLAGS;
		uint64_t ea;
		if (sidt_ea(b, len, &in, &ea) != 0) {
			printf("FAIL sidt %s [%s]: 参照の側で EA を計算できない\n", h1, name);
			return 1;
		}
		uint8_t *dst = NULL;
		if (ea >= (uint64_t)(uintptr_t)data && ea + 10 <= (uint64_t)(uintptr_t)(data + DATA_SZ))
			dst = data + (ea - (uint64_t)(uintptr_t)data);
		else if (ea >= (uint64_t)(uintptr_t)(stk_rsp - STK_CHK) && ea + 10 <= (uint64_t)(uintptr_t)(stk_rsp + STK_CHK))
			dst = (uint8_t *)(uintptr_t)ea;
		if (!dst) {
			printf("FAIL sidt %s [%s]: EA %llx が領域にもスタックにも無い (試験の作りの誤り)\n", h1, name,
			       (unsigned long long)ea);
			return 1;
		}
		uint8_t inx[256];
		for (int k = 0; k < 256; k += 8) {
			uint64_t v = rnd();
			memcpy(inx + k, &v, 8);
		}
		fill_data(0);
		memcpy(init_data, data, DATA_SZ);
		memset(stk_rsp - STK_CHK, PAT, 2 * STK_CHK);

		struct result a, r2;
		memcpy(dst, sidt_expect, 10);
		if (bad_limit)
			dst[0] ^= 1;
		gx_in = in;
		memcpy(gx_in_x, inx, 256);
		run(rc, &a);
		memcpy(ref_data, data, DATA_SZ);
		memcpy(ref_stk, stk_rsp - STK_CHK, 2 * STK_CHK);
		memcpy(data, init_data, DATA_SZ);
		memset(stk_rsp - STK_CHK, PAT, 2 * STK_CHK);
		gx_in = in;
		memcpy(gx_in_x, inx, 256);
		run(site, &r2);

		char *o = why;
		size_t left = sizeof why;
		*o = 0;
		if (a.exc || r2.exc)
			ADD("例外 (参照 %08lx、トランポリン %08lx); ", a.exc ? (unsigned long)a.code : 0UL,
			    r2.exc ? (unsigned long)r2.code : 0UL);
		for (int k = 0; k < 16; k++)
			if (a.out.r[k] != r2.out.r[k])
				ADD("%s: 参照 %llx トランポリン %llx; ", rname[k], (unsigned long long)a.out.r[k],
				    (unsigned long long)r2.out.r[k]);
		if (memcmp(a.x, r2.x, 256))
			ADD("xmm が違う; ");
		if ((a.out.fl ^ r2.out.fl) & FLAGS)
			ADD("フラグ: 参照 %llx トランポリン %llx; ", (unsigned long long)(a.out.fl & FLAGS),
			    (unsigned long long)(r2.out.fl & FLAGS));
		if (memcmp(ref_data, data, DATA_SZ))
			ADD("領域が違う; ");
		if (memcmp(ref_stk, stk_rsp - STK_CHK, 2 * STK_CHK)) {
			int k = 0;
			while (ref_stk[k] == stk_rsp[k - STK_CHK])
				k++;
			ADD("スタックが違う (rsp%+d: 参照 %02x トランポリン %02x); ", k - STK_CHK, ref_stk[k], stk_rsp[k - STK_CHK]);
		}
		if (o != why) {
			if (!bad_limit) {
				char h2[2 * (SIDT_TRAMP_MAX + 64) + 1];
				hex(t, tn, h2);
				printf("FAIL sidt %s [%s]: 回 %d: %s\n     トランポリン %s\n", h1, name, it, why, h2);
			}
			return 1;
		}
	}
	return 0;
}

static int run_sidt(void)
{
	static const struct {
		const char *hex, *tail, *name;
		int plan;
	} forms[] = {
		{"0f014da8", "b8ff0f0000", "sidt -0x58(%rbp); mov $0xfff,%eax (libmalloc)", 1},
		{"0f014da8", "8b55a8", "sidt -0x58(%rbp); mov -0x58(%rbp),%edx (Recovery 26 の共有キャッシュ)", 1},
		{"0f014da8", "b8ff0f00002345a8", "後ろで読み返す: and -0x58(%rbp),%eax", 1},
		{"0f014da0", "b8ff0f00002345a031d2", "sidt -0x60(%rbp) と 3 命令", 1},
		{"0f014c24f0", "", "sidt -0x10(%rsp) (red zone、5 バイト)", 1},
		{"0f014c24f0", "488b4424f0", "後ろで読み返す: mov -0x10(%rsp),%rax", 1},
		{"0f014df0", "488b45f0", "sidt -0x10(%rbp); mov -0x10(%rbp),%rax", 1},
		{"0f010c24", "488b0424", "sidt (%rsp)", 1},
		{"0f014c2480", "", "sidt -0x80(%rsp) (red zone の底)", 1},
		{"0f014c247c", "", "sidt 0x7c(%rsp) (+6 で disp8 を超える → disp32)", 1},
		{"0f018d00ffffff", "", "sidt -0x100(%rbp) (disp32)", 1},
		{"0f018c2400010000", "", "sidt 0x100(%rsp) (disp32)", 1},
		{"0f0108", "4889c1", "sidt (%rax) (スタックの形でない: hostfs は使わない)", 1},
		{"0f014c8810", "", "sidt 0x10(%rax,%rcx,4)", 1},
		{"0f010c4d10000000", "", "sidt 0x10(,%rcx,2) (base 無し)", 1},
		{"0f010d00000000", "", "sidt 0(%rip) (rip 相対: 断る)", 0},
		{"0f014df0ff", "", "長さが合わない (断る)", 0},
		{"0f0145f0", "", "sgdt -0x10(%rbp) (/0: 断る)", 0},
		{"0f01c8", "", "monitor (mod 3: 断る)", 0},
	};
	int fails = 0, tested = 0;
	for (size_t k = 0; k < sizeof forms / sizeof forms[0]; k++) {
		uint8_t b[16], tl[16];
		int len = parse_hex(forms[k].hex, b), tlen = forms[k].tail[0] ? parse_hex(forms[k].tail, tl) : 0;
		if (len <= 0 || tlen < 0) {
			printf("sidt の形が読めない: %s\n", forms[k].hex);
			fails++;
			continue;
		}
		/* base 無しの disp32 は領域の中の番地にする (添字は小さい) */
		if (len == 8 && b[2] == 0x0c && (b[3] & 7) == 5) {
			int32_t d = (int32_t)(Bv + 0x100);
			memcpy(b + 4, &d, 4);
		}
		fails += test_sidt(b, len, tl, tlen, 64, forms[k].plan, 0, forms[k].name);
		tested++;
	}
	/* sweep: mod 0〜2、rm 0〜7、SIB (scale、index、base) のすべて。base と添字が同じレジスターの形は EA が領域に収まらないので飛ばす */
	int swept = 0, refused = 0;
	for (int mod = 0; mod < 3; mod++)
		for (int rm = 0; rm < 8; rm++)
			for (int sib = 0; sib < (rm == 4 ? 256 : 1); sib++) {
				uint8_t b[16];
				int n = 0;
				b[n++] = 0x0f;
				b[n++] = 0x01;
				b[n++] = (uint8_t)((mod << 6) | (1 << 3) | rm);
				int base = rm, index = -1, nobase = 0;
				if (rm == 4) {
					b[n++] = (uint8_t)sib;
					base = sib & 7;
					index = ((sib >> 3) & 7) == 4 ? -1 : (sib >> 3) & 7;
					nobase = base == 5 && mod == 0;
					if (index >= 0 && index == base && !nobase)
						continue;
				}
				int rip = rm == 5 && mod == 0;
				int32_t d = mod == 1 ? -0x20 + (sib & 0x1f) : 0x40 - (sib & 0x7f);
				if (nobase || rip)
					d = rip ? 0 : (int32_t)(Bv + 0x200);
				if (mod == 1)
					b[n++] = (uint8_t)(int8_t)d;
				else if (mod == 2 || nobase || rip) {
					memcpy(b + n, &d, 4);
					n += 4;
				}
				static const uint8_t nops[5] = {0x90, 0x90, 0x90, 0x90, 0x90};
				int tl = n < 5 ? 5 - n : 0;
				fails += test_sidt(b, n, nops, tl, 8, !rip, 0, "sweep");
				swept++;
				refused += rip;
			}
	/* 負の対照: 参照の大きさを 0x1001 にすると食い違うこと */
	uint8_t nb[8], nt[8];
	int nl = parse_hex("0f014da8", nb), ntl = parse_hex("b8ff0f0000", nt);
	int neg = test_sidt(nb, nl, nt, ntl, 4, 1, 1, "負の対照");
	printf("sidt: 手書き %d、sweep %d (rip 相対で断る %d)、負の対照 (大きさ 0x1001) %s、食い違い %d\n", tested, swept,
	       refused, neg ? "食い違いを見つけた" : "見逃した", fails);
	return fails + !neg;
}

static int run_all(const char *forms_path)
{
	/* 試験のスタック: 本物のスタックの中に取る (例外の枠が乗るのでスレッドのスタックの範囲の中にする) */
	uint8_t stk[STK_SZ];
	stk_rsp = (uint8_t *)(((uintptr_t)stk + STK_TOP) & ~(uintptr_t)15);
	int fails = 0;

	/* 1. VEH が試験のスタックの上の例外から戻れるか (ud2) */
	memset(code, 0xcc, 0x300);
	code[0] = 0x0f;
	code[1] = 0x0b;
	struct result r;
	memset(&gx_in, 0, sizeof gx_in);
	gx_in.r[4] = (uint64_t)(uintptr_t)stk_rsp;
	run(code, &r);
	printf("VEH の確かめ (ud2): %s %08lx\n", r.exc ? "戻った" : "例外が起きない", (unsigned long)r.code);
	if (!r.exc || r.code != EXCEPTION_ILLEGAL_INSTRUCTION)
		return 1;

	/* 2. 負の対照: TlsSlots[63] を B + 8 にすると食い違うこと */
	{
		struct form f = {.src = "neg", .name = "負の対照"};
		f.len = parse_hex("65488b042518000000", f.b);
		struct stat s = {0};
		int rc1 = test_form(&f, 8, &s, 8, 1);
		f.len = parse_hex("654889042518000000", f.b);
		int rc2 = test_form(&f, 8, &s, 8, 1);
		printf("負の対照 (TlsSlots[63] = B + 8): 読み %s、書き %s\n", rc1 == 1 ? "食い違いを見つけた" : "見逃した",
		       rc2 == 1 ? "食い違いを見つけた" : "見逃した");
		if (rc1 != 1 || rc2 != 1)
			return 1;
	}

	/* 3. キャッシュと dyld */
	FILE *fp = fopen(forms_path, "r");
	struct stat sc = {0}, sd = {0};
	char line[256];
	if (!fp)
		printf("SKIP 共有キャッシュと dyld: %s が無い (mac_data が無い。tests/gstramp/mkforms.sh で作る)\n",
		       forms_path);
	while (fp && fgets(line, sizeof line, fp)) {
		if (line[0] == '#')
			continue;
		char hx[64], src[16];
		long cnt;
		if (sscanf(line, "%63s %ld %15s", hx, &cnt, src) != 3)
			continue;
		struct form f = {0};
		f.len = parse_hex(hx, f.b);
		if (f.len <= 0)
			continue;
		f.src = !strcmp(src, "dyld") ? "dyld" : "cache";
		test_form(&f, 32, f.src[0] == 'd' ? &sd : &sc, 0, 0);
	}
	if (fp) {
		fclose(fp);
		report("共有キャッシュ", &sc);
		report("dyld", &sd);
	}
	fails += sc.fail + sd.fail;

	/* 4. 手書き */
	struct stat sh = {0};
	shown_in_kind = 0;
	for (size_t k = 0; k < sizeof hand / sizeof hand[0]; k++) {
		struct form f = {.src = "hand", .name = hand[k].hex};
		f.name = hand[k].name;
		f.len = parse_hex(hand[k].hex, f.b);
		if (f.len <= 0) {
			printf("手書きの形が読めない: %s\n", hand[k].hex);
			fails++;
			continue;
		}
		int cls_rc = test_form(&f, 64, &sh, 0, 0);
		if (cls_rc == 2 && getenv("GSTRAMP_LIST")) {
			uint8_t t[GS_TRAMP_MAX + 16];
			int tl;
			printf("  走らせない: %s [%s] → %d\n", hand[k].hex, hand[k].name, gs_plan(f.b, f.len, t, &tl));
		}
	}
	report("手書き", &sh);
	fails += sh.fail;

	/* 5. sweep */
	struct opspec specs[128];
	int ns = sweep_specs(specs);
	static const int rexes[] = {0, 0x40, 0x41, 0x42, 0x44, 0x48, 0x4b, 0x4c, 0x4f, 0x45};
	struct stat sw = {0};
	shown_in_kind = 0;
	int seq = 0;
	for (int si = 0; si < ns; si++)
		for (int pf = 0; pf < 2; pf++)
			for (size_t ri = 0; ri < sizeof rexes / sizeof rexes[0]; ri++)
				for (int reg = 0; reg < 8; reg++) {
					const struct opspec *s = &specs[si];
					if (s->ext >= 0 && reg != s->ext)
						continue;
					for (int shape = 0; shape < NSHAPE; shape++) {
						struct form f = {.src = "sweep", .name = ""};
						int n = 0;
						if (s->sse && pf && s->mp)
							f.b[n++] = s->mp; /* 必須の接頭辞が 65 の前 */
						f.b[n++] = 0x65;
						if (s->sse && !pf && s->mp)
							f.b[n++] = s->mp;
						if (pf && !s->sse)
							f.b[n++] = 0x66;
						if (rexes[ri])
							f.b[n++] = (uint8_t)rexes[ri];
						for (int k = 0; k < s->nop; k++)
							f.b[n++] = s->op[k];
						n = emit_shape(f.b, n, shape, reg, seq++);
						if (n < 0)
							continue;
						int imm = pf ? s->imm66 : s->imm;
						if (rexes[ri] & 8 && s->imm == 4)
							imm = 4; /* REX.W の即値は imm32 */
						for (int k = 0; k < imm; k++)
							f.b[n++] = (uint8_t)rnd();
						f.len = n;
						test_form(&f, 4, &sw, 0, 0);
					}
				}
	report("sweep", &sw);
	fails += sw.fail;

	/* 6. sidt */
	fails += run_sidt();
	return fails;
}

int main(int argc, char **argv)
{
	setvbuf(stdout, NULL, _IONBF, 0);
	/*
	 * 1 つの論理 CPU に固定する。P コアと E コアのある CPU (Core Ultra 265K など) では、imul の後の SF/ZF/AF/PF の
	 * ような「未定義」のフラグがコアの種類で違い、元の命令とトランポリンを別のコアで走らせると食い違いに見えた
	 */
	SetThreadAffinityMask(GetCurrentThread(), 1);
	verbose_all = getenv("GSTRAMP_VERBOSE") != NULL;
	if (argc < 2) {
		fprintf(stderr, "使い方: gstramp-test.exe cache-forms.txt [seed]\n");
		return 2;
	}
	if (!reserve_tls63())
		return 1;
	uint64_t x = 0x1122334455667788ULL, y = 0;
	TlsSetValue(63, (void *)(uintptr_t)x);
	__asm__ volatile("mov %%gs:0x1678, %0" : "=r"(y));
	printf("TlsSetValue(63, %llx) を %%gs:0x%x から読むと %llx: %s\n", (unsigned long long)x, YDK_TSD_TEB_OFF,
	       (unsigned long long)y, x == y ? "合う" : "合わない");
	if (x != y)
		return 1;

	rs = argc > 2 ? strtoull(argv[2], NULL, 0) : 0x9e3779b97f4a7c15ULL;
	printf("乱数の種 0x%llx\n", (unsigned long long)rs);
	data = alloc_low(DATA_SZ, PAGE_READWRITE, 0x10000000);
	code = alloc_low(0x1000, PAGE_EXECUTE_READWRITE, 0x20000000);
	if (!data || !code) {
		printf("2 GB より下に領域を取れない\n");
		return 1;
	}
	Bv = (int64_t)(uintptr_t)(data + DATA_B);
	printf("領域 %p (B = %llx)、コード %p\n", (void *)data, (unsigned long long)Bv, (void *)code);
	AddVectoredExceptionHandler(1, veh);
	int fails = run_all(argv[1]);
	printf("%s\n", fails ? "食い違いあり" : "すべて合う");
	return fails ? 1 : 0;
}
