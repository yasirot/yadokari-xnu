/*
 * SPDX-License-Identifier: MIT
 *
 * ydkproc: yadokari-xnu のユーザーのプロセス (internal/design/common-base.md の 4.2 の B、internal/design/x1-plan.md の
 * 「busybox までの道筋」)。XNU のタスク 1 つにつき ydkd-xnu が 1 つ起動する。
 *
 * - メモリはカーネルが持つ。ydkd-xnu が XNU の pmap に合わせて、物理メモリのセクションをこのプロセスの番地に直接置く
 *   (MapViewOfFile3)。ここでは何も読み込まない
 * - ゲストのスレッドは ydkd-xnu が CreateRemoteThread で作る。入口 (guest_entry) は枠のイベントを待ち、枠に書かれた
 *   レジスタでゲストのコードへ飛ぶ (RtlRestoreContext)
 * - ゲストのトラップは VEH で受ける。書き換えた syscall (int3; nop = CC 90)、ページフォルト、そのほかの例外を枠に
 *   書き、CONTEXT を写して、スレッドをホストのスタックの host_wait へ向けてすぐ戻る。host_wait がカーネルに渡し、
 *   書き戻されたレジスタでゲストへ戻る (RtlRestoreContext。src/ydkd-xnu/ushared.h の往復)。VEH の中で待たないのは、
 *   カーネルがゲストのスタック (Windows が例外の記録を積んだ所) にシグナルのフレームを書くため
 * - カーネルはユーザーのモードのスレッドを、ydkd-xnu から SuspendThread でその場で止めることもある (uproc_stop)
 *
 * 起動: ydkproc.exe <共有のセクションのハンドル (16 進)> <mailbox のセクションのハンドル (16 進)>
 * (どちらも ydkd-xnu が継承させたハンドル)
 *
 * - syscall の速い経路: hostfs が書き換えた syscall はトランポリンから ydk_sys_entry に来る。例外を使わずに枠に書いて
 *   渡し、空回りで待って戻る (下の「syscall の速い経路」)
 *
 * Windows は例外の記録をゲストの rsp のすぐ下に積むので、VEH の口では red zone を使うゲストのコードは壊れる (自分で
 * 作るものは -mno-red-zone。本当の対策はデバッガーの口でトラップを受けること)。
 */
#include <windows.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include "../ydkd-xnu/ushared.h"
#include "../ydkd-xnu/gsabs.h"
#include "../ydkd-xnu/rzcount.h"
#include "../ydkd-xnu/gstramp.h"
#include "../core/x86dec.h"
#include "a64run.h"
#include "../a64/jit.h"
#include <string.h>
#include <io.h>
#include <intrin.h>
#include <cpuid.h>
#include <stddef.h>

static struct ydk_ushared *sh;
static struct ydk_umailbox *mb;
static DWORD tls_slot;
static uint64_t sys_spin_ticks;
static DWORD hctx_ex_len;
typedef LONG(NTAPI *nt_set_event_fn)(HANDLE, LONG *);
typedef LONG(NTAPI *nt_wait_fn)(HANDLE, BOOLEAN, LARGE_INTEGER *);
static nt_set_event_fn nt_set_event;
static nt_wait_fn nt_wait;

/* x86 のトラップの番号 (osfmk/i386/trap.h) と、ページフォルトの誤りの印 */
#define T_DIVIDE_ERROR 0
#define T_DEBUG 1
#define T_INT3 3
#define T_INVALID_OPCODE 6
#define T_GENERAL_PROTECTION 13
#define T_PF_WRITE 0x2
#define T_PF_USER 0x4
#define T_PF_EXECUTE 0x10

static inline uint64_t tsc_now(void)
{
	return __rdtsc();
}

static void ctx_to_regs(const CONTEXT *c, struct ydk_uregs *r)
{
	const DWORD64 *g = &c->Rax; /* CONTEXT の Rax から R15 は並んでいる */
	for (int i = 0; i < 16; i++)
		r->gpr[i] = g[i];
	r->rip = c->Rip;
	r->rflags = c->EFlags;
}

static void regs_to_ctx(const struct ydk_uregs *r, CONTEXT *c)
{
	DWORD64 *g = &c->Rax;
	for (int i = 0; i < 16; i++)
		g[i] = r->gpr[i];
	c->Rip = r->rip;
	/* 特権の印 (IOPL、VM、RF など) は変えさせない。CF、PF、AF、ZF、SF、TF、DF、OF と、AC、ID だけ */
	c->EFlags = (c->EFlags & ~0x240dd5u) | ((DWORD)r->rflags & 0x240dd5u) | 0x202u;
}

/*
 * 枠ごとの、ホストの側の置き場。Windows は例外の記録 (CONTEXT など) と VEH の呼び出しをゲストの rsp の下に積むが、
 * カーネルはそこにシグナルのフレームを書く (sendsig)。なので VEH はカーネルに渡す前に CONTEXT をここへ写し、
 * ゲストのスレッドをホストのスタック (guest_entry が使っていたスタック) の host_wait へ向けて、すぐ戻る。待つのも
 * ゲストへ戻るのも host_wait がする。ゲストのスタックは、渡した後は Windows の側からは触らない
 */
static CONTEXT *hctx[YDK_USLOTS]; /* 使う枠だけ遅延確保 (XSTATE が使えない時の控え) */
static PCONTEXT hctx_ex[YDK_USLOTS]; /* CONTEXT_XSTATE 付き (YMM0..YMM15 を壊さず復元する) */
static void *hctx_ex_mem[YDK_USLOTS]; /* hctx_ex[idx] の VirtualAlloc 先頭 (解放用) */
static uint8_t hctx_has_ex[YDK_USLOTS];
static uint64_t hstack[YDK_USLOTS];
static int htrap[YDK_USLOTS]; /* 1: VEH がトラップを枠に書いた (host_wait がカーネルに渡す) */
static void stack_touch_a64(void);
static int ha64[YDK_USLOTS];  /* arm64 のプロセス: 1 ならこの枠でインタプリタが走っている (a64run.c) */

static CONTEXT *hctx_fb(int idx)
{
	if (!hctx[idx])
		hctx[idx] = VirtualAlloc(NULL, sizeof(CONTEXT), MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
	return hctx[idx];
}

static void hctx_init_slot(int idx)
{
	if (hctx_ex[idx] || !hctx_ex_len)
		return;
	void *mem = VirtualAlloc(NULL, (hctx_ex_len + 4095) & ~4095u, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
	if (!mem)
		return;
	PCONTEXT pc = NULL;
	DWORD len = hctx_ex_len;
	if (InitializeContext(mem, CONTEXT_CONTROL | CONTEXT_INTEGER | CONTEXT_FLOATING_POINT | CONTEXT_XSTATE, &pc, &len)) {
		hctx_ex_mem[idx] = mem;
		hctx_ex[idx] = pc;
	} else {
		VirtualFree(mem, 0, MEM_RELEASE);
	}
}

void __attribute__((noreturn)) ydk_a64_exit_thread(int idx)
{
	ydk_a64_thread_exit(idx);
	if (idx > 0 && idx < YDK_USLOTS) {
		if (hctx_ex_mem[idx]) {
			VirtualFree(hctx_ex_mem[idx], 0, MEM_RELEASE);
			hctx_ex_mem[idx] = NULL;
		}
		hctx_ex[idx] = NULL;
		hctx_has_ex[idx] = 0;
		if (hctx[idx]) {
			VirtualFree(hctx[idx], 0, MEM_RELEASE);
			hctx[idx] = NULL;
		}
		htrap[idx] = 0;
		ha64[idx] = 0;
		hstack[idx] = 0;
		HANDLE ec = (HANDLE)(uintptr_t)sh->slot[idx].ev_child;
		if (ec) {
			sh->slot[idx].ev_child = 0;
			CloseHandle(ec);
		}
	}
	ExitThread(0);
}

struct ydk_ushared *ydk_shared(void)
{
	return sh;
}

struct ydk_uslot *ydk_slot(int idx)
{
	return &sh->slot[idx];
}

uint64_t ydk_hstack(int idx)
{
	return hstack[idx];
}

/* 枠に書いたトラップをカーネルに渡す */
void ydk_slot_post(int idx)
{
	struct ydk_uslot *s = &sh->slot[idx];
	s->t_post = tsc_now();
	InterlockedExchange((volatile LONG *)&s->state, US_PENDING);
	/* 見張っている CPU がいれば共通の mailbox に触らない (sys_post と同じ。読み専用で監視キャッシュラインを汚さない) */
	if (!__atomic_load_n(&s->kernel_watching, __ATOMIC_ACQUIRE)) {
		YDK_PEND_SET(mb, sh->upid);
		InterlockedIncrement((volatile LONG *)&mb->count);
		if (!mb->kernel_spinning) {
			if (nt_set_event)
				nt_set_event((HANDLE)(uintptr_t)sh->wake_child, NULL);
			else
				SetEvent((HANDLE)(uintptr_t)sh->wake_child);
		}
	}
}

void ydk_slot_wait(int idx)
{
	struct ydk_uslot *s = &sh->slot[idx];
	/* 答え (state が US_USER) を少しの間、空回りで待ち、来なければイベントで眠る (ushared.h の YDK_SPIN_US) */
	if (s->state != US_USER && sys_spin_ticks) {
		InterlockedExchange((volatile LONG *)&s->child_spinning, 1);
		uint64_t t0 = tsc_now();
		do {
			YieldProcessor();
		} while (s->state != US_USER && tsc_now() - t0 < sys_spin_ticks);
		InterlockedExchange((volatile LONG *)&s->child_spinning, 0);
	}
	while (s->state != US_USER) {
		if (nt_wait)
			nt_wait((HANDLE)(uintptr_t)s->ev_child, FALSE, NULL);
		else
			WaitForSingleObject((HANDLE)(uintptr_t)s->ev_child, INFINITE);
	}
	if (s->t_run && s->t_post) {
		s->n_trips++;
		s->sum_wait += s->t_pick - s->t_post;
		s->sum_kernel += s->t_run - s->t_pick;
		s->sum_resume += tsc_now() - s->t_run;
		s->t_post = 0;
	}
	if (sh->a64)
		s->t_run = tsc_now(); /* 走り始めた時刻 (arch 層の ut_fold がプログラムの CPU 時間に使う。眠りから起きるまでを入れない) */
}

/* カーネルに渡して待ち、書き戻されたレジスタでゲストへ戻る (ホストのスタックで動く) */
static void __attribute__((noreturn)) host_wait(int idx)
{
	struct ydk_uslot *s = &sh->slot[idx];
	if (htrap[idx]) {
		/* VEH が戻ってから渡す (渡すとカーネルはゲストのスタックに書きうる) */
		htrap[idx] = 0;
		ydk_slot_post(idx);
	}
	ydk_slot_wait(idx);
	if (s->fresh_fp == 2 && sh->a64) {
		s->fresh_fp = 0;
		ydk_a64_exit_thread(idx);
	}
	if (s->fresh_fp) {
		s->fresh_fp = 0;
		hctx_has_ex[idx] = 0;
		ha64[idx] = 0;
	}
	if (sh->a64) {
		ydk_a64_recycle(idx);
		/* arm64 のプロセス (a64run.c): 初めてならインタプリタを始める。インタプリタの中のフォルトの後なら、例外の所から続けるか、シグナルへ */
		if (!ha64[idx]) {
			ha64[idx] = 1;
			hctx_init_slot(idx);
			stack_touch_a64();
			ydk_a64_enter(idx, hstack[idx], 1);
		}
		if (!ydk_a64_resume(idx))
			ydk_a64_enter(idx, hstack[idx], 0);
		RtlRestoreContext(hctx_has_ex[idx] && hctx_ex[idx] ? hctx_ex[idx] : hctx_fb(idx), NULL);
		abort();
	}
	CONTEXT *c = (hctx_has_ex[idx] && hctx_ex[idx]) ? hctx_ex[idx] : hctx_fb(idx);
	regs_to_ctx(&s->regs, c);
	/* VEH の口: スレッドの TSD の基点を TEB の TlsSlots[63] に (%gs のトランポリンが読む) */
	__writegsqword(YDK_TSD_TEB_OFFSET, s->regs.gsbase);
	RtlRestoreContext(c, NULL);
	abort(); /* ここには来ない */
}

/*
 * arm64 の使い回し (版 17)。ゲストのスレッドは 1 本だけで、もう終わっている。ホストのスタックの頭から、前のゲストのものを消して、作り置きと同じ形で
 * 次を待つ (次の始まりは fresh_fp の道)
 */
static void __attribute__((noreturn, used)) a64_recycle_entry(int idx)
{
	struct ydk_uslot *s = &sh->slot[idx];
	_mm_setcsr(0x1f80);
	htrap[idx] = ha64[idx] = hctx_has_ex[idx] = 0;
	if (hctx[idx])
		memset(hctx[idx], 0, sizeof *hctx[idx]);
	int ok = ydk_a64_clean(idx);
	/* 使っていたスタック (コミットされている下端から、ここより 4 KB 下まで) */
	uint64_t hi = ((uint64_t)(uintptr_t)__builtin_frame_address(0) - 4096) & ~4095ull;
	MEMORY_BASIC_INFORMATION mbi;
	if (VirtualQuery((void *)(uintptr_t)hi, &mbi, sizeof mbi) == sizeof mbi && mbi.State == MEM_COMMIT) {
		uint64_t lo = (uint64_t)(uintptr_t)mbi.BaseAddress;
		if (hi > lo)
			memset((void *)(uintptr_t)lo, 0, hi - lo);
	}
	s->fresh_fp = 0;
	InterlockedExchange((volatile LONG *)&s->state, US_FREE);
	InterlockedExchange((volatile LONG *)&sh->a64_recycle, ok ? 2 : 3);
	host_wait(idx);
}
void ydk_a64_recycle(int idx)
{
	if (sh->a64_recycle != 1)
		return;
	uint64_t sp = (hstack[idx] & ~(uint64_t)15) - 40;
	__asm__ volatile("movq %0, %%rsp\n\tjmp a64_recycle_entry" : : "r"(sp), "c"(idx) : "memory");
	__builtin_unreachable();
}

/* 枠にトラップを書き、CONTEXT を写して、ゲストのスレッドを host_wait へ向ける (VEH の中で呼ぶ) */
static void trap_to_kernel(int idx, CONTEXT *c, uint32_t kind, uint32_t code, uint64_t addr, uint64_t err)
{
	struct ydk_uslot *s = &sh->slot[idx];
	ctx_to_regs(c, &s->regs);
	if (kind == YDK_UEV_SYSCALL) {
		/* syscall 命令がすること: rcx に次の命令の番地、r11 に rflags */
		s->regs.rip = c->Rip + 2;
		s->regs.gpr[1] = s->regs.rip;
		s->regs.gpr[11] = c->EFlags;
	}
	if (sh->a64 && ha64[idx])
		ydk_a64_fill(idx, &s->regs, c); /* XNU には、ホストの rip でなく arm64 の pc と sp を見せる */
	s->kind = kind;
	s->code = code;
	s->addr = addr;
	s->err = err;
	/* XSTATE (YMM0..YMM15 の上半分) を含めて丸ごと退避・復元し、AVX2 ループ中のページフォルトでも壊さない */
	hctx_has_ex[idx] = 0;
	if (hctx_ex[idx] &&
	    CopyContext(hctx_ex[idx], CONTEXT_CONTROL | CONTEXT_INTEGER | CONTEXT_FLOATING_POINT | CONTEXT_XSTATE, c)) {
		hctx_has_ex[idx] = 1;
	} else if (hctx[idx]) {
		*hctx[idx] = *c;
		hctx[idx]->ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER | CONTEXT_FLOATING_POINT;
	}
	htrap[idx] = 1;
	/* 関数の入口と同じ形: rsp + 8 が 16 の倍数で、その上に 32 バイトの home の領域 */
	c->Rsp = (hstack[idx] & ~(uint64_t)15) - 40;
	c->Rip = (DWORD64)(uintptr_t)host_wait;
	c->Rcx = (DWORD64)idx;
}

/*
 * YDK_RZ_COUNT=1 (rzcount.h): Windows がこの例外のために積んだ記録の一番上の端が、ゲストの [Rsp-128, Rsp) に何バイト
 * 入ったか。書いたものは CONTEXT、EXCEPTION_RECORD、XSAVE の見出し、マスクの立った拡張の成分 (E13 の xframe.c と同じ)
 */
static struct rzc_hdr *rzc;
static uint64_t rzc_enabled;

static void rz_count(EXCEPTION_POINTERS *ep)
{
	CONTEXT *c = ep->ContextRecord;
	EXCEPTION_RECORD *er = ep->ExceptionRecord;
	uint64_t rsp = c->Rsp, top = (uint64_t)(uintptr_t)(c + 1), mask = 0;
	if ((uint64_t)(uintptr_t)(er + 1) > top)
		top = (uint64_t)(uintptr_t)(er + 1);
	int top_kind = 0; /* 0: CONTEXT か EXCEPTION_RECORD、1: 見出し、2: YMM、3: ほかの成分 */
	DWORD64 m = 0;
	if ((c->ContextFlags & CONTEXT_XSTATE) == CONTEXT_XSTATE && GetXStateFeaturesMask(c, &m)) {
		mask = m;
		uint64_t hdr = UINT64_MAX;
		for (DWORD i = 2; i < 64; i++) {
			if (!(rzc_enabled >> i & 1))
				continue;
			DWORD len = 0;
			uint8_t *p = LocateXStateFeature(c, i, &len);
			if (!p)
				continue;
			if ((uint64_t)(uintptr_t)p < hdr)
				hdr = (uint64_t)(uintptr_t)p;
			if ((mask >> i & 1) && (uint64_t)(uintptr_t)(p + len) > top) {
				top = (uint64_t)(uintptr_t)(p + len);
				top_kind = i == 2 ? 2 : 3;
			}
		}
		if (hdr != UINT64_MAX && hdr > top) {
			top = hdr;
			top_kind = 1;
		}
	} else {
		InterlockedIncrement64(&rzc->n_noxs);
	}
	if (top_kind == 3)
		InterlockedIncrement64(&rzc->n_top_other);
	uint32_t ovl = top > rsp - 128 ? (uint32_t)(top - (rsp - 128)) : 0;
	int kind = RZK_OTHER;
	switch (er->ExceptionCode) {
	case EXCEPTION_BREAKPOINT: {
		const uint8_t *p = (const uint8_t *)(uintptr_t)c->Rip;
		kind = p[0] == 0xcc && p[1] == 0x90 ? RZK_SYS_INT3 : RZK_INT3;
		break;
	}
	case EXCEPTION_ACCESS_VIOLATION:
		if (er->ExceptionInformation[1] != UINT64_MAX)
			kind = er->ExceptionInformation[0] == 1 ? RZK_PF_W : er->ExceptionInformation[0] == 8 ? RZK_PF_X : RZK_PF_R;
		break;
	case EXCEPTION_ILLEGAL_INSTRUCTION:
		kind = RZK_UD;
		break;
	}
	rzc_note(rzc, c->Rip, kind, ovl, mask);
}

/*
 * %gs の命令の int3 を、ここで真似る (カーネルへ渡さない)。hostfs はトランポリンの置き場所 (ファイルの中の 0 の塊) が
 * 足りないとき、先頭の 0x65 を int3 にする。共有キャッシュの無いイメージ (macOS の更新の SU RAM ディスク) の単体の
 * dylib は詰め物が小さく、libdispatch の movaps %gs:0xa0,%xmm0 (キューとフレームの組) や xorl %gs:0x18 などが
 * そうなる。カーネルの真似 (src/xnu-arch/user_ydk.c の ydk_gs_int3_emulate) は mov と cmp だけで、xmm も持たない。
 * そこで、hostfs と同じトランポリンの本体 (gstramp.c の gs_plan) をこのプロセスのメモリに作り、その後ろに元の命令の
 * 次へ戻る jmp を付けて、そこへ向ける。トランポリンは TEB の TlsSlots[63] から TSD の基点を読む (host_wait と
 * 速い経路が書く)。作ったものはサイトの番地と元のバイトで覚えて使い回す。環境変数 YDK_GS_VEH=0 で使わない
 */
#define GSV_N 16384      /* 覚える数 (2 の冪) */
#define GSV_STUB 80      /* 1 つの大きさ (本体 59 + jmp *0(%rip) 6 + 番地 8 + 余り) */
#define GSV_ARENA (GSV_N * GSV_STUB)
struct gsv_ent {
	uint64_t site;
	uint8_t insn[16];
	uint8_t len;
	uint8_t *stub;
};
static struct gsv_ent *gsv_tab;
static uint8_t *gsv_arena;
static LONG gsv_used, gsv_commit; /* gsv_commit: 前半のうちコミットした長さ */
static volatile LONG gsv_on;       /* 1: 表をコミットした */
static SRWLOCK gsv_lock = SRWLOCK_INIT;

/*
 * 番地だけを取り、コミットは使う時に (2026-12-22)。前は 2.5 MB + 0.6 MB を全部のプロセスで初めから確保していたが、arm64 のプロセスは使わない。
 * 前半は gs_veh が 64 KB ずつ、後ろ半分は ydkd-xnu が書く時に (uproc.c の gsd_stub)
 */
/* 置き場は 2 倍取り、後ろ半分をデバッガーの口の ydkd-xnu に渡す (sh->gs_arena。ready の前に取る) */
static void gsv_init(void)
{
	gsv_arena = VirtualAlloc(NULL, 2 * GSV_ARENA, MEM_RESERVE, PAGE_EXECUTE_READWRITE);
	if (!gsv_arena)
		return;
	sh->gs_arena = (uint64_t)(uintptr_t)(gsv_arena + GSV_ARENA);
	sh->gs_arena_size = GSV_ARENA;
	const char *e = getenv("YDK_GS_VEH");
	if (e && *e == '0')
		return;
	gsv_tab = VirtualAlloc(NULL, sizeof(struct gsv_ent) * GSV_N, MEM_RESERVE, PAGE_READWRITE);
}

/* rip の int3 が %gs の命令の書き換えなら、トランポリンへ向けて 1。違えば 0 (カーネルに渡す) */
static int gs_veh(CONTEXT *c)
{
	if (!gsv_tab)
		return 0;
	uint64_t site = c->Rip;
	uint8_t p[16];
	/* 同じページの中は読める (いま実行した)。次のページに掛かる分は ReadProcessMemory (置かれていなくても落ちない) */
	size_t in = 4096 - (site & 4095);
	if (in >= 15) {
		memcpy(p, (const void *)(uintptr_t)site, 15);
	} else {
		memcpy(p, (const void *)(uintptr_t)site, in);
		SIZE_T got = 0;
		memset(p + in, 0, 15 - in);
		ReadProcessMemory(GetCurrentProcess(), (const void *)(uintptr_t)(site + in), p + in, 15 - in, &got);
	}
	p[15] = 0;
	if (p[0] != 0xcc)
		return 0;
	if (!gsv_on) {
		AcquireSRWLockExclusive(&gsv_lock);
		if (!gsv_on && VirtualAlloc(gsv_tab, sizeof(struct gsv_ent) * GSV_N, MEM_COMMIT, PAGE_READWRITE))
			InterlockedExchange(&gsv_on, 1);
		ReleaseSRWLockExclusive(&gsv_lock);
		if (!gsv_on)
			return 0;
	}
	p[0] = 0x65;
	/* sidt (0F 01 /1) の 0F を int3 にしたもの: カーネルが真似る (65 01 /1 の add と見分けられないので先に除く) */
	if (p[1] == 0x01 && (p[2] >> 6) != 3 && ((p[2] >> 3) & 7) == 1)
		return 0;
	uint32_t h = (uint32_t)((site * 0x9e3779b97f4a7c15ull) >> 50) & (GSV_N - 1);
	AcquireSRWLockShared(&gsv_lock);
	for (uint32_t k = 0; k < GSV_N; k++) {
		struct gsv_ent *en = &gsv_tab[(h + k) & (GSV_N - 1)];
		if (en->site == 0)
			break;
		if (en->site == site && !memcmp(en->insn, p, en->len)) {
			c->Rip = (uint64_t)(uintptr_t)en->stub;
			ReleaseSRWLockShared(&gsv_lock);
			return 1;
		}
	}
	ReleaseSRWLockShared(&gsv_lock);
	int fl = 0;
	int len = x86_insn_decode(p, 15, &fl);
	if (len < 3 || !gs_tsd_shaped(p, len))
		return 0;
	uint8_t t[GS_TRAMP_MAX + 16];
	int n = 0;
	int kind = gs_plan(p, len, t, &n);
	if ((kind != GS_COMPACT && kind != GS_GENERIC) || n <= 0 || n > GS_TRAMP_MAX)
		return 0;
	/* jmp *0(%rip); 戻る番地 */
	static const uint8_t jmp_abs[] = {0xff, 0x25, 0x00, 0x00, 0x00, 0x00};
	memcpy(t + n, jmp_abs, sizeof jmp_abs);
	uint64_t ret = site + (uint64_t)len;
	memcpy(t + n + sizeof jmp_abs, &ret, 8);
	int sz = n + (int)sizeof jmp_abs + 8;
	AcquireSRWLockExclusive(&gsv_lock);
	uint8_t *stub = NULL;
	struct gsv_ent *slot = NULL;
	for (uint32_t k = 0; k < GSV_N; k++) {
		struct gsv_ent *en = &gsv_tab[(h + k) & (GSV_N - 1)];
		if (en->site == site && en->len == (uint8_t)len && !memcmp(en->insn, p, (size_t)len)) {
			stub = en->stub; /* ほかのスレッドが先に作った */
			break;
		}
		if (en->site == 0 || en->site == site) {
			slot = en;
			break;
		}
	}
	if (!stub && slot && gsv_used + GSV_STUB <= GSV_ARENA && gsv_used + GSV_STUB > gsv_commit) {
		const LONG k = GSV_ARENA - gsv_commit < 0x10000 ? GSV_ARENA - gsv_commit : 0x10000;
		if (VirtualAlloc(gsv_arena + gsv_commit, (SIZE_T)k, MEM_COMMIT, PAGE_EXECUTE_READWRITE))
			gsv_commit += k;
	}
	if (!stub && slot && gsv_used + GSV_STUB <= gsv_commit) {
		stub = gsv_arena + gsv_used;
		gsv_used += GSV_STUB;
		memcpy(stub, t, (size_t)sz);
		FlushInstructionCache(GetCurrentProcess(), stub, (SIZE_T)sz);
		memcpy(slot->insn, p, 16);
		slot->len = (uint8_t)len;
		slot->stub = stub;
		slot->site = site;
	}
	ReleaseSRWLockExclusive(&gsv_lock);
	if (!stub)
		return 0;
	c->Rip = (uint64_t)(uintptr_t)stub;
	return 1;
}

static LONG CALLBACK veh(EXCEPTION_POINTERS *ep)
{
	/* 共有の変換のファイルの、まだ写していない区画 (ゲストのフォルトではない。どのスレッドでも、この handler の中で触れた時も) */
	if (ep->ExceptionRecord->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && ep->ExceptionRecord->ExceptionInformation[0] != 1 &&
	    a64_view_fault(ep->ExceptionRecord->ExceptionInformation[1]))
		return EXCEPTION_CONTINUE_EXECUTION;
	int idx = (int)(intptr_t)TlsGetValue(tls_slot);
	if (idx <= 0 || idx >= YDK_USLOTS)
		return EXCEPTION_CONTINUE_SEARCH; /* ゲストのスレッドではない */
	CONTEXT *c = ep->ContextRecord;
	EXCEPTION_RECORD *er = ep->ExceptionRecord;
	if (rzc)
		rz_count(ep);
	/* YDK_ULOCK_LOCAL: ulock アドレスの安全な読み取りで AV したら失敗ラベルへ戻す */
	if (er->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && sh->ulock_probe_lo &&
	    c->Rip >= sh->ulock_probe_lo && c->Rip < sh->ulock_probe_hi) {
		c->Rip = sh->ulock_probe_fail;
		return EXCEPTION_CONTINUE_EXECUTION;
	}
	{
		struct ydk_uslot *s = &sh->slot[idx];
		s->nexc++;
		s->last_code = (uint32_t)er->ExceptionCode;
		s->last_rip = c->Rip;
		s->last_rsp = c->Rsp;
		s->last_addr = er->NumberParameters >= 2 ? er->ExceptionInformation[1] : 0;
	}
	switch (er->ExceptionCode) {
	case EXCEPTION_BREAKPOINT: {
		/* Windows は int3 の番地を Rip にして渡す。次が nop なら書き換えた syscall */
		const uint8_t *p = (const uint8_t *)(uintptr_t)c->Rip;
		if (p[0] == 0xcc && p[1] == 0x90)
			trap_to_kernel(idx, c, YDK_UEV_SYSCALL, 0, 0, 0);
		else if (gs_veh(c))
			; /* %gs の命令: トランポリンへ */
		else {
			c->Rip += 1; /* 本物の int3: x86 では次の命令の番地で例外になる */
			trap_to_kernel(idx, c, YDK_UEV_EXCEPTION, T_INT3, 0, 0);
		}
		return EXCEPTION_CONTINUE_EXECUTION;
	}
	case EXCEPTION_ACCESS_VIOLATION: {
		uint64_t kind = er->ExceptionInformation[0], addr = er->ExceptionInformation[1];
		uint64_t err = T_PF_USER | (kind == 1 ? T_PF_WRITE : 0) | (kind == 8 ? T_PF_EXECUTE : 0);
		if (addr == UINT64_MAX && sh->a64 && ha64[idx] && (ydk_a64_priv(idx, c) || ydk_a64_tbi(idx, c)))
			; /* arm64 の変換したコードの中の印 (下の特権命令と同じ。Windows がどちらの例外で渡しても受ける) か、印の付いた番地 */
		else if (addr == UINT64_MAX) {
			if (sh->a64 && ha64[idx])
				ydk_a64_gp_report(idx, c);
			trap_to_kernel(idx, c, YDK_UEV_EXCEPTION, T_GENERAL_PROTECTION, 0, 0);
		}
		else
			trap_to_kernel(idx, c, YDK_UEV_FAULT, 0, addr, err);
		return EXCEPTION_CONTINUE_EXECUTION;
	}
	case EXCEPTION_ILLEGAL_INSTRUCTION:
		trap_to_kernel(idx, c, YDK_UEV_EXCEPTION, T_INVALID_OPCODE, 0, 0);
		return EXCEPTION_CONTINUE_EXECUTION;
	case EXCEPTION_SINGLE_STEP:
		/*
		 * ゲストのデバッガー (debugserver) が立てた trap flag での 1 命令ずつの #DB。Rip は次の命令。XNU の user_trap が
		 * T_DEBUG を EXC_BREAKPOINT / EXC_I386_SGL にする (ydkd-xnu の uproc.c の dbg_exception と同じ)。%gs の命令の
		 * トランポリン (gsv_arena) の中ならゲストに見せず、TF を立て直して元の命令の次へ戻るまで進める
		 */
		if ((gsv_arena && c->Rip - (uint64_t)(uintptr_t)gsv_arena < 2 * (uint64_t)GSV_ARENA) ||
		    c->Rip - GSABS_TRAMP < (uint64_t)GSABS_SLOT * GSABS_MAX) { /* 低い番地の置き場のトランポリンも (gsabs.h) */
			c->EFlags |= 0x100; /* TF */
			return EXCEPTION_CONTINUE_EXECUTION;
		}
		trap_to_kernel(idx, c, YDK_UEV_EXCEPTION, T_DEBUG, 0, 0);
		return EXCEPTION_CONTINUE_EXECUTION;
	case EXCEPTION_INT_DIVIDE_BY_ZERO:
	case EXCEPTION_INT_OVERFLOW: /* 割り算の溢れも x86 では同じ #DE (Windows は命令の形でどちらかを返す) */
		trap_to_kernel(idx, c, YDK_UEV_EXCEPTION, T_DIVIDE_ERROR, 0, 0);
		return EXCEPTION_CONTINUE_EXECUTION;
	case EXCEPTION_PRIV_INSTRUCTION:
		if (sh->a64 && ha64[idx] && ydk_a64_priv(idx, c))
			return EXCEPTION_CONTINUE_EXECUTION; /* arm64 の変換したコードの中の印 (ゲストの例外ではない) */
		if (sh->a64 && ha64[idx])
			ydk_a64_gp_report(idx, c);
		trap_to_kernel(idx, c, YDK_UEV_EXCEPTION, T_GENERAL_PROTECTION, 0, 0);
		return EXCEPTION_CONTINUE_EXECUTION;
	default: {
		/* 扱えない例外 (調べるために出す)。NtContinue が CONTEXT を断ると STATUS_INVALID_PARAMETER になる */
		struct ydk_uslot *s = &sh->slot[idx];
		fprintf(stderr, "ydkproc: 扱えない例外 %#lx rip %#llx rsp %#llx eflags %#lx (最後に戻した rip %#llx rsp %#llx "
				"rflags %#llx)\n", (unsigned long)er->ExceptionCode, (unsigned long long)c->Rip,
			(unsigned long long)c->Rsp, (unsigned long)c->EFlags, (unsigned long long)s->regs.rip,
			(unsigned long long)s->regs.gpr[4], (unsigned long long)s->regs.rflags);
		return EXCEPTION_CONTINUE_SEARCH;
	}
	}
}

/*
 * --- syscall の速い経路 (internal/design/x1-plan.md の「syscall の速い経路」、ushared.h の YDK_SYS_TEB_*) ---
 *
 * トランポリンは「元の命令 (mov %rcx,%r10 か mov $N,%eax); lea syscall の次(%rip),%rcx; jmp *%gs:TlsSlots[60]」。
 * ここ (ydk_sys_entry) に来た時、rcx と r11 のほかはゲストのレジスタのまま (rcx と r11 は syscall が壊すもの)。
 * 1. r11 だけを使ってレジスタ 16 本と rflags を枠 (sh->slot[idx].regs) に書く。rflags は枠の中を小さなスタックにして
 *    pushfq で取る (ゲストのスタックには何も書かない。red zone を守る)。syscall と同じく rcx = rip、r11 = rflags
 * 2. ホストのスタック (guest_entry のスタック。TEB の StackBase / StackLimit の中) に替え、汎用のレジスタだけの C
 *    (sys_post、sys_spin、sys_done) で渡して空回りで待つ。XMM / YMM は触らない (本物の syscall は保つ)
 * 3. カーネルが空回りしていない時のイベント (NtSetEvent) と、空回りで答えが来ない時の待ち (NtWaitForSingleObject) だけ、
 *    xsave で浮動小数点の状態を全部取っておいてから普通の C (sys_slow) を呼び、xrstor で戻す。ntdll の Nt* だけを呼び、
 *    TEB の最初の 4 KB を使わない (YDK_TSD_POISON で毒を置いても動く)
 * 4. カーネルが書き戻したレジスタ (rip、rflags、gsbase も) で戻る: gsbase を TlsSlots[63] に、rip を TlsSlots[62] に
 *    書き、枠の rflags を popfq、レジスタを mov で読み、jmp *%gs:TlsSlots[62]
 * カーネルの側からは、VEH の口で渡したトラップと同じに見える (kind は YDK_UEV_SYSCALL、rip は syscall の次)。
 * TF (単一ステップ) はここでは立てない (ホストのコードの中で例外になるので落とす)。
 */
struct ydk_sysblk {
	struct ydk_uslot *slot; /* 0 */
	uint64_t hstack;        /* 8: ホストのスタックの上端 (16 の倍数) */
	uint64_t spin_ticks;    /* 16: 空回りの長さ (rdtsc の数) */
	uint8_t *xsave;         /* 24: xsave の置き場 (64 の倍数) */
	int idx;                /* 32 */
	int local_ok;           /* 36: sys_slow(3) がローカルで完結したら 1 */
	uint32_t ul_wake_all;   /* 40: sys_slow(3) の ulock_wake で、同じアドレスのローカルの待ちを全部起こしてから XNU へも渡す */
};
_Static_assert(offsetof(struct ydk_uslot, regs) == 40, "ydk_uslot.regs");
_Static_assert(offsetof(struct ydk_uslot, kernel_watching) == 20 && offsetof(struct ydk_uslot, addr) == 24, "ydk_uslot.kernel_watching");
_Static_assert(offsetof(struct ydk_uregs, rip) == 128 && offsetof(struct ydk_uregs, rflags) == 136, "ydk_uregs");
_Static_assert(offsetof(struct ydk_sysblk, hstack) == 8 && offsetof(struct ydk_sysblk, xsave) == 24 &&
	       offsetof(struct ydk_sysblk, local_ok) == 36, "ydk_sysblk");
_Static_assert(YDK_SYS_TEB_BLK == 0x1668 && YDK_SYS_TEB_RIP == 0x1670 && YDK_TSD_TEB_OFFSET == 0x1678, "TEB");

static struct ydk_sysblk sysblk[YDK_USLOTS];
static uint32_t xsave_size;
/* 浮動小数点の初めの形 (xsave の形。XSTATE_BV が 0 で、MXCSR だけ 0x1F80)。使い回したスレッドの最初の戻りで xrstor する */
static uint8_t *fresh_xsave;
typedef BOOL(WINAPI *wait_on_addr_fn)(volatile VOID *, PVOID, SIZE_T, DWORD);
typedef VOID(WINAPI *wake_by_addr_fn)(PVOID);
static wait_on_addr_fn fn_wait_on_addr;
static wake_by_addr_fn fn_wake_single;
static wake_by_addr_fn fn_wake_all;

/* プロセス内 ulock 待機ハッシュバケット (YDK_ULOCK_LOCAL=1/2) */
#define ULOCK_BUCKETS 4096
static volatile int32_t ulock_waiters[ULOCK_BUCKETS];
static volatile uint8_t ulock_xnu_ever[ULOCK_BUCKETS];

/* 安全な 32/64-bit メモリ読み取り (AV 時は debugger/VEH が ydk_ulock_probe_fail へ飛ばす) */
__asm__(".text\n"
	".globl ydk_ulock_probe_lo\n"
	".globl ydk_ulock_probe_hi\n"
	".globl ydk_ulock_probe_fail\n"
	".globl ydk_probe_u32\n"
	".globl ydk_probe_u64\n"
	"ydk_ulock_probe_lo:\n"
	"ydk_probe_u32:\n"
	"\tmovl (%rcx), %eax\n"
	"\tmovl %eax, (%rdx)\n"
	"\tmovl $1, %eax\n"
	"\tret\n"
	"ydk_probe_u64:\n"
	"\tmovq (%rcx), %rax\n"
	"\tmovq %rax, (%rdx)\n"
	"\tmovl $1, %eax\n"
	"\tret\n"
	"ydk_ulock_probe_hi:\n"
	"ydk_ulock_probe_fail:\n"
	"\txorl %eax, %eax\n"
	"\tret\n");
extern int ydk_probe_u32(uint64_t addr, uint32_t *out);
extern int ydk_probe_u64(uint64_t addr, uint64_t *out);
extern char ydk_ulock_probe_lo[], ydk_ulock_probe_hi[], ydk_ulock_probe_fail[];

#define GRO __attribute__((target("general-regs-only"), used))

/* 汎用のレジスタだけの関数では、mingw の Interlocked* などの intrinsic を inline にできないので、__atomic で書く */
static inline __attribute__((target("general-regs-only"), always_inline)) void xchg32(volatile int32_t *p, int32_t v)
{
	__atomic_exchange_n(p, v, __ATOMIC_SEQ_CST);
}

/* 渡す。カーネルが空回りしていなければ 1 (イベントを鳴らす) */
GRO int sys_post(struct ydk_sysblk *b)
{
	struct ydk_uslot *s = b->slot;
	s->kind = YDK_UEV_SYSCALL;
	s->code = 0;
	s->addr = 0;
	s->err = 0;
	s->t_post = __builtin_ia32_rdtsc();
	xchg32(&s->state, US_PENDING);
	/*
	 * カーネルの CPU がこの枠を見張っていれば (ydk_kslot=1)、共通の mailbox に触らない: 書く数とビットは全部の CPU と
	 * ydkproc が取り合う 1 本のキャッシュラインで、プロセスを並べると 1 回の往復が数 µs に膨らんでいた (todo の simcpu)。
	 * state の xchg の後に読むので、見張りを下ろした CPU は必ずこの PENDING を読み直す
	 */
	if (__atomic_load_n(&s->kernel_watching, __ATOMIC_SEQ_CST))
		return 0;
	YDK_PEND_SET(mb, sh->upid);
	__atomic_add_fetch(&mb->count, 1, __ATOMIC_SEQ_CST);
	return !mb->kernel_spinning;
}

/* 答え (US_USER) を空回りで待つ。来なければ 1 (イベントで眠る) */
GRO int sys_spin(struct ydk_sysblk *b)
{
	struct ydk_uslot *s = b->slot;
	if (s->state == US_USER)
		return 0;
	xchg32(&s->child_spinning, 1);
	uint64_t t0 = __builtin_ia32_rdtsc();
	while (s->state != US_USER && __builtin_ia32_rdtsc() - t0 < b->spin_ticks)
		__asm__ volatile("pause");
	xchg32(&s->child_spinning, 0);
	return s->state != US_USER;
}

/* ulock 戻り値を s->regs に設定する (ULF_NO_ERRNO 対応) */
static inline __attribute__((target("general-regs-only"), always_inline)) void
ulock_set_ret(struct ydk_uslot *s, uint32_t op, int64_t val, int err)
{
	uint64_t rf = (s->regs.rflags & 0x240cd4u) | 0x202u; /* CF = 0 */
	if (err) {
		if (op & 0x01000000u) { /* ULF_NO_ERRNO */
			s->regs.gpr[0] = (uint64_t)(-(int64_t)err);
		} else {
			s->regs.gpr[0] = (uint64_t)(uint32_t)err;
			rf |= 1u; /* CF = 1 */
		}
	} else {
		s->regs.gpr[0] = (uint64_t)val;
	}
	s->regs.rflags = rf;
}

/*
 * XNU に送る前にプロセス内で完結できる syscall を試す (YDK_ULOCK_LOCAL)。
 * 戻り値: 0 = 通常通り XNU へ、1 = プロセス内で即完結、2 = xsave 内で sys_slow(b, 3) を呼ぶ
 */
GRO int sys_try_local(struct ydk_sysblk *b)
{
	struct ydk_uslot *s = b->slot;
	b->local_ok = 0;
	b->ul_wake_all = 0;
	uint64_t num = s->regs.gpr[0];
	if ((num >> 24) != 2u) /* BSD syscall (0x2000000) のみ対象 */
		return 0;
	uint32_t no = (uint32_t)(num & 0xffffffu);

	/* プロセス内 ulock (YDK_ULOCK_LOCAL=1、3) */
	uint32_t ul = sh->ulock_local;
	if (!ul || !fn_wait_on_addr || !fn_wake_single || !fn_wake_all)
		return 0;
	if (no != 515 && no != 516 && no != 544)
		return 0;
	uint32_t op = (uint32_t)s->regs.gpr[7]; /* rdi */
	uint64_t addr = s->regs.gpr[6];         /* rsi */
	uint64_t val = s->regs.gpr[2];          /* rdx */
	uint32_t base = op & 0xffu;
	uint32_t fl = op & ~0xffu;
	/*
	 * 対象は UL_COMPARE_AND_WAIT (1) と UL_COMPARE_AND_WAIT64 (5)。YDK_ULOCK_LOCAL=3 では UL_UNFAIR_LOCK (2。os_unfair_lock、
	 * pthread の mutex、dispatch の unfair lock) も (12-14、todo の simcpu。iOS シミュレーターの起動で ulock_wait2 が 300 万回、
	 * ほぼ全部 20 µs 未満で返る短い取り合い。XNU へ渡すと 1 回ごとに vCPU への往復と別の vCPU の起こしになる)。
	 * UNFAIR_LOCK を XNU が特に扱うのは、持ち主のスレッドへの turnstile の押し上げ (ここではユーザーのコードは Windows の
	 * スレッドで走るので効かない)、持ち主の番号が死んだ時の EOWNERDEAD (ここでは見ない。壊れたロックは落ちずに待ち続ける)、
	 * 起こす側が持ち主でない時に起こさないこと (起こし過ぎは使う側が数え直すので害が無い) だけで、待ちの値の比べと「まだ
	 * 待っている者が居るか」の返り値 (1 以上なら取った側が待ち印を残す) は COMPARE_AND_WAIT と同じに扱える。
	 * 受けない印 (ULF_DEADLINE、ULF_WAKE_THREAD、SHARED の opcode など) の待ちは、そのアドレスのバケットを
	 * ulock_xnu_ever[bkt]=1 にして以後は XNU へ通す (起こしの取りこぼしを防ぐ)
	 */
	size_t sz = (base == 5u) ? 8 : 4;
	if (addr < 0x10000ull || addr >= 0x7ff800000000ull || (addr & (sz - 1)))
		return 0;
	uint32_t bkt = (uint32_t)((addr >> 2) & (ULOCK_BUCKETS - 1));
	int unfair = ul >= 3;
	/*
	 * ULF_WAIT_WORKQ_DATA_CONTENTION (dispatch のロックの待ち) は YDK_ULOCK_LOCAL=4 の時だけ受ける。XNU はこの待ちを workqueue に
	 * 「止まった」と知らせない (THREAD_WAIT_NOREPORT) が、arch 層はユーザーのコードを走らせている間のスレッドを知らせる待ちで
	 * 眠らせるので、ここで待たせると workqueue には止まったスレッドに見え、代わりのスレッドを足しうる (12-14 の 121854 は =4 の形で
	 * iPad の起動が 34〜38 → 47.9 秒)
	 */
	uint32_t allowed_fl = (no == 516) ? (0x01000000u | 0x00000100u | (unfair && base == 2u ? 0x00000400u : 0u)) /* NO_ERRNO、WAKE_ALL、ALLOW_NON_OWNER */
					  : (0x01000000u | 0x00020000u | 0x00040000u | (ul >= 4 ? 0x00010000u : 0u)); /* NO_ERRNO、CANCEL_POINT、ADAPTIVE_SPIN、WORKQ_DATA_CONTENTION */
	if (no == 516) {
		/*
		 * 起こす側: ゲストが値を変えた書き込み (release の store は x86 では普通の mov) を、待ちの数を読む前に見えるようにする。
		 * 待つ側は数を lock 付きで増やしてから WaitOnAddress で値を比べるので、両側に全部の順序の壁があれば取りこぼさない
		 * (XNU は ull の lock がこの役をする)
		 */
		__asm__ volatile("lock orq $0, (%%rsp)" : : : "memory", "cc"); /* mfence は general-regs-only で使えないので */
	}
	if ((base != 1u && base != 5u && !(unfair && base == 2u)) || (fl & ~allowed_fl)) {
		if (no != 516) {
			__atomic_store_n(&ulock_xnu_ever[bkt], 1, __ATOMIC_RELEASE);
			return 0;
		}
		/*
		 * 受けない形の起こし (ULF_WAKE_THREAD など): XNU へ渡すが、このバケットにローカルの待ちが居れば、同じアドレスの
		 * ローカルの待ちを全部起こしてから渡す (起こし過ぎは使う側が値を見直すので害が無い。前は 5 ms の見回りまで眠っていた)
		 */
		if (unfair && __atomic_load_n(&ulock_waiters[bkt], __ATOMIC_SEQ_CST) > 0) {
			b->ul_wake_all = 1;
			return 2;
		}
		return 0;
	}
	if (__atomic_load_n(&ulock_xnu_ever[bkt], __ATOMIC_ACQUIRE)) {
		/* このバケットは XNU 待機者が居た履歴がある。ローカル待機者が残っていれば両方起こすため sys_slow 経由 */
		if (no == 516 && __atomic_load_n(&ulock_waiters[bkt], __ATOMIC_SEQ_CST) > 0)
			return 2;
		return 0;
	}

	if (no == 516) { /* ulock_wake */
		if (__atomic_load_n(&ulock_waiters[bkt], __ATOMIC_SEQ_CST) <= 0) {
			if (__atomic_load_n(&ulock_xnu_ever[bkt], __ATOMIC_ACQUIRE))
				return 0;
			ulock_set_ret(s, op, 0, 2); /* ENOENT */
			s->n_local_ulock++;
			return 1;
		}
		return 2; /* WakeByAddress* は xsave 保護下の sys_slow(b, 3) で呼ぶ */
	}

	/* ulock_wait (515) / ulock_wait2 (544): まず非ブロッキングで値を確認し、短い待ちはプロセス内で軽く空回りしてから WaitOnAddress へ */
	uint64_t raw_to = s->regs.gpr[10];
	/* タイムアウトが極端に短い (15 µs 未満) 場合は空回りせず WaitOnAddress へ渡す */
	int allow_spin = unfair && b->spin_ticks > 0 &&
			 (raw_to == 0 || (no == 544 ? raw_to >= 15000ull : raw_to >= 15ull));
	uint64_t spin_lim = allow_spin ? (b->spin_ticks * 2 / 5) : 0; /* 既定 50 µs の 40% = 約 20 µs */
	if (sz == 4) {
		uint32_t cur = 0;
		if (!ydk_probe_u32(addr, &cur)) {
			__atomic_store_n(&ulock_xnu_ever[bkt], 1, __ATOMIC_RELEASE);
			return 0; /* 未マップ/不正アドレス: XNU に任せる */
		}
		if (cur != (uint32_t)val) {
			int32_t w = __atomic_load_n(&ulock_waiters[bkt], __ATOMIC_ACQUIRE);
			ulock_set_ret(s, op, w > 0 ? 1 : 0, 0);
			s->n_local_ulock++;
			return 1;
		}
		if (spin_lim) {
			__atomic_store_n(&s->ulock_abort, 0, __ATOMIC_RELEASE);
			__atomic_store_n(&s->ulock_wait, 1, __ATOMIC_SEQ_CST);
			uint64_t t0 = __builtin_ia32_rdtsc();
			do {
				if (__atomic_load_n(&s->ulock_abort, __ATOMIC_ACQUIRE)) {
					__atomic_store_n(&s->ulock_wait, 0, __ATOMIC_SEQ_CST);
					__atomic_store_n(&ulock_xnu_ever[bkt], 1, __ATOMIC_RELEASE);
					return 0;
				}
				if (!ydk_probe_u32(addr, &cur)) {
					__atomic_store_n(&s->ulock_wait, 0, __ATOMIC_SEQ_CST);
					__atomic_store_n(&ulock_xnu_ever[bkt], 1, __ATOMIC_RELEASE);
					return 0;
				}
				if (cur != (uint32_t)val) {
					__atomic_store_n(&s->ulock_wait, 0, __ATOMIC_SEQ_CST);
					int32_t w = __atomic_load_n(&ulock_waiters[bkt], __ATOMIC_ACQUIRE);
					ulock_set_ret(s, op, w > 0 ? 1 : 0, 0);
					s->n_local_ulock++;
					return 1;
				}
				__asm__ volatile("pause");
			} while (__builtin_ia32_rdtsc() - t0 < spin_lim);
			__atomic_store_n(&s->ulock_wait, 0, __ATOMIC_SEQ_CST);
		}
	} else {
		uint64_t cur = 0;
		if (!ydk_probe_u64(addr, &cur)) {
			__atomic_store_n(&ulock_xnu_ever[bkt], 1, __ATOMIC_RELEASE);
			return 0;
		}
		if (cur != val) {
			int32_t w = __atomic_load_n(&ulock_waiters[bkt], __ATOMIC_ACQUIRE);
			ulock_set_ret(s, op, w > 0 ? 1 : 0, 0);
			s->n_local_ulock++;
			return 1;
		}
		if (spin_lim) {
			__atomic_store_n(&s->ulock_abort, 0, __ATOMIC_RELEASE);
			__atomic_store_n(&s->ulock_wait, 1, __ATOMIC_SEQ_CST);
			uint64_t t0 = __builtin_ia32_rdtsc();
			do {
				if (__atomic_load_n(&s->ulock_abort, __ATOMIC_ACQUIRE)) {
					__atomic_store_n(&s->ulock_wait, 0, __ATOMIC_SEQ_CST);
					__atomic_store_n(&ulock_xnu_ever[bkt], 1, __ATOMIC_RELEASE);
					return 0;
				}
				if (!ydk_probe_u64(addr, &cur)) {
					__atomic_store_n(&s->ulock_wait, 0, __ATOMIC_SEQ_CST);
					__atomic_store_n(&ulock_xnu_ever[bkt], 1, __ATOMIC_RELEASE);
					return 0;
				}
				if (cur != val) {
					__atomic_store_n(&s->ulock_wait, 0, __ATOMIC_SEQ_CST);
					int32_t w = __atomic_load_n(&ulock_waiters[bkt], __ATOMIC_ACQUIRE);
					ulock_set_ret(s, op, w > 0 ? 1 : 0, 0);
					s->n_local_ulock++;
					return 1;
				}
				__asm__ volatile("pause");
			} while (__builtin_ia32_rdtsc() - t0 < spin_lim);
			__atomic_store_n(&s->ulock_wait, 0, __ATOMIC_SEQ_CST);
		}
	}
	return 2;
}

/* 遅い道 (xsave の内側で呼ぶ)。1: イベントを鳴らす、2: 答えを待つ、3: プロセス内 ulock */
__attribute__((used)) void sys_slow(struct ydk_sysblk *b, int op)
{
	struct ydk_uslot *s = b->slot;
	if (op == 1) {
		nt_set_event((HANDLE)(uintptr_t)sh->wake_child, NULL);
		return;
	}
	if (op == 3) {
		uint32_t no = (uint32_t)(s->regs.gpr[0] & 0xffffffu);
		uint32_t uop = (uint32_t)s->regs.gpr[7];
		uint64_t addr = s->regs.gpr[6];
		uint64_t val = s->regs.gpr[2];
		uint32_t base = uop & 0xffu;
		size_t sz = (base == 5u) ? 8 : 4;
		uint32_t bkt = (uint32_t)((addr >> 2) & (ULOCK_BUCKETS - 1));
		if (no == 516) { /* ulock_wake */
			if ((uop & 0x00000100u) || b->ul_wake_all) /* ULF_WAKE_ALL、または受けない形の起こし */
				fn_wake_all((PVOID)(uintptr_t)addr);
			else
				fn_wake_single((PVOID)(uintptr_t)addr);
			if (b->ul_wake_all || __atomic_load_n(&ulock_xnu_ever[bkt], __ATOMIC_ACQUIRE)) {
				/* XNU 待機者が居る可能性があるため XNU 側にも wake を届ける */
				b->local_ok = 0;
				return;
			}
			ulock_set_ret(s, uop, 0, 0);
			s->n_local_ulock++;
			b->local_ok = 1;
			return;
		}
		/* ulock_wait (r10=us) / ulock_wait2 (r10=ns) */
		uint64_t raw_to = s->regs.gpr[10];
		uint64_t to_ms = 0;
		int has_to = 0;
		if (raw_to) {
			has_to = 1;
			to_ms = (no == 544) ? ((raw_to + 999999ull) / 1000000ull) : ((raw_to + 999ull) / 1000ull);
			if (to_ms == 0)
				to_ms = 1;
		}
		ULONGLONG t0 = has_to ? GetTickCount64() : 0;
		uint32_t exp32 = (uint32_t)val;
		uint64_t exp64 = val;
		void *exp_ptr = (sz == 4) ? (void *)&exp32 : (void *)&exp64;
		__atomic_add_fetch(&ulock_waiters[bkt], 1, __ATOMIC_SEQ_CST);
		__atomic_store_n(&s->ulock_abort, 0, __ATOMIC_RELEASE);
		__atomic_store_n(&s->ulock_wait, 1, __ATOMIC_SEQ_CST);
		int aborted = 0, timed_out = 0;
		for (;;) {
			if (__atomic_load_n(&s->ulock_abort, __ATOMIC_ACQUIRE)) {
				aborted = 1;
				break;
			}
			DWORD slice = 5; /* 5 ms 刻みで uproc_stop の中断要求を確認 */
			if (has_to) {
				ULONGLONG elapsed = GetTickCount64() - t0;
				if (elapsed >= to_ms) {
					timed_out = 1;
					break;
				}
				uint64_t rem = to_ms - elapsed;
				if (rem < slice)
					slice = (DWORD)rem;
			}
			BOOL ok = fn_wait_on_addr((volatile VOID *)(uintptr_t)addr, exp_ptr, sz, slice);
			if (ok)
				break; /* 値が変わったか wake された */
			if (GetLastError() != ERROR_TIMEOUT)
				break;
			/* スライス時間切れ: 値が変わっていれば抜ける */
			if (sz == 4) {
				uint32_t cur = 0;
				if (!ydk_probe_u32(addr, &cur) || cur != exp32)
					break;
			} else {
				uint64_t cur = 0;
				if (!ydk_probe_u64(addr, &cur) || cur != exp64)
					break;
			}
		}
		__atomic_store_n(&s->ulock_wait, 0, __ATOMIC_SEQ_CST);
		int32_t rem_w = __atomic_sub_fetch(&ulock_waiters[bkt], 1, __ATOMIC_SEQ_CST);
		if (aborted) {
			/* uproc_stop が来た: このバケットを XNU 経路へ移し、そのまま XNU へフォールバックしてトラップを届ける */
			__atomic_store_n(&ulock_xnu_ever[bkt], 1, __ATOMIC_RELEASE);
			b->local_ok = 0;
			return;
		}
		if (timed_out)
			ulock_set_ret(s, uop, 0, 60); /* ETIMEDOUT */
		else
			ulock_set_ret(s, uop, rem_w > 0 ? 1 : 0, 0);
		s->n_local_ulock++;
		b->local_ok = 1;
		return;
	}
	s->n_fast_slept++;
	while (s->state != US_USER)
		nt_wait((HANDLE)(uintptr_t)s->ev_child, FALSE, NULL);
}

/* YDK_A64_ULOCK=1: arm64 の ulock_wait/ulock_wake/ulock_wait2 を x86_64 と同じプロセス内経路 (YDK_ULOCK_LOCAL) で試す */
int ydk_a64_try_ulock(int idx, const struct ydk_uregs *q, struct ydk_uregs *out)
{
	if (!sh || !sh->ulock_local)
		return 0;
	struct ydk_uslot *s = &sh->slot[idx];
	uint64_t gs = s->regs.gsbase;
	s->regs = *q;
	s->regs.gsbase = gs;
	s->regs.rflags = 0x202;
	struct ydk_sysblk b = {.slot = s, .spin_ticks = sys_spin_ticks};
	int rc = sys_try_local(&b);
	if (rc == 1) {
		*out = s->regs;
		return 1;
	}
	if (rc == 2) {
		sys_slow(&b, 3);
		if (b.local_ok) {
			*out = s->regs;
			return 1;
		}
	}
	return 0;
}

/* 戻る前: 数える、rflags を popfq で入れてよい印だけにする、TSD の基点を TlsSlots[63] に */
GRO void sys_done(struct ydk_sysblk *b)
{
	struct ydk_uslot *s = b->slot;
	if (s->t_run && s->t_post) {
		s->n_trips++;
		s->sum_wait += s->t_pick - s->t_post;
		s->sum_kernel += s->t_run - s->t_pick;
		s->sum_resume += __builtin_ia32_rdtsc() - s->t_run;
		s->t_post = 0;
	}
	s->n_fast++;
	/* CF、PF、AF、ZF、SF、DF、OF と AC、ID (TF と特権の印は入れない。IF は popfq では変わらない) */
	s->regs.rflags = (s->regs.rflags & 0x240cd5u) | 0x202u;
	__asm__ volatile("movq %0, %%gs:0x1678" : : "r"(s->regs.gsbase) : "memory");
	if (s->fresh_fp) {
		/* 使い回したスレッド: 前のゲストのスレッドの浮動小数点の状態を持ち越さない (新しいスレッドは初めの形で始まる) */
		s->fresh_fp = 0;
		__asm__ volatile("xrstor64 (%0)" : : "r"(fresh_xsave), "a"(-1), "d"(-1) : "memory");
	}
}

/*
 * 入口。rbx = 枠、r12 = 作業場、r13 = 遅い道の種類 (ホストのコードの中では Windows の ABI の callee-saved)。
 * 戻りは枠のレジスタをすべて読む (カーネルはシグナル、sigreturn、exec などで何でも変えうる)
 */
__asm__(".text\n"
	".globl ydk_sys_entry\n"
	"ydk_sys_entry:\n"
	"\tmovq %gs:0x1668, %r11\n"
	"\tmovq (%r11), %r11\n"
	"\tmovq %rax, 40(%r11)\n"
	"\tmovq %rcx, 48(%r11)\n"
	"\tmovq %rdx, 56(%r11)\n"
	"\tmovq %rbx, 64(%r11)\n"
	"\tmovq %rsp, 72(%r11)\n"
	"\tmovq %rbp, 80(%r11)\n"
	"\tmovq %rsi, 88(%r11)\n"
	"\tmovq %rdi, 96(%r11)\n"
	"\tmovq %r8, 104(%r11)\n"
	"\tmovq %r9, 112(%r11)\n"
	"\tmovq %r10, 120(%r11)\n"
	"\tmovq %r12, 136(%r11)\n"
	"\tmovq %r13, 144(%r11)\n"
	"\tmovq %r14, 152(%r11)\n"
	"\tmovq %r15, 160(%r11)\n"
	"\tmovq %rcx, 168(%r11)\n"
	"\tleaq 184(%r11), %rsp\n"
	"\tpushfq\n"
	"\tmovq 176(%r11), %rax\n"
	"\tmovq %rax, 128(%r11)\n"
	"\tmovq %r11, %rbx\n"
	"\tmovq %gs:0x1668, %r12\n"
	"\tmovq 8(%r12), %rsp\n"
	"\tcld\n"
	"\tsubq $32, %rsp\n"
	"\tmovq %r12, %rcx\n"
	"\tcall sys_try_local\n"
	"\ttestl %eax, %eax\n"
	"\tjz 0f\n"
	"\tcmpl $1, %eax\n"
	"\tje 3f\n"
	"\tmovl $3, %r13d\n"
	"\tcall ydk_sys_slow\n"
	"\tcmpl $0, 36(%r12)\n"
	"\tjnz 3f\n"
	"0:\n"
	"\tmovq %r12, %rcx\n"
	"\tcall sys_post\n"
	"\ttestl %eax, %eax\n"
	"\tjz 1f\n"
	"\tmovl $1, %r13d\n"
	"\tcall ydk_sys_slow\n"
	"1:\n"
	"\tmovq %r12, %rcx\n"
	"\tcall sys_spin\n"
	"\ttestl %eax, %eax\n"
	"\tjz 2f\n"
	"\tmovl $2, %r13d\n"
	"\tcall ydk_sys_slow\n"
	"2:\n"
	"\tmovq %r12, %rcx\n"
	"\tcall sys_done\n"
	"3:\n"
	"\tmovq 168(%rbx), %rax\n"
	"\tmovq %rax, %gs:0x1670\n"
	"\tleaq 176(%rbx), %rsp\n"
	"\tpopfq\n"
	"\tmovq 40(%rbx), %rax\n"
	"\tmovq 48(%rbx), %rcx\n"
	"\tmovq 56(%rbx), %rdx\n"
	"\tmovq 80(%rbx), %rbp\n"
	"\tmovq 88(%rbx), %rsi\n"
	"\tmovq 96(%rbx), %rdi\n"
	"\tmovq 104(%rbx), %r8\n"
	"\tmovq 112(%rbx), %r9\n"
	"\tmovq 120(%rbx), %r10\n"
	"\tmovq 136(%rbx), %r12\n"
	"\tmovq 144(%rbx), %r13\n"
	"\tmovq 152(%rbx), %r14\n"
	"\tmovq 160(%rbx), %r15\n"
	"\tmovq 72(%rbx), %rsp\n"
	"\tmovq %rbx, %r11\n"
	"\tmovq 64(%r11), %rbx\n"
	"\tmovq 128(%r11), %r11\n"
	"\tjmp *%gs:0x1670\n"
	".globl ydk_sys_entry_end\n"
	"ydk_sys_entry_end:\n"
	/* 遅い道: r12 = 作業場、r13d = 種類。入る時 rsp は 16 の倍数 + 8 */
	"ydk_sys_slow:\n"
	"\tpushq %rbp\n"
	"\tmovq 24(%r12), %rbp\n"
	"\tmovl $-1, %eax\n"
	"\tmovl $-1, %edx\n"
	"\txsave64 (%rbp)\n"
	"\tsubq $32, %rsp\n"
	"\tmovq %r12, %rcx\n"
	"\tmovl %r13d, %edx\n"
	"\tcall sys_slow\n"
	"\taddq $32, %rsp\n"
	"\tmovl $-1, %eax\n"
	"\tmovl $-1, %edx\n"
	"\txrstor64 (%rbp)\n"
	"\tpopq %rbp\n"
	"\tret\n");
extern void ydk_sys_entry(void);
extern void ydk_sys_entry_end(void);

/* スレッドごとの速い経路の準備 (guest_entry で。TEB はまだ無傷) */
static void sys_thread_setup(int idx, uint64_t hstack_top)
{
	struct ydk_sysblk *b = &sysblk[idx];
	b->slot = &sh->slot[idx];
	b->hstack = hstack_top & ~(uint64_t)15;
	b->spin_ticks = sys_spin_ticks;
	b->idx = idx;
	if (!b->xsave && !sh->a64) {
		uint8_t *x = VirtualAlloc(NULL, (xsave_size + 4095) & ~4095u, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
		if (!x) {
			fprintf(stderr, "ydkproc: xsave の置き場を取れない\\n");
			ExitProcess(2);
		}
		b->xsave = x; /* 0 で埋まっている (xrstor の見出しも正しい) */
	}
	__writegsqword(YDK_SYS_TEB_ENTRY, (uint64_t)(uintptr_t)ydk_sys_entry);
	__writegsqword(YDK_SYS_TEB_BLK, (uint64_t)(uintptr_t)b);
}

/* ホストのスタックを前もって使えるようにする (ガードページを TEB が無傷の間に下げておく。毒を置いた後は伸ばせない) */
static __attribute__((noinline)) void stack_touch(void)
{
	volatile uint8_t buf[64 * 1024];
	for (size_t i = 0; i < sizeof buf; i += 4096)
		buf[i] = 0;
	buf[sizeof buf - 1] = 0;
}
/* arm64 のプロセスのスレッド (a64run.h)。既定では YDK_A64_STACK_GAP + 8 KB までだけ触り、RAS の下は ras_touch に任せる */
static __attribute__((noinline)) void stack_touch_a64_old(void)
{
	volatile uint8_t buf[YDK_A64_STACK_TOUCH];
	for (size_t i = sizeof buf; i > 0; i -= 4096) /* ガードページを上から 1 枚ずつ下げる */
		buf[i - 1] = 0;
	buf[0] = 0;
}
static __attribute__((noinline)) void stack_touch_a64_slim(void)
{
	volatile uint8_t buf[YDK_A64_STACK_GAP + 8 * 1024];
	for (size_t i = sizeof buf; i > 0; i -= 4096)
		buf[i - 1] = 0;
	buf[0] = 0;
}
static void stack_touch_a64(void)
{
	static int old = -1;
	if (old < 0) {
		const char *e = getenv("YDK_A64_STACK_TOUCH_OLD");
		old = e && *e == '1';
	}
	if (old)
		stack_touch_a64_old();
	else
		stack_touch_a64_slim();
}

/* デバッガーの口: 新しいスレッドが止まる所 (ydkd-xnu のデバッグのスレッドが止め、ゲストのレジスタで再開する) */
__asm__(".text\n.globl ydk_park\nydk_park:\n\tint3\n\tud2\n");
extern void ydk_park(void);

/* ゲストのスレッドの入口 (ydkd-xnu が CreateRemoteThread で作る。引数は枠の番号) */
static DWORD WINAPI guest_entry(void *arg)
{
	int idx = (int)((intptr_t)arg & (YDK_ENTRY_NOPARK - 1));
	TlsSetValue(tls_slot, (void *)(intptr_t)idx);
	/*
	 * 前のスレッドが TerminateThread で終わって同じ枠を再利用する時 (uproc_thread_exit の IDLE_MAX 超過など)、
	 * 静的配列に前のスレッドの ha64 / htrap が残る。残ったまま host_wait に入ると ydk_a64_resume → RtlRestoreContext で
	 * この入口に戻り続けて CPU 100% の無限ループになるため、必ず初期化する
	 */
	htrap[idx] = 0;
	ha64[idx] = 0;
	hctx_has_ex[idx] = 0;
	/* このスタックの、ここから下を host_wait と速い経路が使う (guest_entry には戻らない) */
	hstack[idx] = (uint64_t)(uintptr_t)__builtin_frame_address(0) - 256;
	if (!sh->a64) {
		stack_touch();
		sys_thread_setup(idx, hstack[idx]);
		hctx_init_slot(idx);
	}
	if (idx == 1 && sh->a64) {
		/*
		 * プロセスで 1 回だけ (2026-12-25)。最初のスレッドが終わった後に枠 1 のスレッドが作り直されると、ここをもう一度通る。走っている途中で
		 * a64_aot_warm をやり直すと、共有領域を外した launchd_sim が、もう無いキャッシュの頭を確かめに行って止まらなくなり、a64_jit_mark を
		 * やり直すと、使い回しの時に戻る所がこのゲストのコードの後ろになる
		 */
		static int warmed;
		hctx_init_slot(idx);
		stack_touch_a64();
		ydk_a64_warm(idx);
		if (!warmed) {
			warmed = 1;
			a64_aot_warm();
			a64_jit_mark();
		}
	}
	if (idx == 1)
		InterlockedExchange((volatile LONG *)&sh->slot1_ready, 1);
	if (sh->trap_debug && !((intptr_t)arg & YDK_ENTRY_NOPARK))
		ydk_park(); /* 戻らない (ydkd-xnu がゲストへ向ける) */
	hctx_has_ex[idx] = 0;
	if (!sh->a64) {
		CONTEXT *fb = hctx_fb(idx);
		if (fb) {
			RtlCaptureContext(fb);
			fb->ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER | CONTEXT_FLOATING_POINT;
		}
	}
	host_wait(idx);
}

int main(int argc, char **argv)
{
	if (argc < 3 || argc > 5) {
		fprintf(stderr, "ydkproc: ydkd-xnu が起動する (引数: 共有のセクション、mailbox のセクション [、ydkd-xnu の pid [、stderr]])\n");
		return 2;
	}
	HANDLE hs = (HANDLE)(uintptr_t)strtoull(argv[1], NULL, 16);
	HANDLE hm = (HANDLE)(uintptr_t)strtoull(argv[2], NULL, 16);
	/*
	 * 4 つ目の引数 (12-13): ydkd-xnu の pid。handle を受け継がずに起こされたので、2 つのセクションと準備の知らせは ydkd-xnu の
	 * handle の値のまま来る。ydkd-xnu から写して使う (受け継ぎは親のハンドル表を全部たどり、macOS 全体では 1 回 約 49 ms 掛かった)
	 */
	HANDLE parent = NULL;
	if (argc >= 4) {
		parent = OpenProcess(PROCESS_DUP_HANDLE, FALSE, (DWORD)strtoul(argv[3], NULL, 10));
		/* 5 つ目: ydkd-xnu の stderr (受け継がないので、写して fd 2 に付け直す。ydkproc の誤りの行が play.log に残るように) */
		HANDLE pe = argc == 5 ? (HANDLE)(uintptr_t)strtoull(argv[4], NULL, 16) : NULL, e2 = NULL;
		if (parent && pe && DuplicateHandle(parent, pe, GetCurrentProcess(), &e2, 0, FALSE, DUPLICATE_SAME_ACCESS)) {
			int fd = _open_osfhandle((intptr_t)e2, 0);
			if (fd >= 0) {
				_dup2(fd, 2);
				SetStdHandle(STD_ERROR_HANDLE, (HANDLE)_get_osfhandle(2));
			}
		}
		HANDLE a = NULL, b = NULL;
		if (!parent || !DuplicateHandle(parent, hs, GetCurrentProcess(), &a, 0, FALSE, DUPLICATE_SAME_ACCESS) ||
		    !DuplicateHandle(parent, hm, GetCurrentProcess(), &b, 0, FALSE, DUPLICATE_SAME_ACCESS)) {
			fprintf(stderr, "ydkproc: ydkd-xnu から共有のセクションを写せない (%lu)\n", GetLastError());
			return 2;
		}
		hs = a;
		hm = b;
	}
	sh = MapViewOfFile(hs, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(*sh));
	mb = MapViewOfFile(hm, FILE_MAP_ALL_ACCESS, 0, 0, 65536);
	if (!sh || !mb || sh->magic != YDK_USHARED_MAGIC || sh->version != YDK_USHARED_VERSION) {
		fprintf(stderr, "ydkproc: 共有のメモリが読めない\n");
		return 2;
	}
	/*
	 * TLS の 60〜63 番を予約する (60〜62 は syscall の速い経路、63 は TSD の基点の置き場所。TlsAlloc は空いている一番
	 * 小さい番号を返すので、60〜63 が出るまで取り、ほかは返す)。%gs で読み返せることも確かめる
	 */
	{
		DWORD got[64];
		int n = 0;
		DWORD i = TLS_OUT_OF_INDEXES;
		while (n < 64 && (i = TlsAlloc()) != TLS_OUT_OF_INDEXES && i < YDK_SYS_TLS_FIRST)
			got[n++] = i;
		int ok = i == YDK_SYS_TLS_FIRST;
		for (DWORD w = YDK_SYS_TLS_FIRST + 1; ok && w <= YDK_TSD_TLS_INDEX; w++)
			ok = TlsAlloc() == w;
		for (int k = 0; k < n; k++)
			TlsFree(got[k]);
		for (DWORD w = YDK_SYS_TLS_FIRST; ok && w <= YDK_TSD_TLS_INDEX; w++) {
			TlsSetValue(w, (void *)(uintptr_t)(0x5a5a1200 + w));
			ok = __readgsqword(0x1480 + 8 * w) == 0x5a5a1200 + w;
			TlsSetValue(w, NULL);
		}
		if (!ok) {
			fprintf(stderr, "ydkproc: TLS の %d〜%d 番を予約できない (%lu)\n", YDK_SYS_TLS_FIRST, YDK_TSD_TLS_INDEX,
				(unsigned long)i);
			return 2;
		}
	}
	/* 速い経路: ntdll の Nt* (TEB を使わない)、xsave の大きさ (今の XCR0 の分)、空回りの長さ (rdtsc の数) */
	{
		HMODULE nt = GetModuleHandleA("ntdll.dll");
		nt_set_event = (nt_set_event_fn)(void *)GetProcAddress(nt, "NtSetEvent");
		nt_wait = (nt_wait_fn)(void *)GetProcAddress(nt, "NtWaitForSingleObject");
		HMODULE kb = GetModuleHandleA("kernelbase.dll");
		if (kb) {
			fn_wait_on_addr = (wait_on_addr_fn)(void *)GetProcAddress(kb, "WaitOnAddress");
			fn_wake_single = (wake_by_addr_fn)(void *)GetProcAddress(kb, "WakeByAddressSingle");
			fn_wake_all = (wake_by_addr_fn)(void *)GetProcAddress(kb, "WakeByAddressAll");
		}
		sh->ulock_probe_lo = (uint64_t)(uintptr_t)ydk_ulock_probe_lo;
		sh->ulock_probe_hi = (uint64_t)(uintptr_t)ydk_ulock_probe_hi;
		sh->ulock_probe_fail = (uint64_t)(uintptr_t)ydk_ulock_probe_fail;
		unsigned r[4];
		__cpuid_count(0xd, 0, r[0], r[1], r[2], r[3]);
		xsave_size = r[1];
		if (!nt_set_event || !nt_wait || xsave_size < 576 || xsave_size > 65536) {
			fprintf(stderr, "ydkproc: 速い経路の準備ができない (xsave %u)\n", xsave_size);
			return 2;
		}
		if (!sh->a64) {
			fresh_xsave = VirtualAlloc(NULL, (xsave_size + 4095) & ~4095u, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
			if (!fresh_xsave) {
				fprintf(stderr, "ydkproc: xsave の置き場を取れない\n");
				return 2;
			}
			*(uint16_t *)(fresh_xsave + 0) = 0x37f;    /* FCW (XSTATE_BV の x87 が 0 なので使われないが、形のため) */
			*(uint32_t *)(fresh_xsave + 24) = 0x1f80;  /* MXCSR (xrstor は XSTATE_BV に依らず読む) */
		}
		if (sh->spin_ticks) {
			sys_spin_ticks = sh->spin_ticks; /* ydkd-xnu が測ったもの (起動ごとに 1 ms 測らない) */
		} else {
			LARGE_INTEGER f, q0, q1;
			QueryPerformanceFrequency(&f);
			QueryPerformanceCounter(&q0);
			uint64_t c0 = tsc_now();
			do
				QueryPerformanceCounter(&q1);
			while (q1.QuadPart - q0.QuadPart < f.QuadPart / 1000); /* 1 ms */
			uint64_t c1 = tsc_now();
			sys_spin_ticks = (c1 - c0) * (uint64_t)f.QuadPart / (uint64_t)(q1.QuadPart - q0.QuadPart) * YDK_SPIN_US / 1000000;
		}
		sh->sys_entry = (uint64_t)(uintptr_t)ydk_sys_entry;
		sh->sys_entry_end = (uint64_t)(uintptr_t)ydk_sys_entry_end;
	}
	tls_slot = TlsAlloc();
	/* red zone の重なりの数え (既定は使わない)。ydkd-xnu が番地の空間を見る前 (ready の前) に置く */
	rzc = rzc_open(GetCurrentProcessId(), 1);
	rzc_enabled = rzc ? rzc->enabled : 0;
	gsv_init();
	{
		DWORD clen = 0;
		InitializeContext(NULL, CONTEXT_CONTROL | CONTEXT_INTEGER | CONTEXT_FLOATING_POINT | CONTEXT_XSTATE, NULL, &clen);
		hctx_ex_len = clen;
	}
	AddVectoredExceptionHandler(1, veh);
	sh->thread_entry = (uint64_t)(uintptr_t)guest_entry;
	sh->park_rip = (uint64_t)(uintptr_t)ydk_park;
	sh->mailbox_child = (uint64_t)(uintptr_t)mb;
	/* スレッドの作り置き (ushared.h の版 10): ydkd-xnu が積んだ枠のスレッドを、このスレッドが自分のプロセスの中で作る */
	HANDLE mk = CreateEventA(NULL, FALSE, FALSE, NULL);
	sh->mk_event = (uint64_t)(uintptr_t)mk;
	InterlockedExchange((volatile LONG *)&sh->ready, 1);
	if (sh->ready_event) {
		HANDLE rev = (HANDLE)(uintptr_t)sh->ready_event, own = NULL;
		if (parent && DuplicateHandle(parent, rev, GetCurrentProcess(), &own, EVENT_MODIFY_STATE, FALSE, 0)) {
			SetEvent(own);
			CloseHandle(own);
		} else if (!parent) {
			SetEvent(rev);
		}
	}
	if (parent)
		CloseHandle(parent);
	/* ゲストのスレッドはほかのスレッドで走る。このスレッドは作り置きの頼みを待つ (プロセスはカーネルが終わらせる) */
	for (;;) {
		if (!mk) {
			Sleep(INFINITE);
			continue;
		}
		WaitForSingleObject(mk, INFINITE);
		while (sh->mk_tail != sh->mk_head) {
			uint32_t t = sh->mk_req[sh->mk_tail % 64];
			if (t > 0 && t < YDK_USLOTS) {
				DWORD tid = 0;
				HANDLE h = CreateThread(NULL, 256 * 1024, guest_entry, (void *)(intptr_t)(t | YDK_ENTRY_NOPARK),
							STACK_SIZE_PARAM_IS_A_RESERVATION, &tid);
				sh->mk[t].tid = tid;
				sh->mk[t].handle = (uint64_t)(uintptr_t)h;
				InterlockedExchange((volatile LONG *)&sh->mk[t].ready, h ? 1 : 2);
			}
			InterlockedIncrement((volatile LONG *)&sh->mk_tail);
		}
		if (sh->a64 && __atomic_load_n(&sh->a64_recycle, __ATOMIC_ACQUIRE) == 10) {
			int ok = ydk_a64_trim();
			InterlockedExchange((volatile LONG *)&sh->a64_recycle, ok ? 11 : 12);
		}
	}
}
