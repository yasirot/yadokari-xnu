/*
 * SPDX-License-Identifier: APSL-2.0
 *
 * このファイルは XNU (xnu-12377.121.6) の osfmk/i386/mp_native.c の代わりで、関数の一部は元のファイルから写している。
 * そのため APSL 2.0 で配る (MIT ではない。リポジトリの直下の LICENSES/APSL-2.0.txt)。yadokari-xnu の作者が
 * 2026-11-30 から変えている (それより後の変えた日は、このリポジトリの git の記録にある)。
 *
 * Portions Copyright (c) 2000-2009 Apple Inc. All rights reserved.
 *
 * This file contains Original Code and/or Modifications of Original Code
 * as defined in and that are subject to the Apple Public Source License
 * Version 2.0 (the 'License'). You may not use this file except in
 * compliance with the License. Please obtain a copy of the License at
 * http://www.opensource.apple.com/apsl/ and read it before using this
 * file.
 *
 * The Original Code and all software distributed under the License are
 * distributed on an 'AS IS' basis, WITHOUT WARRANTY OF ANY KIND, EITHER
 * EXPRESS OR IMPLIED, AND APPLE HEREBY DISCLAIMS ALL SUCH WARRANTIES,
 * INCLUDING WITHOUT LIMITATION, ANY WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE, QUIET ENJOYMENT OR NON-INFRINGEMENT.
 * Please see the License for the specific language governing rights and
 * limitations under the License.
 *
 * yadokari-xnu の arch 層: 複数の CPU (SMP)。osfmk/i386/mp_native.c の代わり (ローカル APIC を使う所) と、CPU の
 * kext (AppleACPICPU) がする CPU の登録と起動。
 *
 * CPU 1 つを Windows のスレッド 1 本が受け持つ (internal/design/x1-plan.md の「確かめた結果 2: スレッドの形」)。
 * - 起動: x86 では AppleACPICPU が ml_processor_register で全部の CPU を登録してから 1 つずつ起こし、起こされる側は
 *   INIT / STARTUP の IPI で slave_pstart → i386_init_slave → do_init_slave に入る。ここでは起動の LOCKDOWN 段で
 *   (IOKit の後、bsd_init の前。割り込みは許されている) 同じ順に ml_processor_register を呼ぶ。起こされる側は
 *   ホストの cpu_start が作るスレッドで ydk_cpu_entry に入り、do_init_slave の特権の要らない所 (cpu_thread_init、
 *   cpu_init、secondary_cpu_main) をする
 * - IPI: i386_cpu_IPI は、相手の CPU の「保留の IPI」の印を立ててホストの cpu_wake で起こす。相手は割り込みを許した
 *   とき、止まっていて起きたとき、ロックで回っているとき (パッチ 0010) に、割り込みとして cpu_signal_handler を呼ぶ
 *   (idle_ydk.c の ydk_timer_check)。ほかの CPU の TLB を消す IPI は要らない (ホストのビューは全部の CPU で共通。
 *   pmap_flush_tlbs はビューを合わせて戻る。パッチ 0005)
 * - NMI は無い。ふつうの IPI として送る (NMI でしか届かない panic の知らせなどは届かない)
 */
#include <stdint.h>
#include <stdbool.h>
#include <i386/cpu_data.h>
#include <i386/cpu_number.h>
#include <i386/machine_routines.h>
#include <i386/machine_cpu.h>
#include <i386/misc_protos.h>
#include <i386/mp.h>
#include <i386/lapic.h>
#include <i386/pmap.h>
#include <i386/bit_routines.h>
#include <i386/locks.h>
#include <i386/cpuid.h>
#include <i386/cpu_capabilities.h>
#include <i386/commpage/commpage.h>
#include <kern/assert.h>
#include <kern/debug.h>
#include <kern/processor.h>
#include <kern/startup.h>
#include <pexpert/pexpert.h>
#include <ydk_xnu/host.h>
#include <ydk_xnu/window.h>
#include <mach_assert.h>
#include <machine/static_if.h>

#if !MACH_ASSERT
/*
 * RELEASE 版 (MACH_ASSERT が 0) でも、libkern の kxld (kext のリンク) は assert を入れてコンパイルされ、assert の
 * static_if の鍵を参照する (XNU は鍵を MACH_ASSERT の時だけ kern/debug.c で定義する)。kxld のコードが前提にする初めの値
 * (入) で定義する。kxld は起動の kext のリンクでだけ動く
 */
STATIC_IF_KEY_DEFINE_TRUE(mach_assert);
#endif

extern const struct ydk_host_ops *ydk_host;
extern void kprintf(const char *fmt, ...) __printflike(1, 2);
void ydk_timer_check(void); /* idle_ydk.c */

/* osfmk/i386、osfmk/kern (ヘッダで出していないもの) */
extern cpu_data_t *cpu_data_alloc(boolean_t is_boot_cpu);
extern void cpu_thread_alloc(int cpu);
extern void cpu_thread_init(void);
extern void cpu_init(void);
extern void cpu_topology_sort(int ncpus);
extern kern_return_t cpu_topology_start_cpu(int cpunum);
extern void mp_cpus_call_cpu_init(int cpu);
extern void random_cpu_init(int cpu);
extern void sched_cpu_init_completed(void);
extern void secondary_cpu_main(void *machine_param) __attribute__((noreturn));
extern uint32_t TSC_sync_margin;
extern uint64_t LockTimeOut, LockTimeOutTSC, TLBTimeOut, tscFreq;
extern uint32_t LockTimeOutUsec;
extern void init_fpu(void);

/* 今の CPU の番号 (pexpert のフラグでコンパイルする pe_kprintf.c から) */
int ydk_cpu_number(void);
int
ydk_cpu_number(void)
{
	return cpu_number();
}

/* --- mp_native.c の代わり --- */

/* CPU ごとの保留の IPI (i386_cpu_IPI が立て、ydk_timer_check が落として cpu_signal_handler を呼ぶ) */
volatile int ydk_ipi_pending[MAX_CPUS];

boolean_t i386_smp_init(int nmi_vector, i386_intr_func_t nmi_handler, int ipi_vector, i386_intr_func_t ipi_handler);
boolean_t
i386_smp_init(int nmi_vector, i386_intr_func_t nmi_handler, int ipi_vector, i386_intr_func_t ipi_handler)
{
	(void)nmi_vector;
	(void)nmi_handler;
	(void)ipi_vector;
	(void)ipi_handler;
	return TRUE;
}

void i386_cpu_IPI(int cpu);
void
i386_cpu_IPI(int cpu)
{
	__atomic_store_n(&ydk_ipi_pending[cpu], 1, __ATOMIC_SEQ_CST);
	/* 自分あての IPI は、次に割り込みを許した所で届く */
	if (cpu != cpu_number()) {
		ydk_host->cpu_wake((uint32_t)cpu);
	}
}

static boolean_t NMIPIs_enabled = FALSE;

void NMIPI_enable(boolean_t enable);
void
NMIPI_enable(boolean_t enable)
{
	NMIPIs_enabled = enable;
}

void i386_send_NMI(int cpu);
void
i386_send_NMI(int cpu)
{
	boolean_t state = ml_set_interrupts_enabled(FALSE);
	i386_cpu_IPI(cpu);
	(void)ml_set_interrupts_enabled(state);
}

/*
 * 回って待つ所 (ロック、ほかの CPU の答え) が呼ぶ。割り込みが禁止なら x86 の版と同じく TLB の印だけを見る。許されて
 * いれば、本物の CPU ならその間に割り込みを受けるので、時刻の来たタイマーと保留の IPI を配る (パッチ 0010 が、許された
 * ままロックで回る所からも呼ぶ)
 */
void handle_pending_TLB_flushes(void);
void
handle_pending_TLB_flushes(void)
{
	if (ml_get_interrupts_enabled()) {
		ydk_timer_check();
		return;
	}
	volatile int *my_word = &current_cpu_datap()->cpu_signals;
	if (i_bit(MP_TLB_FLUSH, my_word) && (pmap_tlb_flush_timeout == FALSE)) {
		i_bit_clear(MP_TLB_FLUSH, my_word);
		pmap_update_interrupt();
	}
}

/* 起こされる CPU の入口 (ホストが作ったスレッドで、TLS にこの CPU の cpu_data を置いてから呼ぶ) */
static void
ydk_cpu_entry(uint32_t cpu)
{
	if ((uint32_t)cpu_number() != cpu) {
		panic("ydk: cpu %u started with the cpu data of cpu %d", cpu, cpu_number());
	}
	/* do_init_slave のうち、要る所 (CR0、syscall の MSR、ページの表、APIC、MTRR はホストのもの) */
	init_fpu();             /* この CPU の cpu_xstate (XCR0 は Windows のものと同じ値だけ。ydkd-xnu の xsetbv の真似) */
	cpu_thread_init();
	cpu_init();             /* cpu_running を立てる (起こした CPU がこれを待つ) */
	secondary_cpu_main(FULL_SLAVE_INIT);
}

/* x86 の版は INIT と STARTUP の IPI を送る。ここではホストに CPU のスレッドを作らせる */
void i386_start_cpu(int lapic_id, int cpu_num);
void
i386_start_cpu(int lapic_id, int cpu_num)
{
	(void)lapic_id;
	if (ydk_host->cpu_start((uint32_t)cpu_num, ydk_host_addr((uint64_t)(uintptr_t)cpu_datap(cpu_num)),
	    ydk_cpu_entry) != 0) {
		panic("ydk: the host cannot start cpu %d", cpu_num);
	}
}

/* --- CPU の登録と起動 (osfmk/i386/machine_routines.c と同じ中身) --- */

static void
register_cpu(uint32_t lapic_id, processor_t *processor_out, boolean_t boot_cpu)
{
	cpu_data_t *this_cpu_datap = cpu_data_alloc(boot_cpu);
	assert(this_cpu_datap);
	int target_cpu = this_cpu_datap->cpu_number;
	assert((boot_cpu && (target_cpu == 0)) || (!boot_cpu && (target_cpu != 0)));
	lapic_cpu_map((int)lapic_id, target_cpu);
	this_cpu_datap->cpu_phys_number = lapic_id;
	if (!boot_cpu) {
		cpu_thread_alloc(this_cpu_datap->cpu_number);
		assert(this_cpu_datap->lcpu.core != NULL);
	}
	*processor_out = this_cpu_datap->cpu_processor;
}

/* ml_get_cpuid (local APIC の番号 → CPU の番号) は osfmk/i386/lapic.c のもの */

void
ml_cpu_init_completed(void)
{
	sched_cpu_init_completed();
}

kern_return_t
ml_processor_register(cpu_id_t cpu_id, uint32_t lapic_id, processor_t *processor_out, boolean_t boot_cpu,
    boolean_t start)
{
	static boolean_t done_topo_sort = FALSE;
	static uint32_t num_registered = 0;

	if (start == FALSE) {
		num_registered++;
		register_cpu(lapic_id, processor_out, boot_cpu);
		return KERN_SUCCESS;
	}
	if (!done_topo_sort) {
		cpu_topology_sort((int)num_registered);
		done_topo_sort = TRUE;
	}
	uint32_t cpunum = ml_get_cpuid(lapic_id);
	if (cpunum == 0xFFFFFFFF) {
		panic("trying to start invalid/unregistered CPU %d", lapic_id);
	}
	cpu_data_t *this_cpu_datap = cpu_datap(cpunum);
	this_cpu_datap->cpu_id = cpu_id;
	if (!boot_cpu) {
		mp_cpus_call_cpu_init((int)cpunum);
		random_cpu_init((int)cpunum);
	}
	*processor_out = this_cpu_datap->cpu_processor;
	kern_return_t ret = cpu_topology_start_cpu((int)cpunum);
	if (cpunum == num_registered - 1) {
		ml_cpu_init_completed();
	}
	return ret;
}

/* 眠っている CPU を起こす (x86 の版と同じ) */
void
machine_signal_idle(processor_t processor)
{
	cpu_interrupt(processor->cpu_id);
}

__dead2 void
machine_signal_idle_deferred(__unused processor_t processor)
{
	panic("Unimplemented");
}

__dead2 void
machine_signal_idle_cancel(__unused processor_t processor)
{
	panic("Unimplemented");
}

/*
 * commpage の CPU の数 (_COMM_PAGE_PHYSICAL_CPUS / LOGICAL_CPUS) を登録した後の数にする。commpage_populate
 * (vm_commpage_init) は起動の LOCKDOWN 段より前で、そのときの machine_info は CPU 0 だけの 1 だった (本物の Mac では
 * AppleACPICPU が PE_init_iokit の中で先に登録する)。ユーザーは sidt で CPU の番号 (0..N-1) を得るので、libdispatch の
 * 継続の置き場 (LOGICAL_CPUS 個の CPU ごとの領域) が、CPU 1 から上で領域の外に触れて SIGSEGV になっていた
 * (共有キャッシュでこの 2 つを読むのは libdispatch と libsystem_pthread)。ユーザーのプロセスはまだ無い (bsd_init の前) ので、ここで書き換えてよい
 */
static void
ydk_commpage_update_cpus(void)
{
	char *pages[2] = { commPagePtr32, commPagePtr64 };
	uint8_t phys = (uint8_t)machine_info.physical_cpu_max, logical = (uint8_t)machine_info.logical_cpu_max;
	for (int i = 0; i < 2; i++) {
		if (pages[i] == NULL) {
			continue;
		}
		volatile uint8_t *pp = (volatile uint8_t *)(pages[i] + (_COMM_PAGE_PHYSICAL_CPUS - _COMM_PAGE32_START_ADDRESS));
		volatile uint8_t *lp = (volatile uint8_t *)(pages[i] + (_COMM_PAGE_LOGICAL_CPUS - _COMM_PAGE32_START_ADDRESS));
		kprintf("xnu: smp: commpage%d physical %u -> %u, logical %u -> %u\n", i ? 64 : 32, *pp, phys, *lp, logical);
		*pp = phys;
		*lp = logical;
	}
}

/*
 * AppleACPICPU の代わり: 全部の CPU を登録してから、番号の順に起こす。CPU が 1 つなら何もしない (これまでと同じ形で
 * 走る)。CPU 0 の cpu_id (本物では IOCPU の対象) は無い (パッチ 0010 の PE_cpu_machine_init が受ける)
 */
static void
ydk_smp_boot(void)
{
	uint32_t n = ydk_host->ncpus;
	if (n <= 1) {
		return;
	}
	/*
	 * 時間切れ: ホストの CPU のスレッドは Windows に止められることがあり、本物の CPU の時間の前提 (スピンロックを
	 * 0.13 秒持たない、など) が成り立たない。ロックの時間切れの panic を止める (0 は「待ち続ける」)。CPU を起こす
	 * ときの TSC の比べ (started_cpu との待ち合わせ) もしない (TSC はホストの 1 つの時計)
	 */
	os_atomic_store(&lock_panic_timeout, 0, relaxed);
	TSC_sync_margin = 0;
	/*
	 * ml_init_lock_timeout がする所 (CPU が 1 つの間は 0 のままでよかった)。0 だと、ほかの CPU を回って待つ所
	 * (mp_spin_timeout、mp_cpus_call、割り込みの見張り) がすぐ時間切れの panic になる。ホストのスレッドは止められる
	 * ことがあるので、本物の 0.25 秒ではなく 20 秒にする。TLB の消しの時間切れは使わない (0 は panic しない)
	 */
	LockTimeOut = 20ull * NSEC_PER_SEC;
	LockTimeOutUsec = 20u * USEC_PER_SEC;
	LockTimeOutTSC = 20ull * tscFreq;
	TLBTimeOut = 0;
	/*
	 * トラップの記録 (DEVELOPMENT。cpu_topology_sort の traptrace_init が入れる) は使わない: 記録は割り込みの禁止を
	 * 前提にするが、ここでは user_trap を割り込みを許したスレッドの文脈から呼ぶ (user_ydk.c)。RELEASE 版には記録が無い
	 */
#if DEVELOPMENT || DEBUG
	{
		extern volatile int traptrace_enabled;
		traptrace_enabled = 0;
	}
#endif
	/*
	 * local APIC の番号: CPU ごとに別のコアにする (番号を CPUID の「コアの中のスレッドの数」おきにする。cpu_threads.c は
	 * 番号の下のビットで同じコアのスレッドを見分ける)。コアとスレッドの数は MSR 0x35 の影で --cpus にしてある (cpu_ydk.c)
	 */
	i386_cpu_info_t *ci = cpuid_info();
	uint32_t step = ci->cpuid_cores_per_package ? ci->cpuid_logical_per_package / ci->cpuid_cores_per_package : 1;
	if (step == 0) {
		step = 1;
	}
	processor_t p;
	for (uint32_t i = 0; i < n; i++) {
		(void)ml_processor_register(NULL, i * step, &p, i == 0, FALSE);
	}
	for (uint32_t i = 0; i < n; i++) {
		if (ml_processor_register(NULL, i * step, &p, i == 0, TRUE) != KERN_SUCCESS) {
			panic("ydk: cannot start cpu %u", i);
		}
	}
	kprintf("xnu: smp: %u cpus registered and started (logical %d physical %d)\n", n,
	    machine_info.logical_cpu_max, machine_info.physical_cpu_max);
	ydk_commpage_update_cpus();
	/*
	 * 起動の引数 ydk_panictest=1: ここでわざと panic する (panic の時の CPU の表と、ホストがほかの CPU を書き出すのを
	 * 確かめる口。todo の smphang)。付けなければ何もしない
	 */
	uint32_t pt = 0;
	if (PE_parse_boot_argn("ydk_panictest", &pt, sizeof(pt)) && pt == 1) {
		panic("ydk_panictest=1 (panic の時の書き出しの確かめ)");
	}
}
STARTUP(LOCKDOWN, STARTUP_RANK_FIRST, ydk_smp_boot);
