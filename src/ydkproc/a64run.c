/*
 * SPDX-License-Identifier: MIT
 *
 * ydkproc: arm64 のプロセスのスレッドを、JIT とインタプリタ (src/a64) で走らせる (internal/design/arm64.md の段 1、段 2、段 5)。
 * 環境変数: YDK_A64_JIT=0 でインタプリタだけ、YDK_A64_AOT=<ファイル> で変換したものを取っておく、
 * YDK_A64_DSC=<ディレクトリ> で共有キャッシュの分の変換 (a64aot build-dsc が作った <UUID>.aot) を使う、YDK_A64_STAT=1 で終わりに数を出す。
 *
 * XNU からは、このスレッドも x86_64 のスレッドに見える。rip と rsp には、いつも arm64 の pc と sp を入れて渡す:
 * - svc: x16 と x0〜x5 を x86_64 の syscall の形 (rax、rdi、rsi、rdx、r10、r8、r9) に写して枠に書き、いつもの往復をする。
 *   答えは rax、rdx、CF から x0、x1、NZCV の C に戻す (Mach のトラップは x0 だけで、フラグは変えない)
 * - メモリのフォルト: インタプリタが触って起きた例外を VEH が渡す。rip が変わらずに戻れば、ホストの例外の所から続ける (main.c の
 *   host_wait)。インタプリタは、命令がメモリを触り終えるまでレジスタを変えないので、その時の cpu がフォルトの時の正しい状態
 *   JIT のコードの中なら、a64_jit_fault が例外の CONTEXT と命令の表から cpu を揃える
 * - 止める頼み (uproc_stop): 走っている途中ではレジスタが揃わないので、インタプリタは A64_CHUNK 命令ごとに、JIT のコードは後ろ向きの
 *   分岐などで枠の a64_stop を見て、自分から渡す (YDK_UEV_STOP。XNU は AST だけを処理する)
 *
 * シグナル: XNU の x86_64 の sendsig が、ゲストのスタックに x86_64 の ucontext / mcontext を積み、rip を _sigtramp に、引数を rdi〜r9 に
 * 入れて戻す。引数の並びは arm64 と同じなので x0〜x5 に写し、mcontext だけを arm64 の形で作って ucontext から指させる。sigreturn の時に
 * x86_64 の mcontext へ指し直して渡し (シグナルのマスクと印の確かめは XNU がする)、レジスタは arm64 の mcontext から戻す。
 *
 * fork: 子に写るのはゲストのメモリと x86_64 のレジスタだけなので、渡す前に全部の状態を自分のスタックの下に書き、その番地を rbx で渡す。
 *
 * thread_get_state / thread_set_state と例外のポートの arm64 の形: XNU (src/xnu-arch/user_ydk.c) が、渡してある間に cpu を直に読み書きする。
 * 書いた時は枠の a64_set が立つので、止まっていた所 (変換したコードや svc の途中) を捨てて、新しい cpu から走り直す (take_set)。
 */
#include <windows.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <io.h>
#include <string.h>
#include <stddef.h>
#include <intrin.h>
#include "../ydkd-xnu/ushared.h"
#include "../a64/jit.h"
#include "a64run.h"

#define CF 1u
#define COMM_X86 0x7FFFFFE00000ull /* x86_64 の commpage (osfmk/i386/cpu_capabilities.h) */
#define A64_CHUNK 4096             /* 止める頼みを見る間隔 (命令) */
#define FORK_M1 0x59444b4136344631ull
#define FORK_M2 0x9e3779b97f4a7c15ull

enum { RAX = 0, RCX = 1, RDX = 2, RBX = 3, RSP = 4, RBP = 5, RSI = 6, RDI = 7, R8 = 8, R9 = 9, R10 = 10, R11 = 11, R12 = 12, R13 = 13, R14 = 14, R15 = 15 };

/* ゲストの構造 */
struct g_uctx { /* struct __darwin_ucontext64 (どちらの CPU でも同じ) */
	int32_t onstack;
	uint32_t sigmask;
	uint64_t ss_sp, ss_size;
	int32_t ss_flags, pad;
	uint64_t link, mcsize, mcontext;
};
struct g_x86_mc { /* struct __darwin_mcontext64 (x86_64) の頭 */
	uint16_t trapno, cpu;
	uint32_t err;
	uint64_t faultvaddr;
	uint64_t rax, rbx, rcx, rdx, rdi, rsi, rbp, rsp, r8, r9, r10, r11, r12, r13, r14, r15, rip, rflags, cs, fs, gs;
};
struct g_arm_mc { /* struct __darwin_mcontext64 (arm64): es、ss、ns */
	uint64_t far_;
	uint32_t esr, exception;
	uint64_t x[29], fp, lr, sp, pc;
	uint32_t cpsr, flags;
	union a64_v v[32];
	uint32_t fpsr, fpcr, pad[2];
};
_Static_assert(sizeof(struct g_uctx) == 56 && offsetof(struct g_uctx, mcontext) == 48, "ucontext");
_Static_assert(offsetof(struct g_x86_mc, rip) == 16 + 128, "x86 mcontext");
_Static_assert(sizeof(struct g_arm_mc) == 816 && offsetof(struct g_arm_mc, v) == 288, "arm64 mcontext");

#define PEND_N 8
#define SIGREC_N 64
struct a64_thr {
	struct a64_jthr j;  /* j.cpu: いつも「今戻るならここから」の状態 (JIT のコードの中では、例外の時に揃える) */
	int idx;            /* スロット番号 (S_svcfast からの O(1) 参照用) */
	volatile int busy;  /* 1: a64_run の外 (この中のフォルトでシグナルが来たら、途中で捨てずに pend に積む) */
	int npend;
	struct ydk_uregs pend[PEND_N];
	int sig_direct;     /* 1: pend[0] は、変換したコードの途中のフォルトの答え (止められた所は cpu のまま) */
	/* 積んだシグナルの ucontext と、XNU の作った mcontext の組 (sigreturn で指し直す)。longjmp で抜けた分は古い順に上書きする */
	struct {
		uint64_t uctx, mc, mcsize;
	} rec[SIGREC_N];
	unsigned nrec;
	uint32_t poison_seen; /* 確かめの版: 出した毒の回数 */
};
static struct a64_thr *thr[YDK_USLOTS];
static int jit_on = -1, stat_on; /* jit_on: -1 はまだ決めていない */
/* YDK_A64_STAT: このプロセスの一生 (最初の命令から終わりまで) の内訳。時間は rdtsc の数 */
static uint64_t st_born, st_fault_at[YDK_USLOTS];
static volatile LONG64 st_fault_n, st_fault_tsc, st_sys_n, st_sys_tsc;
/* 番号ごと (rax。0 は例外と止める頼み)。足すだけなので、スレッドが複数だと少しずれることがある */
static struct {
	uint32_t nr, n;
	uint64_t tsc;
} st_nr[128];
static void st_count(uint32_t nr, uint64_t tsc)
{
	for (unsigned k = 0, h = (nr ^ nr >> 24) & 127; k < 128; k++, h = (h + 1) & 127)
		if (!st_nr[h].n || st_nr[h].nr == nr) {
			st_nr[h].nr = nr;
			st_nr[h].n++;
			st_nr[h].tsc += tsc;
			return;
		}
}
#define JIT_AT 0x7e0000000000ull   /* 置き場。ydkproc の image (0x7f0000000000) の下で、ゲストは使わない */
#define JIT_SIZE ((size_t)1 << 30)

/* XNU の mach_absolute_time (x86_64 の libsyscall と同じく commpage の rtc_nanotime から)。プロセスをまたぐ時刻なので同じ値にする */
static uint64_t abs_time(void)
{
	const volatile uint8_t *p = (const volatile uint8_t *)COMM_X86;
	for (;;) {
		uint32_t gen = *(const volatile uint32_t *)(p + 0x68);
		uint64_t base = *(const volatile uint64_t *)(p + 0x50), ns = *(const volatile uint64_t *)(p + 0x60);
		uint32_t scale = *(const volatile uint32_t *)(p + 0x58), shift = *(const volatile uint32_t *)(p + 0x5c);
		_mm_lfence();
		uint64_t t = __rdtsc();
		_mm_lfence();
		if (gen && *(const volatile uint32_t *)(p + 0x68) == gen)
			return ns + (uint64_t)(((unsigned __int128)((t - base) << (shift & 63)) * scale) >> 32);
		_mm_pause();
	}
}

/*
 * gettimeofday を、x86_64 の commpage の時刻の欄 (XNU が毎秒書き直す) から答える。libsyscall の __commpage_gettimeofday_internal と同じ計算。
 * ふだんは libSystem が arm64 の commpage の欄 (a64_ydk.c の ydk_a64_comm_timestamp) から自分で答える。ここに来るのは
 * 欄が空の時 (commpage を作ってから 1 秒まで、ydk_a64_commtime=0) と、svc 116 を直に呼ぶもの。欄が古い時などは 0 (XNU に聞く)
 */
static int time_of_day(uint64_t tv, uint64_t tz, uint64_t mat)
{
	const volatile uint64_t *g = (const volatile uint64_t *)(COMM_X86 + 0xd0); /* 刻み、秒、秒の端数、1 刻みの端数、1 秒の刻み */
	if (tz || !tv)
		return 0;
	uint64_t tick, now, sec, frac, scale, per;
	do {
		tick = g[0];
		_mm_lfence();
		sec = g[1];
		frac = g[2];
		scale = g[3];
		per = g[4];
		now = abs_time();
	} while (tick != g[0]);
	if (!tick || now - tick >= per)
		return 0;
	unsigned __int128 f = (unsigned __int128)scale * (now - tick) + frac;
	struct {
		int64_t sec;
		int32_t usec, pad;
	} r = {(uint32_t)(sec + (uint64_t)(f >> 64)), (int32_t)((uint64_t)1000000 * (uint32_t)((uint64_t)f >> 32) >> 32), 0};
	memcpy((void *)(uintptr_t)tv, &r, sizeof r);
	if (mat)
		memcpy((void *)(uintptr_t)mat, &now, sizeof now);
	return 1;
}

static void __attribute__((noreturn)) give_up(int idx, const char *why)
{
	const struct a64_cpu *c = &thr[idx]->j.cpu;
	fprintf(stderr, "ydkproc: arm64: %s (pc %#llx、命令 %08x、x16 %#llx、戻された rip %#llx)\n", why, (unsigned long long)c->pc, c->insn,
		(unsigned long long)c->x[16], (unsigned long long)ydk_slot(idx)->regs.rip);
	fflush(stderr);
	TerminateProcess(GetCurrentProcess(), 3);
	for (;;)
		Sleep(INFINITE);
}

/* arm64 の PCB に FP (RBP)・LR (R14) が入っている目印 (ReportCrash の corpse 検査用。user_ydk.c と揃える) */
#define A64_PCB_MAGIC 0x4136345f52454753ull

/* main.c の VEH から: インタプリタの中で起きたフォルトを渡す前に、レジスタを arm64 の pc と sp にする */
void ydk_a64_fill(int idx, struct ydk_uregs *r, const void *context)
{
	struct a64_thr *t = thr[idx];
	if (!t->busy)
		a64_jit_fault(&t->j, context);
	st_fault_at[idx] = stat_on ? __rdtsc() : 0;
	if (t->npend) { /* シグナルを受けた後の片付けの途中: XNU から見た今の場所は、最後に向けられた所 */
		*r = t->pend[t->npend - 1];
		return;
	}
	uint64_t gs = r->gsbase;
	memset(r, 0, sizeof *r);
	r->rip = t->j.cpu.pc;
	r->gpr[RSP] = t->j.cpu.sp;
	r->gpr[RBP] = t->j.cpu.x[29];
	r->gpr[R13] = t->j.cpu.sp;
	r->gpr[R14] = t->j.cpu.x[30];
	r->gpr[R15] = A64_PCB_MAGIC;
	r->rflags = 0x202;
	r->gsbase = gs;
}

int ydk_a64_tbi(int idx, void *context)
{
	struct a64_thr *t = thr[idx];
	return !t->busy && jit_on && a64_jit_tbi(&t->j, context);
}
int ydk_a64_priv(int idx, void *context)
{
	struct a64_thr *t = thr[idx];
	return !t->busy && jit_on && a64_jit_priv(&t->j, context);
}

/*
 * main.c の VEH から: arm64 のプロセスで、印でも印付きの番地でもない #GP (このままゲストの SIGSEGV になる)。XNU に渡るのは最後にそろえた cpu
 * なので、本当の場所をここで残す: ホストの命令とその中身、変換したコードなら対応するゲストの pc。1 プロセス 2 回まで
 */
void ydk_a64_gp_report(int idx, const void *context)
{
	static volatile LONG n;
	const CONTEXT *c = context;
	struct a64_thr *t = thr[idx];
	if (InterlockedIncrement(&n) > 2)
		return;
	struct a64_where w = {0};
	const int in = jit_on > 0 && a64_jit_where((const void *)(uintptr_t)c->Rip, &w);
	uint8_t b[32] = {0};
	SIZE_T got = 0;
	ReadProcessMemory(GetCurrentProcess(), (LPCVOID)(uintptr_t)(c->Rip - 12), b, sizeof b, &got);
	char hex[32 * 3 + 1] = "";
	for (int k = 0; k < 32; k++)
		snprintf(hex + 3 * k, 4, k == 12 ? "[%02x" : " %02x", b[k]);
	fprintf(stderr, "ydkproc: arm64 #GP: rip %#llx (置き場から %+lld MB) 中 %d pc %#llx ブロック %#llx+%u/%u %s busy %d in_jit %d cpu.pc %#llx\n"
			"ydkproc: arm64 #GP: 命令%s\nydkproc: arm64 #GP: rax %#llx rcx %#llx rdx %#llx rbx %#llx rsp %#llx rbp %#llx rsi %#llx rdi %#llx r8 %#llx r9 %#llx r10 %#llx r11 %#llx r12 %#llx r13 %#llx r14 %#llx r15 %#llx (t %p)\n",
		(unsigned long long)c->Rip, (long long)(c->Rip - JIT_AT) >> 20, in, (unsigned long long)w.pc, (unsigned long long)w.bpc, w.off, w.bsize, w.stub ? w.stub : "", t->busy, t->j.in_jit,
		(unsigned long long)t->j.cpu.pc, hex, (unsigned long long)c->Rax, (unsigned long long)c->Rcx, (unsigned long long)c->Rdx, (unsigned long long)c->Rbx, (unsigned long long)c->Rsp,
		(unsigned long long)c->Rbp, (unsigned long long)c->Rsi, (unsigned long long)c->Rdi, (unsigned long long)c->R8, (unsigned long long)c->R9, (unsigned long long)c->R10, (unsigned long long)c->R11,
		(unsigned long long)c->R12, (unsigned long long)c->R13, (unsigned long long)c->R14, (unsigned long long)c->R15, (void *)&t->j);
	fflush(stderr);
}
/* XNU が cpu を書き換えていた: XNU の見せる場所がそこと違えば、その上にシグナルが来ている */
static void take_set(int idx)
{
	struct a64_thr *t = thr[idx];
	const struct ydk_uregs *r = &ydk_slot(idx)->regs;
	InterlockedExchange((volatile LONG *)&ydk_slot(idx)->a64_set, 0);
	t->npend = t->sig_direct = 0;
	if (r->rip != t->j.cpu.pc || r->gpr[RSP] != t->j.cpu.sp)
		t->pend[t->npend++] = *r;
}

static int is_signal(const struct ydk_uregs *r);

/*
 * XNU が pc だけを動かしたか (sp は同じで、シグナルでもない)。objc_msgSend の仲間は、メソッドの cache を読む所を XNU に登録してある
 * (task_restartable_ranges_register)。別のスレッドが古い cache を捨てる時、XNU はその中にいるスレッドの pc を「引き直し」の番地へ
 * 動かす (thread_reset_pcs_ast)。書くのは rip だけなので、ほかのレジスタは今の cpu のまま続ける。前はフォルトの答えをシグナルと取り違え、
 * signal_frame が x0〜x5 を 0 にして、無い ucontext (0x30) を読み、SpringBoard が objc_msgSendSuper2+120 で落ちた
 */
static int pc_only(const struct ydk_uregs *r, uint64_t pc, uint64_t sp)
{
	return r->rip != pc && r->gpr[RSP] == sp && !is_signal(r);
}
/* pc_only が起きたことを 1 プロセスに 1 回だけ残す */
static void pc_note(const char *where, uint64_t from, uint64_t to)
{
	static volatile LONG n;
	if (InterlockedIncrement(&n) > 1)
		return;
	fprintf(stderr, "ydkproc: arm64: XNU が pc を動かした (%s、%#llx → %#llx)\n", where, (unsigned long long)from, (unsigned long long)to);
	fflush(stderr);
}
/* シグナルの前に pc_only も起きていれば、止められた所 (cpu) の pc を動かした後の番地にする。r0 は XNU に渡した rip。next - 2 (syscall のやり直し) は除く */
static void sig_pc(struct a64_cpu *c, const struct ydk_uregs *r, uint64_t r0)
{
	const struct g_x86_mc *xm = (const struct g_x86_mc *)(uintptr_t)((const struct g_uctx *)(uintptr_t)r->gpr[R8])->mcontext;
	if (xm->rip != r0 && xm->rsp == c->sp && !(xm->rip & 3))
		c->pc = xm->rip;
}

/* main.c の host_wait から: フォルトの答えを見る。1: ホストの例外の所から続ける、0: シグナルを始める (ydk_a64_enter) */
int ydk_a64_resume(int idx)
{
	struct a64_thr *t = thr[idx];
	const struct ydk_uregs *r = &ydk_slot(idx)->regs;
	if (st_fault_at[idx]) {
		InterlockedIncrement64(&st_fault_n);
		InterlockedAdd64(&st_fault_tsc, (LONG64)(__rdtsc() - st_fault_at[idx]));
		st_fault_at[idx] = 0;
	}
	if (ydk_slot(idx)->a64_set) {
		take_set(idx);
		return 0;
	}
	uint64_t pc = t->npend ? t->pend[t->npend - 1].rip : t->j.cpu.pc, sp = t->npend ? t->pend[t->npend - 1].gpr[RSP] : t->j.cpu.sp;
	if (r->rip == pc && r->gpr[RSP] == sp)
		return 1;
	if (pc_only(r, pc, sp)) { /* フォルトの間に pc を動かされた: 途中の命令は捨て、そこから走り直す (busy なら片付けを続ける) */
		if (!t->busy)
			pc_note("フォルト", pc, r->rip);
		if (t->npend)
			t->pend[t->npend - 1].rip = r->rip;
		else
			t->j.cpu.pc = r->rip;
		return t->busy;
	}
	if (t->npend == PEND_N)
		give_up(idx, "片付けの途中に来たシグナルが多すぎる");
	t->sig_direct = !t->busy && !t->npend && is_signal(r);
	t->pend[t->npend++] = *r;
	return t->busy; /* busy なら片付けを終えてから (drain) */
}

/* 枠に書いてあるものを XNU に渡し、答えを待つ。レジスタは、ほかの項目を書いた *r を使う */
static struct ydk_uregs trip(int idx, const struct ydk_uregs *r, uint32_t kind, uint32_t code)
{
	struct ydk_uslot *s = ydk_slot(idx);
	struct a64_thr *t = thr[idx];
	uint64_t gs = s->regs.gsbase;
	s->regs = *r;
	if (t) {
		s->regs.gpr[RBP] = t->j.cpu.x[29];
		if (s->regs.gpr[R13] == 0)
			s->regs.gpr[R13] = t->j.cpu.sp;
		s->regs.gpr[R14] = t->j.cpu.x[30];
		s->regs.gpr[R15] = A64_PCB_MAGIC;
	}
	s->regs.gsbase = gs;
	s->regs.rflags = 0x202;
	s->kind = kind;
	s->code = code;
	s->addr = s->err = 0;
	uint64_t t0 = stat_on ? __rdtsc() : 0;
	ydk_slot_post(idx);
	ydk_slot_wait(idx);
	if (t0) {
		InterlockedIncrement64(&st_sys_n);
		t0 = __rdtsc() - t0;
		InterlockedAdd64(&st_sys_tsc, (LONG64)t0);
		st_count(kind == YDK_UEV_SYSCALL ? (uint32_t)r->gpr[RAX] : 0, t0);
	}
	ydk_a64_recycle(idx);
	if (s->fresh_fp == 2) {
		s->fresh_fp = 0;
		ydk_a64_exit_thread(idx);
	}
	if (s->fresh_fp) { /* このスレッドは終わり (bsdthread_terminate など)、器を新しいスレッドが使う */
		s->fresh_fp = 0;
		ydk_a64_enter(idx, ydk_hstack(idx), 1);
	}
	if (s->a64_set) {
		take_set(idx);
		ydk_a64_enter(idx, ydk_hstack(idx), 0);
	}
	return s->regs;
}

static void sys_result(struct a64_cpu *c, int mach, uint64_t rax, uint64_t rdx, uint64_t rflags)
{
	c->x[0] = rax;
	if (!mach) {
		c->x[1] = rdx;
		c->nzcv = rflags & CF ? A64_C : 0;
	}
}

/* r: XNU がシグナルのハンドラーへ向けたレジスタ。止められた所の状態は t->j.cpu */
static void signal_frame(int idx, const struct ydk_uregs *r)
{
	struct a64_thr *t = thr[idx];
	struct a64_cpu *c = &t->j.cpu;
	struct g_uctx *u = (struct g_uctx *)(uintptr_t)r->gpr[R8];
	struct g_arm_mc mc;
	const struct a64_cpu was = *c;
	uint64_t sp = (r->gpr[RSP] - sizeof mc) & ~15ull;
	/* ここから先の「今の場所」はハンドラーの入口。下の書き込みのフォルトで次のシグナルが来ても、その上に積まれる */
	c->pc = r->rip;
	c->sp = sp;
	c->x[0] = r->gpr[RDI];
	c->x[1] = r->gpr[RSI];
	c->x[2] = r->gpr[RDX];
	c->x[3] = r->gpr[RCX];
	c->x[4] = r->gpr[R8];
	c->x[5] = r->gpr[R9];
	c->ex_size = 0;
	const struct g_x86_mc *xm = (const struct g_x86_mc *)(uintptr_t)u->mcontext;
	memset(&mc, 0, sizeof mc);
	mc.far_ = xm->faultvaddr;
	switch (xm->trapno) {
	case 14: mc.esr = 0x92000007u | (xm->err & 2 ? 0x40 : 0); break; /* データの変換フォルト (EL0)、書きなら WnR */
	case 3: mc.esr = 0xf2000000u | (was.insn >> 5 & 0xffff); break;  /* brk */
	case 6: mc.esr = 0x02000000u; break;
	}
	memcpy(mc.x, was.x, sizeof mc.x);
	mc.fp = was.x[29];
	mc.lr = was.x[30];
	mc.sp = was.sp;
	mc.pc = was.pc;
	mc.cpsr = was.nzcv;
	memcpy(mc.v, was.v, sizeof mc.v);
	mc.fpsr = was.fpsr;
	mc.fpcr = was.fpcr;
	unsigned k = t->nrec++ % SIGREC_N;
	t->rec[k].uctx = r->gpr[R8];
	t->rec[k].mc = u->mcontext;
	t->rec[k].mcsize = u->mcsize;
	memcpy((void *)(uintptr_t)sp, &mc, sizeof mc);
	u->mcontext = sp;
	u->mcsize = sizeof mc;
}
/* 片付けの途中に来たシグナルを、来た順に積む */
static void drain(int idx)
{
	struct a64_thr *t = thr[idx];
	while (t->npend) {
		struct ydk_uregs r = t->pend[0];
		/* 積んでいる間のフォルトも pend の最後の場所を XNU に見せるので、終わってから詰める */
		struct a64_cpu *c = &t->j.cpu;
		if (t->sig_direct) {
			t->sig_direct = 0;
			sig_pc(c, &r, c->pc);
		}
		if (t->npend == 1) {
			t->npend = 0;
			signal_frame(idx, &r);
		} else {
			signal_frame(idx, &r);
			for (int i = 1; i < t->npend; i++)
				t->pend[i - 1] = t->pend[i];
			t->npend--;
		}
		(void)c;
	}
}

/*
 * 戻り先が変わっていた時: シグナルか、XNU がスレッドの状態をまるごと入れ替えたか (pthread.kext が作業スレッドを使い回す時。
 * workq_kernreturn から戻らずに、_start_wqthread から次の仕事を始める)。sendsig は ucontext (r8) をスタックの頭のすぐ上に積む。
 * 作業スレッドの r8 は印のビットなので、スタックの中を指さない
 */
static int is_signal(const struct ydk_uregs *r)
{
	return r->gpr[R8] - r->gpr[RSP] < 0x2000;
}

/* 枠のレジスタから始める (最初のスレッド、pthread の作ったスレッド、作業スレッド)。引数の並びは x86_64 と arm64 で同じ */
static void start_state(struct a64_cpu *c, const struct ydk_uregs *r)
{
	c->pc = r->rip;
	/* sp は揃えない: 最初のスレッドでは引数の並びの頭で、8 の倍数のことがある (本物と同じく dyld の入口が揃える) */
	c->sp = r->gpr[RSP];
	c->x[0] = r->gpr[RDI];
	c->x[1] = r->gpr[RSI];
	c->x[2] = r->gpr[RDX];
	c->x[3] = r->gpr[RCX];
	c->x[4] = r->gpr[R8];
	c->x[5] = r->gpr[R9];
	/*
	 * x29 も XNU の答えから (rbp。作業スレッドでは thread_set_wq_state64 が 0 にする)。前の仕事の値を残すと、使い回した作業スレッドの
	 * _pthread_wqthread が同じ番地にまた枠を作り、その枠が自分自身を指す。鎖をたどる側 (CoreSymbolication) は進んだかを見ないので、
	 * iOS の ReportCrashService が永久に回った
	 */
	c->x[29] = r->gpr[RBP];
	c->tpidrro_el0 = r->gsbase;
	c->ex_size = 0;
}

/* 往復の後。r0 は渡した rip (変わっていなければ、ふつうに戻った)。1: ふつうに戻った、0: シグナルを積んだか、別の状態で始めた */
static int after(int idx, const struct ydk_uregs *r, uint64_t r0)
{
	if (r->rip == r0 && r->gpr[RSP] == thr[idx]->j.cpu.sp)
		return 1;
	struct a64_cpu *c = &thr[idx]->j.cpu;
	if (is_signal(r)) {
		sig_pc(c, r, r0);
		signal_frame(idx, r);
	} else if (pc_only(r, r0, c->sp)) {
		pc_note("停止", r0, r->rip);
		c->pc = r->rip;
		c->ex_size = 0;
	} else {
		start_state(c, r);
	}
	return 0;
}

static void do_sigreturn(int idx, struct a64_cpu *c, uint64_t next)
{
	struct a64_thr *t = thr[idx];
	struct g_uctx *u = (struct g_uctx *)(uintptr_t)c->x[0];
	int k = -1;
	for (unsigned i = 1; i <= SIGREC_N && i <= t->nrec && k < 0; i++)
		if (t->rec[(t->nrec - i) % SIGREC_N].uctx == c->x[0])
			k = (int)((t->nrec - i) % SIGREC_N);
	struct ydk_uregs q = {.gpr = {[RAX] = 0x2000000 | 184, [RDI] = c->x[0], [RSI] = c->x[1], [RDX] = c->x[2], [RSP] = c->sp}, .rip = next};
	if (k < 0) { /* 知らない ucontext: XNU に断らせる */
		struct ydk_uregs r = trip(idx, &q, YDK_UEV_SYSCALL, 0);
		if (after(idx, &r, next))
			sys_result(c, 0, r.gpr[RAX], r.gpr[RDX], r.rflags);
		return;
	}
	struct g_arm_mc mc;
	memcpy(&mc, (const void *)(uintptr_t)u->mcontext, sizeof mc);
	struct g_x86_mc *xm = (struct g_x86_mc *)(uintptr_t)t->rec[k].mc;
	uint64_t armmc = u->mcontext;
	u->mcontext = t->rec[k].mc;
	u->mcsize = t->rec[k].mcsize;
	xm->rip = mc.pc;
	xm->rsp = mc.sp;
	struct ydk_uregs r = trip(idx, &q, YDK_UEV_SYSCALL, 0);
	if (r.rip == next && r.gpr[RSP] == c->sp && (r.rflags & CF)) { /* 断られた */
		u->mcontext = armmc;
		u->mcsize = sizeof mc;
		sys_result(c, 0, r.gpr[RAX], r.gpr[RDX], r.rflags);
		return;
	}
	memcpy(c->x, mc.x, sizeof mc.x);
	c->x[29] = mc.fp;
	c->x[30] = mc.lr;
	c->sp = mc.sp;
	c->pc = mc.pc;
	c->nzcv = mc.cpsr & 0xf0000000u;
	memcpy(c->v, mc.v, sizeof mc.v);
	c->fpsr = mc.fpsr;
	c->fpcr = mc.fpcr;
	c->ex_size = 0;
	(void)after(idx, &r, mc.pc); /* 戻る途中で次のシグナルが来ていれば、その上に積む */
}

/*
 * 見本取り (YDK_A64_PROF=<フォルダ>。速さを詰める時だけ): 別のスレッドが 1 ms ごとにゲストのスレッドを止めて rip を取る。終わる時 (leaving) に
 * <フォルダ>\p<pid>-<回>.txt へ、行き先ごとの数と、多いブロックの命令ごとの数とコードを書く。読むのは tools/a64/prof.py
 */
static HANDLE prof_th[YDK_USLOTS];
static char prof_dir[MAX_PATH];
static uint64_t dsc_base; /* 下の shared_region_check_np の答え */
#define JIT_IMAP_MAX 2048
static uint64_t *prof_buf;
static volatile LONG prof_n, prof_seq;
#define PROF_MAX (4u << 20)
static DWORD WINAPI prof_loop(void *arg)
{
	(void)arg;
	HANDLE tm = CreateWaitableTimerExW(NULL, NULL, 2 /* CREATE_WAITABLE_TIMER_HIGH_RESOLUTION */, TIMER_ALL_ACCESS);
	LARGE_INTEGER due = {.QuadPart = -10000};
	for (;;) {
		if (tm && SetWaitableTimer(tm, &due, 0, NULL, NULL, FALSE))
			WaitForSingleObject(tm, INFINITE);
		else
			Sleep(1);
		for (int i = 0; i < YDK_USLOTS; i++) {
			HANDLE h = prof_th[i];
			if (!h || SuspendThread(h) == (DWORD)-1)
				continue;
			CONTEXT x = {.ContextFlags = CONTEXT_CONTROL};
			const int ok = GetThreadContext(h, &x);
			ResumeThread(h);
			LONG k = prof_n;
			if (ok && k < (LONG)PROF_MAX) {
				prof_buf[k] = x.Rip;
				prof_n = k + 1;
			}
		}
	}
	return 0;
}
static void prof_start(void)
{
	const char *e = getenv("YDK_A64_PROF");
	if (!e || !*e || snprintf(prof_dir, sizeof prof_dir, "%s", e) >= (int)sizeof prof_dir)
		return;
	prof_buf = VirtualAlloc(NULL, PROF_MAX * sizeof *prof_buf, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
	HANDLE h = prof_buf ? CreateThread(NULL, 64 * 1024, prof_loop, NULL, 0, NULL) : NULL;
	if (h) {
		SetThreadPriority(h, THREAD_PRIORITY_TIME_CRITICAL);
		CloseHandle(h);
	} else {
		prof_dir[0] = 0;
	}
}
static void prof_add(int idx)
{
	if (!prof_dir[0])
		return;
	HANDLE h = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, GetCurrentThreadId());
	HANDLE old = InterlockedExchangePointer(&prof_th[idx], h);
	if (old)
		CloseHandle(old);
}
static int by_u64(const void *a, const void *b)
{
	uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
	return x < y ? -1 : x > y;
}
struct prof_blk {
	const uint8_t *host;
	uint64_t pc;
	uint32_t size, n, hits;
	int dsc;
	uint32_t first, last; /* 見本の並び (並べ替えた後) の、このブロックの範囲 */
};
static int by_hits(const void *a, const void *b)
{
	const struct prof_blk *x = a, *y = b;
	return x->hits < y->hits ? 1 : x->hits > y->hits ? -1 : 0;
}
static void prof_flush(void)
{
	LONG n = prof_n;
	if (!prof_dir[0] || n <= 0)
		return;
	char path[MAX_PATH + 64];
	snprintf(path, sizeof path, "%s\\p%lu-%ld.txt", prof_dir, GetCurrentProcessId(), InterlockedIncrement(&prof_seq));
	FILE *f = fopen(path, "w");
	/* 見本の写しとブロックの表は、使う時だけ取る (取っておく静的な場所にすると、どの ydkproc にもコミットが付く) */
	uint64_t *s = VirtualAlloc(NULL, (size_t)n * sizeof *s, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
	struct prof_blk *bl = VirtualAlloc(NULL, 65536 * sizeof *bl, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
	if (s)
		memcpy(s, prof_buf, (size_t)n * sizeof *s);
	prof_n = 0;
	if (!f || !s || !bl) {
		if (f)
			fclose(f);
		if (s)
			VirtualFree(s, 0, MEM_RELEASE);
		if (bl)
			VirtualFree(bl, 0, MEM_RELEASE);
		return;
	}
	qsort(s, (size_t)n, sizeof *s, by_u64);
	HMODULE self = GetModuleHandleA(NULL);
	/* 行き先ごと: jit (ブロックの中。共有キャッシュの分と、ほか)、stub:<名前>、mod:<モジュール>、other */
	uint32_t nb = 0, jit_d = 0, jit_o = 0, other = 0;
	static struct {
		const char *nm;
		uint32_t c;
	} cat[64];
	int nc = 0;
	for (LONG i = 0; i < n;) {
		LONG j = i;
		while (j < n && s[j] == s[i])
			j++;
		struct a64_where w;
		const int r = a64_jit_where((const void *)(uintptr_t)s[i], &w);
		const char *nm = NULL;
		char mod[64];
		if (r == 1) {
			if (nb && bl[nb - 1].host == w.bhost) {
				bl[nb - 1].hits += (uint32_t)(j - i);
				bl[nb - 1].last = (uint32_t)j;
			} else if (nb < 65536) {
				bl[nb++] = (struct prof_blk){w.bhost, w.bpc, w.bsize, w.n, (uint32_t)(j - i), w.dsc, (uint32_t)i, (uint32_t)j};
			}
			*(w.dsc ? &jit_d : &jit_o) += (uint32_t)(j - i);
		} else if (r == 2) {
			nm = w.stub;
		} else {
			HMODULE m = NULL;
			if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)(uintptr_t)s[i], &m) && m) {
				char full[MAX_PATH];
				DWORD l = GetModuleFileNameA(m, full, sizeof full);
				const char *b = l ? strrchr(full, '\\') : NULL;
				snprintf(mod, sizeof mod, "%s", m == self ? "ydkproc" : b ? b + 1 : "?");
				nm = mod;
			} else {
				other += (uint32_t)(j - i);
			}
		}
		if (nm) {
			int k = 0;
			while (k < nc && strcmp(cat[k].nm, nm))
				k++;
			if (k == nc && nc < 64)
				cat[nc++].nm = _strdup(nm), cat[k].c = 0;
			if (k < nc)
				cat[k].c += (uint32_t)(j - i);
		}
		i = j;
	}
	fprintf(f, "P pid %lu n %ld jit_dsc %u jit_other %u other %u dsc_base %llx\n", GetCurrentProcessId(), n, jit_d, jit_o, other, (unsigned long long)dsc_base);
	for (int k = 0; k < nc; k++)
		fprintf(f, "C %s %u\n", cat[k].nm, cat[k].c);
	/* ydkproc の中の多い所 (nm で関数を引く) */
	for (LONG i = 0; i < n;) {
		LONG j = i;
		while (j < n && s[j] == s[i])
			j++;
		HMODULE m = NULL;
		if (j - i >= 3 && a64_jit_where((const void *)(uintptr_t)s[i], &(struct a64_where){0}) == 0 &&
		    GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)(uintptr_t)s[i], &m) && m == self)
			fprintf(f, "X %llx %ld\n", (unsigned long long)s[i], j - i);
		i = j;
	}
	qsort(bl, nb, sizeof *bl, by_hits);
	static uint32_t off[JIT_IMAP_MAX + 1];
	for (uint32_t b = 0; b < nb && b < 60; b++) {
		const struct prof_blk *p = &bl[b];
		fprintf(f, "B %llx %llx %u %u %u %d\n", (unsigned long long)p->pc, (unsigned long long)(uintptr_t)p->host, p->size, p->n, p->hits, p->dsc);
		const uint32_t ni = a64_jit_imap(p->host, off, JIT_IMAP_MAX);
		if (!ni)
			continue;
		/* 命令ごとの数 (見本は番地の順に並んでいる) */
		uint32_t q = p->first;
		for (uint32_t k = 0; k < ni; k++) {
			uint32_t c = 0;
			while (q < p->last && s[q] < (uint64_t)(uintptr_t)p->host + off[k + 1])
				c++, q++;
			/* 見本のある命令と、その前後 3 つ */
			int hot = 0;
			for (int d = -3; d <= 3 && !hot; d++) {
				int64_t kk = (int64_t)k + d;
				if (kk < 0 || kk >= ni)
					continue;
				uint64_t lo = (uint64_t)(uintptr_t)p->host + off[kk], hi = (uint64_t)(uintptr_t)p->host + off[kk + 1];
				LONG a = p->first, z = p->last;
				while (a < z && s[a] < lo)
					a++;
				hot = a < z && s[a] < hi;
			}
			if (!hot)
				continue;
			const uint64_t pc = p->pc + 4ull * k;
			/* ゲストのメモリは直に触らない (終わる途中では外されていることがあり、フォルトがゲストのシグナルになる) */
			uint32_t word = 0;
			SIZE_T got = 0;
			if (!ReadProcessMemory(GetCurrentProcess(), (const void *)(uintptr_t)pc, &word, 4, &got) || got != 4)
				word = 0;
			fprintf(f, "I %llx %08x %u %u %u ", (unsigned long long)pc, word, off[k], off[k + 1] - off[k], c);
			for (uint32_t z = off[k]; z < off[k + 1]; z++)
				fprintf(f, "%02x", p->host[z]);
			fputc('\n', f);
		}
	}
	fclose(f);
	VirtualFree(s, 0, MEM_RELEASE);
	VirtualFree(bl, 0, MEM_RELEASE);
}

static int dsc_gone; /* 1: 共有領域を外した (dsc_removed) */
/* 終わる前 (exit、exec): 変換したものを取っておき、数を出す */
static void leaving(void)
{
	if (!jit_on)
		return;
	prof_flush();
	a64_aot_save((uint64_t)16 << 20);
	if (!dsc_gone) /* 共有領域の番地に別のものを置いたプロセス: よく使うページの一覧 (番地で覚える) に混ぜない */
		a64_aot_count();
	if (stat_on) {
		LARGE_INTEGER f, q;
		QueryPerformanceFrequency(&f);
		QueryPerformanceCounter(&q);
		static uint64_t q0, c0; /* rdtsc の刻み: 0.2 ms だけ見る */
		c0 = __rdtsc();
		q0 = (uint64_t)q.QuadPart;
		do
			QueryPerformanceCounter(&q);
		while ((uint64_t)q.QuadPart - q0 < (uint64_t)f.QuadPart / 5000);
		double ms = (double)(__rdtsc() - c0) / 0.2;
		char *line = malloc(8192); /* 1 文字ずつ書くと、1 プロセスに 300 ms かかった */
		if (line)
			setvbuf(stderr, line, _IOFBF, 8192);
		fprintf(stderr, "a64life: 一生 %.2f ms、システムコール %lld 回 %.2f ms、フォルト %lld 回 %.2f ms\n", (double)(c0 - st_born) / ms, st_sys_n, (double)st_sys_tsc / ms,
			st_fault_n, (double)st_fault_tsc / ms);
		a64_jit_print(stderr);
		extern void a64_aot_detail(void *file);
		a64_aot_detail(stderr);
		uint64_t poison = 0; /* 確かめの版 (jit.c の A64_FLAGCHECK): しまうのを省いたフラグを読んだ回数。ふつうの版では 0 */
		for (int i = 0; i < YDK_USLOTS; i++)
			poison += thr[i] ? thr[i]->j.pad : 0;
		if (poison)
			fprintf(stderr, "a64jit: NG フラグの毒を読んだ %llu 回\n", (unsigned long long)poison);
		if (thr[1] && thr[1]->j.ras_base) /* 戻り番地を積む所 (jit.c の S_enter が 64 KB の境目にそろえる)。YDK_A64_STACK_TOUCH の内に収まっていること */
			fprintf(stderr, "a64jit: 戻り番地の置き場: スタックの上端から %llu KB 下\n", (unsigned long long)(ydk_hstack(1) - thr[1]->j.ras_base) >> 10);
		fprintf(stderr, "a64sys:"); /* 番号の頭: 1 は Mach、2 は BSD、3 は機種ごと */
		for (int k = 0; k < 128; k++)
			if (st_nr[k].n)
				fprintf(stderr, " %x.%u:%u/%.0f", st_nr[k].nr >> 24, st_nr[k].nr & 0xffffff, st_nr[k].n, (double)st_nr[k].tsc * 1000 / ms);
		fprintf(stderr, " (番号:回数/µs)\n");
		setvbuf(stderr, NULL, _IONBF, 0);
		free(line);
	}
}
/* 番地の中身が入れ替わりうる呼び出しの後: そこのコードの変換を捨てる (IC IVAU は出ない) */
static void remapped(int64_t n, const uint64_t *x, const struct a64_cpu *c)
{
	uint64_t va = 0, len = 0;
	switch (n) {
	case 73: case 489: va = x[0]; len = x[1]; break;                  /* munmap、mremap_encrypted */
	case 197: va = c->x[0]; len = c->nzcv & A64_C ? 0 : x[1]; break;  /* mmap */
	case -12: va = x[1]; len = x[2]; break;                           /* mach_vm_deallocate */
	case -10: case -15:                                               /* mach_vm_allocate、mach_vm_map */
		if (c->x[0] == 0) {
			va = *(const uint64_t *)(uintptr_t)x[1];
			len = x[2];
		}
		break;
	}
	if (len)
		a64_jit_inval(va, len);
}

/*
 * ydkproc 自身が頼む Mach のトラップ (ゲストの svc の答えを c に入れた後、同じスレッドで)。ふつうに戻れば 1 で、*ret は rax。
 * シグナルなどで別の所から始める時は、ゲストの svc と同じに扱って 0 (c はゲストの svc の答えのままなので、そこへ戻る)
 */
static int own_trap(int idx, struct a64_cpu *c, uint32_t trapno, const uint64_t a[5], uint64_t *ret)
{
	uint64_t next = c->pc, sp = (c->sp - 128 - 32) & ~15ull;
	struct ydk_uregs q = {.gpr = {[RAX] = 0x1000000u | trapno, [RDI] = a[0], [RSI] = a[1], [RDX] = a[2], [R10] = a[3], [R8] = a[4], [RSP] = sp, [RCX] = next, [R11] = 0x202}, .rip = next};
	struct ydk_uregs r = trip(idx, &q, YDK_UEV_SYSCALL, 0);
	if (r.gpr[RSP] == sp && r.rip == next) {
		*ret = r.gpr[RAX];
		return 1;
	}
	if (r.gpr[RSP] == sp && r.rip == next - 2)
		return 0; /* やり直しの印: 頼まずにやめる */
	if (!is_signal(&r))
		start_state(c, &r);
	else
		signal_frame(idx, &r);
	return 0;
}

#include "../a64/tbfix.h" /* tb_fixes (timebase の直しの表。arch 層の arm64e の影も使う) */
#include "../a64/tbfile.h" /* tb_files (共有キャッシュの外の Mach-O の分) */
static uint64_t dsc_base; /* shared_region_check_np の答え (このプロセスの共有キャッシュの頭) */
#define DSC_REGION 0x180000000ull     /* arm64 の共有領域 (XNU の SHARED_REGION_BASE_ARM64) */
#define DSC_REGION_LEN 0x280000000ull /* SHARED_REGION_SIZE_ARM64 (10 GB) */
static int tb_on = -1;

static int tb_enabled(void)
{
	if (tb_on < 0) {
		const char *e = getenv("YDK_A64_TBFIX");
		tb_on = !(e && e[0] == '0');
	}
	return tb_on;
}

/* 表 fx (番地の順) の nf 個を、番地に slide を足した所へ書く。戻り値は書いた数 */
static int tb_apply(int idx, struct a64_cpu *c, const struct tb_fix *fx, size_t nf, uint64_t slide)
{
	uint64_t task = 0, kr = 0;
	LARGE_INTEGER q0, q1, qf;
	QueryPerformanceCounter(&q0);
	int pages = 0, done = 0;
	for (size_t i = 0; i < nf;) {
		/* 同じページの項目を [i, j) にまとめ、元の中身と合うものだけ書く (別の版か、もう直した fork の子は合わない) */
		uint64_t pg = (fx[i].va + slide) & ~0xfffull;
		size_t j = i;
		uint32_t hit = 0; /* 合った項目の印 (ページに 32 個まで) */
		for (; j < nf && ((fx[j].va + slide) & ~0xfffull) == pg; j++) {
			const struct tb_fix *f = &fx[j];
			if (j - i < 32 && !memcmp((const void *)(uintptr_t)(f->va + slide), f->old, f->n * 4)) /* ゲストのメモリ */
				hit |= 1u << (j - i);
		}
		size_t k0 = i;
		i = j;
		if (!hit)
			continue;
		if (!task && !own_trap(idx, c, 28, (const uint64_t[5]){0}, &task)) /* task_self_trap */
			return done;
		if (!own_trap(idx, c, 14, (const uint64_t[5]){task, pg, 4096, 0, 0x10 | 2 | 1}, &kr)) /* mach_vm_protect: COPY | WRITE | READ */
			return done;
		if (kr) {
			fprintf(stderr, "ydkproc: arm64: %s の timebase を直せない (mach_vm_protect %#llx)\n", fx[k0].what, (unsigned long long)kr);
			continue;
		}
		for (size_t k = k0; k < j; k++) {
			if (!(hit >> (k - k0) & 1))
				continue;
			volatile uint32_t *w = (volatile uint32_t *)(uintptr_t)(fx[k].va + slide);
			for (uint32_t m = 0; m < fx[k].n; m++)
				if (fx[k].put[m] != fx[k].old[m])
					w[m] = fx[k].put[m];
			done++;
		}
		if (!own_trap(idx, c, 14, (const uint64_t[5]){task, pg, 4096, 0, 1}, &kr)) /* 読みだけに戻す */
			return done;
		/* 表に足した後で .dmaot を作り直していなければ、このページはファイルに載っている。a64_jit_inval だとファイルを丸ごと使わなくなるので、ページだけ外す
		 * (外したプロセスの ydkproc は使い回せない。作り直せば、載っていないので何も起きない) */
		a64_jit_inval_code(pg, 4096);
		pages++;
	}
	if (stat_on && pages) {
		QueryPerformanceCounter(&q1);
		QueryPerformanceFrequency(&qf);
		fprintf(stderr, "a64tbfix: %d か所 (%d ページ) を直した、%.0f µs\n", done, pages, (double)(q1.QuadPart - q0.QuadPart) * 1e6 / (double)qf.QuadPart);
	}
	return done;
}

static void tb_fix(int idx, struct a64_cpu *c)
{
	if (!tb_enabled() || !dsc_base)
		return;
	const uint8_t *h = (const uint8_t *)(uintptr_t)dsc_base; /* ゲストのメモリ (フォルトすれば XNU が置く) */
	uint8_t head[0x68];
	memcpy(head, h, sizeof head);
	if (memcmp(head, "dyld_v1  arm64e", 16))
		return;
	/* ydk_a64_tbfix_k=1: XNU が共有領域の submap を 1 度だけ直し済み。arm64 commpage の印と UUID が合えば 18 ページに触らず抜ける */
	const uint8_t *cm = (const uint8_t *)(uintptr_t)0xFFFFFCFC0ull;
	if (!memcmp(cm, "YDKTBFIX", 8) && !memcmp(cm + 8, head + 0x58, 16))
		return;
	uint32_t moff;
	uint64_t unslid;
	memcpy(&moff, head + 0x10, 4);
	memcpy(&unslid, h + moff, 8); /* 1 つ目の mapping の番地 */
	uint64_t slide = dsc_base - unslid;
	/* 表はキャッシュの版ごと (UUID で選ぶ)。知らない版は 25G342 の表のまま: 元の中身が合わないので何も書かない */
	unsigned nfu = 0;
	const struct tb_fix *fx = tb_table(head + 0x58, &nfu);
	tb_apply(idx, c, fx, (size_t)nfu, slide);
}

/*
 * shared_region_check_np(NULL) の後: XNU が共有領域をプロセスから外した。iOS シミュレーターのプログラムでは、Mac の dyld が頭を聞いた後でこれを呼び、
 * dyld_sim が iOS 用のキャッシュを同じ領域の中 (0x1C0000000) に置く。頭の番地を忘れ、そこにあったコードの変換を全部捨てる。忘れずにいた時は、
 * libpthread の初めの bsdthread_register の後の tb_fix が外した頭を読んで SIGBUS になり、launchd_sim が起き上がらなかった (2026-12-24)
 */
static void dsc_removed(void)
{
	extern volatile long a64_dsc_state; /* aot.c。1 のままだと、領域の中のコードを初めて走らせる時に、一覧の覚えている頭 (もう無い) を読む */
	dsc_base = 0;
	dsc_gone = 1;
	if (!jit_on)
		return;
	extern void a64_aot_region_gone(void);
	InterlockedExchange(&a64_dsc_state, 0);
	a64_jit_inval(DSC_REGION, DSC_REGION_LEN);
	a64_aot_region_gone();
}

/*
 * exec の後: カーネルがスタックの頭に置いた、プログラムの Mach-O の番地 (dyld の受け取る KernelArgs の 1 つ目) から、先に変換した物を探す。
 * pthread の作ったスレッドも start_state を通るが、そちらは x0 に pthread の番地が入っている
 */
static void exec_img(const struct a64_cpu *c)
{
	if (!jit_on || c->x[0] || c->x[1] || c->x[2] || (c->sp & 7))
		return;
	const uint64_t mh = *(const uint64_t *)(uintptr_t)c->sp; /* ゲストのメモリ */
	if (mh >= 0x100000000ull && mh < DSC_REGION && !(mh & 0xfff))
		a64_img_note(mh);
}

/* mmap の後: 共有キャッシュの外の Mach-O (tbfile.h) の __TEXT なら直して 1 (先に変換した物は、直す前の命令から作ってあるので使わない)。x は頼んだ引数、c->x[0] が置いた所 */
static int tb_mapped(int idx, struct a64_cpu *c, const uint64_t *x)
{
	size_t k = 0;
	if (!(x[2] & 4) || (x[3] & 0x1000)) /* PROT_EXEC で、MAP_ANON でないもの */
		return 0;
	if (x[1] == TB_SIM_TEXT && tb_enabled()) { /* iOS シミュレーターの共有キャッシュ (dyld_sim が置く) */
		const uint64_t at = c->x[0];
		uint8_t head[0x68];
		memcpy(head, (const void *)(uintptr_t)at, sizeof head); /* ゲストのメモリ */
		if (!memcmp(head, "dyld_v1   arm64", 16) && !memcmp(head + 0x58, tb_uuid_sim27, 16))
			tb_apply(idx, c, tb_fixes_sim27, sizeof tb_fixes_sim27 / sizeof *tb_fixes_sim27, at - TB_SIM_VA);
		if (jit_on && !memcmp(head, "dyld_v1   arm64", 16) && at == TB_SIM_VA) /* 先に変換した物があれば、初めて走らせる時に写す */
			a64_sim_note(at, x[1], head + 0x58);
		return 0;
	}
	while (k < sizeof tb_files / sizeof *tb_files && tb_files[k].text != x[1])
		k++;
	if (k == sizeof tb_files / sizeof *tb_files || !tb_enabled())
		return 0;
	const uint64_t base = c->x[0];
	const uint8_t *h = (const uint8_t *)(uintptr_t)base; /* ゲストのメモリ (フォルトすれば XNU が置く) */
	uint32_t w[8];
	memcpy(w, h, sizeof w); /* mach_header_64: magic、cputype、…、ncmds、sizeofcmds */
	if (w[0] != 0xfeedfacfu || w[1] != 0x100000cu || w[5] > 16384 - 32)
		return 0;
	for (uint32_t i = 0, o = 32; i < w[4] && o + 24 <= 32 + w[5]; i++) {
		uint32_t lc[2];
		memcpy(lc, h + o, sizeof lc);
		if (lc[0] == 0x1b) { /* LC_UUID */
			for (k = 0; k < sizeof tb_files / sizeof *tb_files; k++)
				if (tb_files[k].text == x[1] && !memcmp(tb_files[k].uuid, h + o + 8, 16)) {
					const int done = tb_apply(idx, c, tb_files[k].fx, tb_files[k].n, base);
					if (tb_files[k].fx == tb_VirtualAudio_ios27) { /* 読むのは audiomxd だけ。当たらないと音が出ないので、いつも書く */
						fprintf(stderr, "ydkproc: arm64: VirtualAudio を %d / %u か所直した\n", done, tb_files[k].n);
						fflush(stderr);
					}
					return 1;
				}
			return 0;
		}
		if (lc[1] < 8)
			return 0;
		o += lc[1];
	}
	return 0;
}

static int jc_keep_on(void)
{
	static int v = -1;
	if (v < 0) {
		const char *e = getenv("YDK_A64_JC_KEEP");
		v = e && *e && strcmp(e, "0") != 0 ? 1 : 0;
	}
	return v;
}

/* 副作用フック不要な頻出 syscall か (1: 引数 <= 6 でスタック書込み不要, 2: 引数 7〜8 で x6〜x8 をスタック渡し, 0: 従来経路) */
static int is_fast_svc_nr(int64_t n)
{
	switch (n) {
	/* BSD (引数 <= 6) */
	case 3: case 4: case 5: case 6: case 7: case 10: case 12: case 15: case 16:
	case 20: case 23: case 24: case 25: case 33: case 37: case 39: case 41: case 42: case 43:
	case 46: case 47: case 48: case 54: case 58: case 60: case 75: case 90: case 92: case 93: case 95:
	case 97: case 98: case 104: case 105: case 106: case 117: case 118: case 120: case 121:
	case 128: case 131: case 132: case 133: case 135: case 136: case 137: case 153: case 154:
	case 169: case 170: case 188: case 189: case 190: case 194: case 195: case 199: case 200: case 201: case 202:
	case 220: case 221: case 226: case 228: case 234: case 235: case 236: case 238: case 240:
	case 266: case 274: case 286: case 327: case 328: case 329: case 330: case 331: case 334:
	case 336: case 338: case 339: case 340: case 344: case 345: case 346: case 349: case 350:
	case 360: case 362: case 367: case 368: case 372:
	case 396: case 397: case 398: case 399: case 400: case 401: case 402: case 403: case 404:
	case 406: case 407: case 414: case 415: case 423: case 428: case 430: case 431:
	case 463: case 464: case 466: case 469: case 470: case 472: case 473: case 483:
	case 521: case 522: case 524: case 530:
	/* Mach traps (引数 <= 6。remapped 対象の -10/-12/-15 は除く) */
	case -16: case -17: case -18: case -19: case -20: case -21: case -22:
	case -23: case -24: case -25: case -26: case -27: case -28: case -29:
	case -33: case -34: case -35: case -36: case -37: case -38: case -39:
	case -43: case -59: case -60: case -61: case -70: case -72: case -76:
	case -89: case -90: case -91: case -92: case -93: case -94: case -95:
		return 1;
	/* 引数 7〜8 の頻出 Mach IPC / 同期 / kevent 系 (-77 は previous の 7 引数) */
	case -31: case -32: case -47: case -77:
	case 301: case 302: case 303: case 304: case 305: case 306: case 307: case 308:
	case 369: case 374: case 375: case 461: case 478:
		return 2;
	default:
		return 0;
	}
}

/* S_svcfast から呼ばれる高速 syscall 往復 (1:即再開 2:完了済みだが A64_LIMIT で抜ける 0:従来 A64_SVC へ) */
static int ydk_a64_svc_fast(struct a64_jthr *j)
{
	struct a64_thr *t = (struct a64_thr *)j;
	int idx = t->idx;
	struct ydk_ushared *sh = ydk_shared();
	struct ydk_uslot *s = ydk_slot(idx);
	if (__builtin_expect(stat_on || t->npend || sh->a64_ss[idx] ||
			     sh->a64_dbg_n != __atomic_load_n(&sh->a64_dbg_seen, __ATOMIC_ACQUIRE), 0))
		return 0;
	struct a64_cpu *c = &j->cpu;
	int64_t n = (int32_t)c->x[16];
	/* ローカル完結の超高速トラップ */
	if (n == -3) {
		c->x[0] = abs_time();
		return 1;
	}
	if (n == -4) {
		c->x[0] = abs_time() + *(const volatile uint64_t *)(COMM_X86 + 0xc0);
		return 1;
	}
	if (n == 116 && time_of_day(c->x[0], c->x[1], c->x[2])) {
		sys_result(c, 0, 0, 0, 0);
		return 1;
	}
	int fk = is_fast_svc_nr(n);
	if (!fk)
		return 0;
	uint64_t next = c->pc;
	int mach = n < 0;
	uint64_t nr = mach ? (0x1000000u | (uint32_t)-n) : (0x2000000u | (uint32_t)n);
	uint64_t sp = c->sp;
	if (fk == 2) {
		sp = (sp - 128 - 32) & ~15ull;
		uint64_t more[4] = {0, c->x[6], c->x[7], c->x[8]};
		memcpy((void *)(uintptr_t)sp, more, sizeof more);
	}
	uint64_t gs = s->regs.gsbase;
	s->regs.gpr[RAX] = nr;
	s->regs.gpr[RDI] = c->x[0];
	s->regs.gpr[RSI] = c->x[1];
	s->regs.gpr[RDX] = c->x[2];
	s->regs.gpr[R10] = c->x[3];
	s->regs.gpr[R8] = c->x[4];
	s->regs.gpr[R9] = c->x[5];
	s->regs.gpr[RSP] = sp;
	s->regs.gpr[RBP] = c->x[29];
	s->regs.gpr[RCX] = next;
	s->regs.gpr[R11] = 0x202;
	s->regs.rip = next;
	s->regs.rflags = 0x202;
	s->regs.gsbase = gs;
	s->kind = YDK_UEV_SYSCALL;
	s->code = 0;
	s->addr = s->err = 0;
	t->busy = 1;
	__atomic_signal_fence(__ATOMIC_SEQ_CST);
	ydk_slot_post(idx);
	ydk_slot_wait(idx);
	/* 使い回し・スレッド終了・状態書換え・a64_stop が来た場合は安全に処理 */
	ydk_a64_recycle(idx);
	if (s->fresh_fp == 2) {
		s->fresh_fp = 0;
		ydk_a64_exit_thread(idx);
	}
	if (s->fresh_fp) {
		s->fresh_fp = 0;
		ydk_a64_enter(idx, ydk_hstack(idx), 1);
	}
	if (s->a64_set) {
		take_set(idx);
		ydk_a64_enter(idx, ydk_hstack(idx), 0);
	}
	const struct ydk_uregs r = s->regs;
	if (__builtin_expect(r.gpr[RSP] == sp && r.rip == next, 1)) {
		sys_result(c, mach, r.gpr[RAX], r.gpr[RDX], r.rflags);
		if (__builtin_expect(s->a64_stop || sh->a64_ss[idx] ||
				     sh->a64_dbg_n != __atomic_load_n(&sh->a64_dbg_seen, __ATOMIC_ACQUIRE), 0))
			return 2;
		t->busy = 0;
		__atomic_signal_fence(__ATOMIC_SEQ_CST);
		return 1;
	}
	/* やり直し・シグナル・別状態開始は処理して A64_LIMIT で a64_loop へ戻る */
	if (r.gpr[RSP] == sp && r.rip == next - 2) {
		c->pc = next - 4;
	} else if (!is_signal(&r)) {
		start_state(c, &r);
		if (jit_on)
			a64_dmap_bin_probe(c->pc);
		exec_img(c);
	} else {
		const struct g_x86_mc *xm = (const struct g_x86_mc *)(uintptr_t)((const struct g_uctx *)(uintptr_t)r.gpr[R8])->mcontext;
		if (xm->rip == next - 2)
			c->pc = next - 4;
		else
			sys_result(c, mach, xm->rax, xm->rdx, xm->rflags);
		signal_frame(idx, &r);
	}
	return 2;
}

static void svc(int idx, struct a64_cpu *c)
{
	uint64_t next = c->pc; /* もう svc の次 */
	int64_t n = (int32_t)c->x[16]; /* XNU は w16 を見る */
	uint64_t nr;
	int mach = 0;
	if ((uint32_t)n == 0x80000000u && c->x[3] == 2) { /* cthread self を決める。XNU にも知らせる (thread_fast_set_cthread_self64) */
		nr = 0x3000003;
		c->tpidrro_el0 = c->x[0];
		mach = 1;
	} else if ((uint32_t)n == 0x80000000u && c->x[3] == 3) {
		c->x[0] = c->tpidrro_el0;
		return;
	} else if ((uint32_t)n == 0x80000000u) {
		c->pc = next - 4;
		struct ydk_uregs q = {.gpr = {[RSP] = c->sp}, .rip = c->pc}, r = trip(idx, &q, YDK_UEV_EXCEPTION, 6);
		(void)after(idx, &r, c->pc);
		return;
	} else if (n == -3) {
		c->x[0] = abs_time();
		return;
	} else if (n == -4) {
		c->x[0] = abs_time() + *(const volatile uint64_t *)(COMM_X86 + 0xc0);
		return;
	} else if (n == 116 && time_of_day(c->x[0], c->x[1], c->x[2])) {
		sys_result(c, 0, 0, 0, 0);
		return;
	} else if (n == 184 && (uint32_t)c->x[1] != 0x40000000u && (uint32_t)c->x[1] != 0x80000000u) {
		do_sigreturn(idx, c, next);
		return;
	} else if (n < 0) {
		nr = 0x1000000u | (uint32_t)-n;
		mach = 1;
	} else {
		nr = 0x2000000u | (uint32_t)n;
	}
	uint64_t sp = c->sp;
	if (n != 2 && n != 66) {
		/* x86_64 の syscall は 7 個目からの引数を rsp + 8 から読む (arm64 は x6〜x8)。red zone の下に置き、rsp をそこに見せる */
		sp = (sp - 128 - 32) & ~15ull;
		uint64_t more[4] = {0, c->x[6], c->x[7], c->x[8]};
		memcpy((void *)(uintptr_t)sp, more, sizeof more);
	}
	/*
	 * rbp には x29 を見せる (XNU は syscall で rbp を使わず、after も読まない)。ydkd-xnu の uproc_dump が枠の rbp から
	 * 呼び出しの鎖をたどるため (arm64 のフレームの記録も [前の fp, 戻り先] で x86 と同じ形)。無いと arm64 のプロセスの鎖が空だった
	 */
	struct ydk_uregs q = {.gpr = {[RAX] = nr, [RDI] = c->x[0], [RSI] = c->x[1], [RDX] = c->x[2], [R10] = c->x[3], [R8] = c->x[4], [R9] = c->x[5], [RSP] = sp, [RBP] = c->x[29], [RCX] = next, [R11] = 0x202}, .rip = next};
	if (n == 2 || n == 66) { /* fork、vfork */
		struct {
			uint32_t n, gone; /* gone: 1 共有領域を外した (iOS シミュレーター)、2 その共有キャッシュを置いた */
			uint64_t sva, stext;
			uint8_t suuid[16];
			struct a64_imgref r[A64_IMGREF_MAX];
		} im = {0};
		im.n = jit_on > 0 ? a64_img_export(im.r, A64_IMGREF_MAX) : 0;
		im.gone = (dsc_gone ? 1 : 0) | (jit_on > 0 && a64_sim_export(&im.sva, &im.stext, im.suuid) ? 2 : 0);
		const size_t iml = offsetof(typeof(im), r) + im.n * sizeof im.r[0]; /* cpu の後ろに、先に変換した物の席の一覧 */
		uint64_t at = (c->sp - 128 - sizeof *c - iml) & ~63ull;
		memcpy((void *)(uintptr_t)at, c, sizeof *c);
		memcpy((void *)(uintptr_t)(at + sizeof *c), &im, iml);
		q.gpr[RBX] = at;
		q.gpr[R12] = FORK_M1;
		q.gpr[R13] = FORK_M2;
	}
	if (n == 1 || n == 59 || n == 244)
		leaving();
	if (n == 515 || n == 516 || n == 544) {
		static int a64_ulock = -1;
		if (a64_ulock < 0) {
			const char *e = getenv("YDK_A64_ULOCK");
			a64_ulock = e && e[0] == '1';
		}
		struct ydk_uregs lr;
		if (a64_ulock && ydk_a64_try_ulock(idx, &q, &lr)) {
			sys_result(c, 0, lr.gpr[RAX], 0, lr.rflags);
			return;
		}
	}
	const uint64_t x[4] = {c->x[0], c->x[1], c->x[2], c->x[3]};
	struct ydk_uregs r = trip(idx, &q, YDK_UEV_SYSCALL, 0);
	if (r.gpr[RSP] == sp && r.rip == next) {
		sys_result(c, mach, r.gpr[RAX], r.gpr[RDX], r.rflags);
		if (jit_on)
			remapped(n, x, c);
		if (n == 197 && !(c->nzcv & A64_C)) {
			if (!tb_mapped(idx, c, x) && jit_on && (x[2] & 4) && !(x[3] & 0x1000) && x[1] >= 16384) /* 実行できるファイル: 先に変換した物があれば使う */
				a64_img_note(c->x[0]);
		}
		/* shared_region_check_np: 共有キャッシュの頭の番地が返る (dyld は、ページインの時のつなぎ込みを終える合図に -1 も渡す) */
		if (n == 294 && !(c->nzcv & A64_C) && x[0] && !(x[0] & 7) && x[0] < (1ull << 47)) {
			dsc_base = *(const uint64_t *)(uintptr_t)x[0];
			a64_aot_region(dsc_base);
			if (jit_on && jc_keep_on())
				a64_dmap_jc_restore(&thr[idx]->j);
		}
		if (n == 294 && !(c->nzcv & A64_C) && !x[0])
			dsc_removed();
		/* bsdthread_register (libpthread の初め。dyld の後で、共有キャッシュのコードはまだほとんど走っていない): timebase の決め打ちを直す */
		if (n == 366 && !(c->nzcv & A64_C))
			tb_fix(idx, c);
	} else if (r.gpr[RSP] == sp && r.rip == next - 2) { /* やり直し (x86 の syscall は 2 バイト): svc からもう一度 */
		c->pc = next - 4;
	} else if (!is_signal(&r)) {
		start_state(c, &r);
		if (jit_on)
			a64_dmap_bin_probe(c->pc);
		exec_img(c);
	} else { /* シグナル。syscall の答えは、XNU が積んだ「止められた所」のレジスタの中 */
		const struct g_x86_mc *xm = (const struct g_x86_mc *)(uintptr_t)((const struct g_uctx *)(uintptr_t)r.gpr[R8])->mcontext;
		if (xm->rip == next - 2)
			c->pc = next - 4;
		else
			sys_result(c, mach, xm->rax, xm->rdx, xm->rflags);
		signal_frame(idx, &r);
	}
}

/* ほかのプロセス (デバッガー) が書いた所の、変換したコードを捨てる。変換したコードへ入る前に、全部のスレッドが見る。終わるまで、ほかのスレッドも待つ */
static void __attribute__((noinline, cold)) dbg_drain(struct ydk_ushared *sh)
{
	static SRWLOCK lk = SRWLOCK_INIT;
	AcquireSRWLockExclusive(&lk);
	for (;;) {
		const uint32_t n = __atomic_load_n(&sh->a64_dbg_n, __ATOMIC_ACQUIRE);
		if (n == sh->a64_dbg_seen)
			break;
		if (n - sh->a64_dbg_seen > YDK_A64DBG_N) {
			fprintf(stderr, "ydkproc: デバッガーの書いた所が %u 個溜まり、古い %u 個は分からない\n", n - sh->a64_dbg_seen, n - sh->a64_dbg_seen - YDK_A64DBG_N);
			if (jit_on)
				a64_jit_inval(0x100000000ull, (1ull << 47) - 0x100000000ull);
			sh->a64_dbg_seen = n - YDK_A64DBG_N;
		}
		for (uint32_t k = sh->a64_dbg_seen; k != n; k++) {
			const uint64_t at = sh->a64_dbg[k % YDK_A64DBG_N].addr, len = sh->a64_dbg[k % YDK_A64DBG_N].len;
			if (jit_on && at < 1ull << 47 && len <= 1ull << 40)
				a64_jit_inval_code(at, len);
		}
		__atomic_store_n(&sh->a64_dbg_seen, n, __ATOMIC_RELEASE);
	}
	ReleaseSRWLockExclusive(&lk);
}

static void __attribute__((noreturn)) a64_loop(int idx)
{
	struct ydk_ushared *sh = ydk_shared();
	struct a64_thr *t = thr[idx];
	struct a64_cpu *c = &t->j.cpu;
	struct ydk_uslot *s = ydk_slot(idx);
	for (;;) {
		drain(idx);
		if (__builtin_expect(sh->a64_dbg_n != __atomic_load_n(&sh->a64_dbg_seen, __ATOMIC_ACQUIRE), 0))
			dbg_drain(sh);
		const int ss = sh->a64_ss[idx]; /* デバッガーが 1 命令ずつ進めている */
		t->busy = 0;
		__atomic_signal_fence(__ATOMIC_SEQ_CST);
		enum a64_stop st = __builtin_expect(ss, 0) ? a64_run(c, 1) : jit_on ? a64_jit_run(&t->j) : a64_run(c, A64_CHUNK);
		__atomic_signal_fence(__ATOMIC_SEQ_CST);
		t->busy = 1;
		if (t->j.pad && t->j.pad != t->poison_seen) { /* 確かめの版 (jit.c の A64_FLAGCHECK) だけ: 毒を読んだ。シグナルで終わるプロセスでも分かるよう、その時に出す */
#ifdef A64_FLAGCHECK
			fprintf(stderr, "a64jit: NG フラグの毒を読んだ (pid %lu、のべ %u 回、読んだ pc %#llx、今の pc %#llx)\n", GetCurrentProcessId(), t->j.pad, (unsigned long long)t->j.poison_pc, (unsigned long long)c->pc);
#endif
			t->poison_seen = t->j.pad;
		}
		uint32_t code;
		switch (st) {
		case A64_SVC:
			svc(idx, c);
			break;
		case A64_LIMIT:
			break;
		case A64_BRK: code = 3; goto exc;    /* T_INT3 */
		case A64_ALIGN:
			fprintf(stderr, "ydkproc: arm64: 揃っていない番地 (命令 %08x、pc %#llx、sp %#llx、x0 %#llx、x1 %#llx、x8 %#llx)\n", c->insn, (unsigned long long)c->pc,
				(unsigned long long)c->sp, (unsigned long long)c->x[0], (unsigned long long)c->x[1], (unsigned long long)c->x[8]);
			code = 13; goto exc; /* T_GENERAL_PROTECTION */
		default:
			fprintf(stderr, "ydkproc: arm64: 知らない命令 %08x (pc %#llx)\n", c->insn, (unsigned long long)c->pc);
			code = 6; /* T_INVALID_OPCODE → SIGILL */
		exc: {
			struct ydk_uregs q = {.gpr = {[RSP] = c->sp}, .rip = c->pc}, r = trip(idx, &q, YDK_UEV_EXCEPTION, code);
			(void)after(idx, &r, c->pc); /* 向きが変わらなければ、同じ命令をもう一度 (本物と同じ) */
			break;
		}
		}
		if (__builtin_expect(ss, 0) && sh->a64_ss[idx] && (st == A64_LIMIT || st == A64_SVC)) { /* 1 命令済んだ */
			struct ydk_uregs q = {.gpr = {[RSP] = c->sp}, .rip = c->pc}, r = trip(idx, &q, YDK_UEV_EXCEPTION, 1 /* T_DEBUG */);
			(void)after(idx, &r, c->pc);
			continue;
		}
		if (s->a64_stop && InterlockedExchange((volatile LONG *)&s->a64_stop, 0)) {
			struct ydk_uregs q = {.gpr = {[RSP] = c->sp}, .rip = c->pc}, r = trip(idx, &q, YDK_UEV_STOP, 0);
			(void)after(idx, &r, c->pc);
		}
	}
}

/* インタプリタのスタックの上で: 初めてなら枠のレジスタからスレッドを作り、フォルトの後のシグナルなら (drain が) フレームを積んで走る */
static void __attribute__((noreturn, used)) a64_entry(int idx, int first)
{
	struct a64_thr *t = thr[idx];
	struct a64_cpu *c = &t->j.cpu;
	t->busy = 1;
	a64_jit_abandon(&t->j);
	if (first && !st_born)
		st_born = __rdtsc();
	if (first) {
		const struct ydk_uregs r = ydk_slot(idx)->regs; /* 下のフォルトで枠は書き換わる */
		InterlockedExchange((volatile LONG *)&ydk_slot(idx)->a64_set, 0);
		t->npend = t->sig_direct = 0;
		t->nrec = 0;
		t->j.ras_touched = 0; /* 枠再利用で新しい Windows スレッドの別スタックになった時、ガードページを確実に触り直す */
		st_fault_at[idx] = 0;
		a64_init(c);
		c->pc = r.rip;
		c->sp = r.gpr[RSP];
		if (r.gpr[R12] == FORK_M1 && r.gpr[R13] == FORK_M2) { /* fork の子: 親が置いた状態から */
			struct a64_cpu p;
			memcpy(&p, (const void *)(uintptr_t)r.gpr[RBX], sizeof p);
			*c = p;
			c->pc = r.rip;
			c->ex_size = 0;
			sys_result(c, 0, r.gpr[RAX], r.gpr[RDX], r.rflags);
		} else { /* 最初のスレッドと、pthread の作ったスレッド (引数の並びは x86_64 と同じ) */
			start_state(c, &r);
		}
		ydk_slot(idx)->a64_cpu = (uint64_t)(uintptr_t)c;
		c->counter = abs_time;
		c->icache_inval = NULL;
		if (jit_on) {
			a64_jit_thread(&t->j, &ydk_slot(idx)->a64_stop);
			const int child = r.gpr[R12] == FORK_M1 && r.gpr[R13] == FORK_M2;
			if (idx == 1 && !child) {
				a64_dmap_bin_probe(c->pc);
				exec_img(c);
			}
			if (child) { /* 親の、先に変換した物の席 (svc の fork の所で cpu の後ろに書いた) */
				struct {
					uint32_t n, gone;
					uint64_t sva, stext;
					uint8_t suuid[16];
					struct a64_imgref r[A64_IMGREF_MAX];
				} im;
				const uint64_t at = r.gpr[RBX] + sizeof(struct a64_cpu);
				memcpy(&im, (const void *)(uintptr_t)at, offsetof(typeof(im), r));
				if (im.gone & 1) /* 親が共有領域を外していれば、子にも無い: Mac の共有キャッシュがあるつもりで頭を読まない */
					dsc_removed();
				if (im.gone & 2)
					a64_sim_note(im.sva, im.stext, im.suuid);
				if (im.n && im.n <= A64_IMGREF_MAX) {
					memcpy(im.r, (const void *)(uintptr_t)(at + offsetof(typeof(im), r)), im.n * sizeof im.r[0]);
					a64_img_import(im.r, im.n);
				}
				if (idx == 1 && jc_keep_on() && !(im.gone & 1))
					a64_dmap_jc_restore(&t->j);
			}
		}
		prof_add(idx);
	}
	a64_loop(idx);
}

/* スレッドの状態の置き場と、最初のスレッドなら JIT を用意する。作り置きの ydkproc では、ゲストのスレッドが来る前に済ませておく */
void ydk_a64_warm(int idx)
{
	if (!thr[idx])
		thr[idx] = VirtualAlloc(NULL, sizeof(struct a64_thr), MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
	if (!thr[idx]) {
		fprintf(stderr, "ydkproc: arm64: 状態の置き場を取れない\n");
		TerminateProcess(GetCurrentProcess(), 3);
	}
	thr[idx]->idx = idx;
	if (jit_on < 0) { /* 最初のスレッド */
		/* コンソール無しで起こされると stderr の FILE がどこにもつながっていない (fd 2 は main.c が ydkd-xnu の stderr の写しにしてある) */
		if (_fileno(stderr) < 0 && freopen("NUL", "w", stderr))
			_dup2(2, _fileno(stderr)), setvbuf(stderr, NULL, _IONBF, 0);
		const char *e = getenv("YDK_A64_JIT");
		/* 置き場の大きさ (MB) と区画の数を変える (試験と比べるため。区画 1 は、使い回さなかった前の動き) */
		const char *mb = getenv("YDK_A64_JIT_MB"), *sg = getenv("YDK_A64_JIT_SEG");
		const size_t jsz = mb && atoi(mb) >= 16 && atoi(mb) <= 1024 ? (size_t)atoi(mb) << 20 : JIT_SIZE;
		a64_jit_segs = sg && *sg ? atoi(sg) : (int)(jsz >> 22);
		int on = e && *e == '0' ? 0 : a64_jit_init(JIT_AT, jsz);
		if (!on && !(e && *e == '0')) {
			fprintf(stderr, "ydkproc: arm64: JIT を始められない (%lu)。インタプリタで走る\n", GetLastError());
			fflush(stderr);
		}
		e = getenv("YDK_A64_STAT");
		stat_on = e && *e && *e != '0';
		a64_jit_count = stat_on && *e == '2';
		if (on) {
			const char *fs = getenv("YDK_A64_FAST_SVC");
			if (!(fs && *fs == '0'))
				a64_jit_set_svc_fast(ydk_a64_svc_fast);
			prof_start();
		}
		e = getenv("YDK_A64_BISECT");
		if (e && strchr(e, '-')) {
			a64_jit_lo = (uint32_t)strtoul(e, NULL, 0);
			a64_jit_hi = (uint32_t)strtoul(strchr(e, '-') + 1, NULL, 0);
		}
		e = getenv("YDK_A64_LAZYVIEW"); /* 0: 共有のファイルを丸ごと写す (比べるため) */
		a64_view_lazy(!(e && *e == '0'));
		e = getenv("YDK_A64_AOT");
		if (on && e && *e && strcmp(e, "0"))
			a64_aot_open(e, 0);
		/*
		 * 共有キャッシュの分のファイル (<UUID>.aot) の置き場。a64aot build-dsc が作る。YDK_A64_DSC はフォルダそのもの (試験)、
		 * YDK_A64_AOTROOT は根 (ydkd-xnu が --a64 の時に渡す。フォルダは、その下のこの変換器の分。a64_dsc_vdir)
		 */
		e = getenv("YDK_A64_DMAP");
		if (on && e && *e && strcmp(e, "0"))
			a64_dmap_mode(1);
		e = getenv("YDK_A64_DSC");
		if (on && e && *e && strcmp(e, "0"))
			a64_dsc_dir(e);
		else if (on && !e && (e = getenv("YDK_A64_AOTROOT")) && *e) {
			char d[MAX_PATH];
			if (a64_dsc_vdir(e, d, sizeof d))
				a64_dsc_dir(d);
		}
		jit_on = on;
	}
}

int ydk_a64_clean(int idx)
{
	for (int i = 0; i < YDK_USLOTS; i++)
		if (i != idx && thr[i])
			return 0; /* ほかのスレッドがいた (ydkd-xnu が先に外しているはず) */
	if (!jit_on || !thr[idx])
		return 0;
	if (jc_keep_on())
		a64_dmap_jc_save(&thr[idx]->j);
	if (!a64_aot_recycle())
		return 0;
	dsc_base = 0;
	dsc_gone = 0;
	a64_jc_ensure(&thr[idx]->j);
	memset(thr[idx], 0, sizeof *thr[idx]); /* スレッドの一覧は a64_jit_rewind が空にした */
	thr[idx]->idx = idx;
	st_born = st_fault_at[idx] = 0;
	st_fault_n = st_fault_tsc = st_sys_n = st_sys_tsc = 0;
	if (stat_on)
		memset(st_nr, 0, sizeof st_nr);
	return 1;
}

void ydk_a64_thread_exit(int idx)
{
	if (idx <= 0 || idx >= YDK_USLOTS)
		return;
	struct a64_thr *t = thr[idx];
	if (t) {
		if (jit_on > 0)
			a64_jit_thread_del(&t->j);
		ydk_slot(idx)->a64_cpu = 0;
		thr[idx] = NULL;
		VirtualFree(t, 0, MEM_RELEASE);
	}
	if (prof_th[idx]) {
		CloseHandle(prof_th[idx]);
		prof_th[idx] = NULL;
	}
}

int ydk_a64_trim(void)
{
	if (jit_on <= 0)
		return 0;
	for (int i = 1; i < YDK_USLOTS; i++) {
		struct a64_thr *t = thr[i];
		if (!t)
			continue;
		if (t->j.in_jit || __atomic_load_n(&t->j.act, __ATOMIC_ACQUIRE) || !t->busy || t->npend)
			return 0;
	}
	a64_aot_trim();
	a64_jit_trim();
	return 1;
}

/*
 * ホストのスタックの上端 hstack の下は host_wait が使う (フォルトのたびに頭から) ので、インタプリタは YDK_A64_STACK_GAP だけ下で走る。
 * first が 0 (シグナル) の時は、前のインタプリタの枠を捨てて頭から (状態は cpu に揃っている)
 */
void __attribute__((noreturn)) ydk_a64_enter(int idx, uint64_t hstack, int first)
{
	ydk_a64_warm(idx);
	uint64_t sp = ((hstack - YDK_A64_STACK_GAP) & ~(uint64_t)15) - 40;
	__asm__ volatile("movq %0, %%rsp\n\tjmp a64_entry" : : "r"(sp), "c"(idx), "d"(first) : "memory");
	__builtin_unreachable();
}