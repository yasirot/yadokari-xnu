/*
 * SPDX-License-Identifier: MIT
 *
 * yadokari-xnu の arch 層: カーネルのページフォルトを XNU の kernel_trap に届ける。
 *
 * 本物の x86 では、CPU がページフォルトでカーネルのスタックに割り込みの枠を積み、idt64.s が x86_saved_state64 を
 * 作って kernel_trap を呼ぶ。ここでは:
 * 1. ydkd-xnu の例外の処理が、窓の中のページフォルト (XNU のスレッド、rip が image の中、番地が image の外) を
 *    見つけ、レジスタを ydk_trap_regs (CPU ごと、スタックの外) に写し、rip を ydk_trap_entry、rsp をフォルトの時の
 *    rsp より 128 バイト下にして続ける
 * 2. ydk_trap_entry (cswitch_ydk.s) がそのスレッドのカーネルのスタックの上に枠を取り、ydk_trap_c を呼ぶ
 * 3. ydk_trap_c が x86_saved_state64 を組み、kernel_trap を呼ぶ (vm_fault、copyio の回復、panic はすべて XNU のもの)
 * 4. 戻ったら、状態 (kernel_trap が rip などを書き換えることがある) から全部のレジスタを戻して続ける (iret と同じく
 *    割り込みの許可の印も戻す)
 *
 * 本物の CPU と違って作る値: cs / ss はカーネルのもの (Windows の ring 3 のものではない)、rflags の IF は仮の印。
 */
#include <stdint.h>
#include <string.h>
#include <i386/cpu_data.h>
#include <i386/machine_routines.h>
#include <i386/pmap.h>
#include <i386/pmap_internal.h>
#include <i386/proc_reg.h>
#include <i386/seg.h>
#include <i386/thread.h>
#include <i386/trap.h>
#include <mach/i386/thread_status.h>
#include <kern/debug.h>
#include <ydk_xnu/host.h>
#include <ydk_xnu/window.h>

extern void kernel_trap(x86_saved_state_t *state, uintptr_t *lo_spp);
extern void ydk_pmap_sync(pmap_t pmap, vm_map_offset_t start, vm_map_offset_t end);
/* ホストのビューのずれ (PTE は許すのにフォルト) を写し直した番地と回数 (CPU ごと)。3 回続けば本当のずれとして止める */
static uint64_t ydk_oos_addr[YDK_MAX_CPUS];
static uint32_t ydk_oos_n[YDK_MAX_CPUS];
static uint32_t ydk_oos_logged;
/*
 * vm_fault が解けたと言うのに、ページの表が空のままだった回数 (CPU ごと、同じ番地で続いた分)。8 回で本当の行き詰まりとして止める。
 * 同じ所と同じ番地のフォルトが続くだけなら止めない: 1 ページの写しを「置く、触る、外す」と繰り返すと、毎回同じ番地になる
 * (Digital Color Meter の IOSurface。前はホストが 8 回で止めていた)
 */
static uint64_t ydk_stuck_addr[YDK_MAX_CPUS];
static uint32_t ydk_stuck_n[YDK_MAX_CPUS];
extern void ydk_kfault_stuck(uint64_t va, uint64_t rip, uint64_t err);
extern bool ydk_a64k_is_arm(uint64_t pc);
extern void ydk_a64k_x86_entry(void);

/* ホストが書く (CPU ごと。フォルトしたスレッドが受け持つ CPU の番号で引く) */
__attribute__((visibility("default"), used))
struct ydk_trap_regs ydk_trap_regs[YDK_MAX_CPUS];

/* 試験用: 入っていれば kernel_trap の代わりに呼ぶ (kmap_test.c の --test=fault) */
void (*ydk_trap_test_hook)(x86_saved_state64_t *ss);

/* 入口のアセンブリが戻すレジスタ (CONTEXT の順) と、戻った後の rsp (その下に rflags、rip を置いてある) */
struct ydk_resume {
	uint64_t gpr[16];
	uint64_t new_rsp;
};

enum { R_AX, R_CX, R_DX, R_BX, R_SP, R_BP, R_SI, R_DI, R_8, R_9, R_10, R_11, R_12, R_13, R_14, R_15 };

void ydk_trap_c(struct ydk_resume *res);
void
ydk_trap_c(struct ydk_resume *res)
{
	struct ydk_trap_regs *tr = &ydk_trap_regs[cpu_number()];
	struct ydk_trap_regs r = *tr;
	__atomic_store_n(&tr->busy, 0, __ATOMIC_RELEASE);

	x86_saved_state_t state;
	memset(&state, 0, sizeof(state));
	state.flavor = x86_SAVED_STATE64;
	x86_saved_state64_t *ss = &state.ss_64;
	ss->rax = r.gpr[R_AX];
	ss->rcx = r.gpr[R_CX];
	ss->rdx = r.gpr[R_DX];
	ss->rbx = r.gpr[R_BX];
	ss->rbp = r.gpr[R_BP];
	ss->rsi = r.gpr[R_SI];
	ss->rdi = r.gpr[R_DI];
	ss->r8 = r.gpr[R_8];
	ss->r9 = r.gpr[R_9];
	ss->r10 = r.gpr[R_10];
	ss->r11 = r.gpr[R_11];
	ss->r12 = r.gpr[R_12];
	ss->r13 = r.gpr[R_13];
	ss->r14 = r.gpr[R_14];
	ss->r15 = r.gpr[R_15];
	/* ホストが書いた番地 (窓の形) を XNU の整数の形に。ほかの汎用レジスタは、コードが持っていた値のまま */
	ss->cr2 = ydk_xnu_addr(r.addr);
	ss->isf.trapno = T_PAGE_FAULT;
	ss->isf.err = r.err;
	ss->isf.rip = ydk_xnu_addr(r.rip);
	ss->isf.rsp = ydk_xnu_addr(r.gpr[R_SP]);
	ss->isf.cs = KERNEL64_CS;
	ss->isf.ss = KERNEL_DS;

	/* ページフォルトは割り込みの門 (IF を落とす)。フォルトの時の印を rflags に入れ、印を落とす */
	boolean_t istate = ml_set_interrupts_enabled(FALSE);
	ss->isf.rflags = (r.rflags & ~(uint64_t)EFL_IF) | (istate ? EFL_IF : 0);

	/*
	 * ページの表がこの使い方を既に許しているのにフォルトしたなら、ホストのビューがページの表とずれている
	 * (pmap_sync の漏れ)。vm_fault に回すと何も変わらずに同じフォルトを繰り返すので、ここで名指しする
	 */
	int resynced = 0, a64k = 0;
	/*
	 * x86_64 のコードが arm64 の kext の関数を呼んだ (コールバック、vtable。a64k_ydk.c)。ホストは arm64 の image の中の
	 * 実行のフォルトだけをここへ渡す。arm64 の入口 (呼ばれた時と同じレジスタとスタックで) へ回し、r11 に呼ばれた番地を置く
	 */
	if ((r.err & T_PF_EXECUTE) && r.addr == r.rip && ydk_a64k_is_arm(r.rip)) {
		ss->r11 = r.rip;
		ss->isf.rip = ydk_xnu_addr((uint64_t)(uintptr_t)ydk_a64k_x86_entry);
		a64k = 1;
	} else if (YDK_KADDR_IN_HOST_KERNEL(r.addr) && ydk_trap_test_hook == NULL) {
		pt_entry_t *ptep = pmap_pte(kernel_pmap, ss->cr2);
		if (ptep != PT_ENTRY_NULL && (*ptep & INTEL_PTE_VALID) &&
		    (!(r.err & T_PF_WRITE) || (*ptep & INTEL_PTE_WRITE)) &&
		    (!(r.err & T_PF_EXECUTE) || !(*ptep & INTEL_PTE_NX))) {
			/*
			 * pmap_enter は PTE を書いてから pmap の錠の外で写す (pmap_sync.c) ので、ほかの CPU がその間に触ると、
			 * ここに来る (zone_expand_locked で 3 回、install-stage3.md の 7.5)。そのページだけ写してやり直す。
			 * 同じ CPU で同じ番地に 3 回続けて来たら、競り合いでなく本当のずれとして名指しする
			 */
			int cpu = cpu_number();
			if (ydk_oos_addr[cpu] == r.addr) {
				ydk_oos_n[cpu]++;
			} else {
				ydk_oos_addr[cpu] = r.addr;
				ydk_oos_n[cpu] = 1;
			}
			if (ydk_oos_n[cpu] > 3) {
				panic("ydk: page fault at %#llx (rip %#llx, err %#llx) but the PTE %#llx allows it: the host view "
				    "is out of sync", r.addr, r.rip, r.err, (unsigned long long)*ptep);
			}
			vm_map_offset_t pg = trunc_page(ss->cr2);
			ydk_pmap_sync(kernel_pmap, pg, pg + PAGE_SIZE);
			if (ydk_oos_logged++ < 16) {
				kprintf("ydk: kernel page fault at %#llx (rip %#llx) with a valid PTE; resynced the host view (race)\n",
				    r.addr, r.rip);
			}
			resynced = 1;
		} else {
			ydk_oos_addr[cpu_number()] = 0;
		}
	}

	if (resynced || a64k) {
		/* そのままやり直す (レジスタは変えない)。arm64 の入口へ回す時は上で rip と r11 を変えた */
	} else if (ydk_trap_test_hook) {
		ydk_trap_test_hook(ss);
	} else {
		kernel_trap(&state, NULL);
		int cpu = cpu_number();
		pt_entry_t *ptep = YDK_KADDR_IN_HOST_KERNEL(r.addr) ? pmap_pte(kernel_pmap, ss->cr2) : PT_ENTRY_NULL;
		if (!YDK_KADDR_IN_HOST_KERNEL(r.addr) || ss->isf.rip != ydk_xnu_addr(r.rip) || (ptep != PT_ENTRY_NULL && (*ptep & INTEL_PTE_VALID))) {
			ydk_stuck_addr[cpu] = 0;
		} else if (ydk_stuck_addr[cpu] != r.addr) {
			ydk_stuck_addr[cpu] = r.addr;
			ydk_stuck_n[cpu] = 1;
		} else if (++ydk_stuck_n[cpu] == 8) {
			ydk_kfault_stuck(ss->cr2, ss->isf.rip, r.err);
			panic("ydk: kernel page fault at %#llx (rip %#llx, err %#llx) is not resolved by vm_fault", r.addr, r.rip, r.err);
		}
	}

	/* iret と同じく、割り込みの許可の印を戻す */
	(void)ml_set_interrupts_enabled((ss->isf.rflags & EFL_IF) ? TRUE : FALSE);

	res->gpr[R_AX] = ss->rax;
	res->gpr[R_CX] = ss->rcx;
	res->gpr[R_DX] = ss->rdx;
	res->gpr[R_BX] = ss->rbx;
	res->gpr[R_BP] = ss->rbp;
	res->gpr[R_SI] = ss->rsi;
	res->gpr[R_DI] = ss->rdi;
	res->gpr[R_8] = ss->r8;
	res->gpr[R_9] = ss->r9;
	res->gpr[R_10] = ss->r10;
	res->gpr[R_11] = ss->r11;
	res->gpr[R_12] = ss->r12;
	res->gpr[R_13] = ss->r13;
	res->gpr[R_14] = ss->r14;
	res->gpr[R_15] = ss->r15;
	/* 戻り先のスタックに rip と rflags を置く (カーネルは -mkernel で red zone を使わない) */
	uint64_t *t = (uint64_t *)(uintptr_t)ss->isf.rsp;
	t[-1] = ydk_host_addr(ss->isf.rip); /* ret で使う (ホストの番地) */
	t[-2] = ss->isf.rflags;
	res->new_rsp = ydk_host_addr((uint64_t)(uintptr_t)&t[-2]);
}
