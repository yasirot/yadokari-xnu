/*
 * SPDX-License-Identifier: APSL-2.0
 *
 * このファイルは XNU (xnu-12377.121.6) の osfmk/i386/machine_routines.c の代わりで、関数の一部は元のファイルから写している。
 * そのため APSL 2.0 で配る (MIT ではない。リポジトリの直下の LICENSES/APSL-2.0.txt)。yadokari-xnu の作者が
 * 2026-11-28 から変えている (それより後の変えた日は、このリポジトリの git の記録にある)。
 *
 * Portions Copyright (c) 2000-2012 Apple Inc. All rights reserved.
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
 * yadokari-xnu の arch 層: osfmk/i386/machine_routines.c の代わり (internal/design/arch-layer.md の「置き換え」、CPU の行)。
 *
 * 元のファイルの記号のうち、ここに無いものは「arch 層にまだ無い記号」になり、触れた所で ydkd-xnu が名前を出して
 * 止まる。起動を進めながら 1 つずつ足す。
 *
 * - 割り込みの許可は、x86 の IF (cli / sti は特権命令、pushf で読む IF はユーザーモードでは常に 1) ではなく、CPU ごとの
 *   仮の印にする (internal/design/x1-plan.md の確かめた結果 3)。起動したときは x86 と同じく「禁止」
 * - panic の文は、機種に依らない panic_trap_to_debugger (osfmk/kern/debug.c) が最初に呼ぶ機種依存の口
 *   ml_panic_trap_to_debugger に、書式と引数のまま届く。ここで 1 行に整形してホストに出し、止める。XNU の panic の
 *   続き (paniclog、stackshot、デバッガ) にはまだ進まない
 */
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <i386/cpu_data.h>
#include <i386/machine_routines.h>
#include <i386/mp.h>
#include <mach/vm_param.h>
#include <kern/assert.h>
#include <kern/startup.h>
#include <kern/thread.h>
#include <kern/clock.h>
#include <kern/debug.h>
#include <kern/misc_protos.h>
#include <mach/machine.h>
#include <string.h>
#include <i386/pmap.h>
#include <vm/pmap.h>
#include <i386/seg.h>
#include <i386/cpuid.h>
#include <i386/fpu.h>
#include <i386/thread.h>
#include <kern/processor.h>
#include <IOKit/IOPlatformExpert.h>
extern void i386_deactivate_cpu(void);
#include <ydk_xnu/host.h>
#include <ydk_xnu/window.h>

extern const struct ydk_host_ops *ydk_host;
/* pe_kprintf.c */
extern void ydk_kvprintf(const char *fmt, va_list *ap);
extern void ydk_kprintf_flush(void);
void ydk_kprintf_raw(const char *fmt, ...) __printflike(1, 2);

/*
 * 静的な対応: x86 と同じく「物理番地 p は VM_MIN_KERNEL_ADDRESS | p」(カーネルの image は物理 1MB に置かれた形に
 * なる。窓の中の image は VM_MIN_KERNEL_ADDRESS + 1MB)。スライドは無い (vm_kernel_slide は 0)
 */
extern vm_offset_t vm_kernel_slide;

vm_offset_t
ml_static_ptovirt(vm_offset_t paddr)
{
	/*
	 * 本物の x86 では、ブートローダーが低い物理メモリを VM_MIN_KERNEL_ADDRESS + 物理番地に写している。ここで
	 * そう写っているのは image だけ (ホストが置く) なので、それより上 (RAM ディスクなど) は physmap の番地を返す
	 */
	if (paddr < ydk_xnu_addr(ydk_host->image_base) + ydk_host->image_size - VM_MIN_KERNEL_ADDRESS) {
		return paddr | VM_MIN_KERNEL_ADDRESS;
	}
	return YDK_PHYSMAP_BASE_XNU + paddr;
}

vm_offset_t
ml_static_slide(vm_offset_t vaddr)
{
	return vaddr + vm_kernel_slide;
}

vm_offset_t
ml_static_unslide(vm_offset_t vaddr)
{
	return vaddr - vm_kernel_slide;
}

void ydk_timer_check(void); /* idle_ydk.c */

/* CPU ごとの割り込みの許可の印 (cpu_number() で引く)。cpu_data_t は XNU の構造体なので欄を足さない */
static bool ydk_intr_enabled[MAX_CPUS];

boolean_t
ml_get_interrupts_enabled(void)
{
	return ydk_intr_enabled[cpu_number()];
}

boolean_t
ml_set_interrupts_enabled(boolean_t enable)
{
	bool *flag = &ydk_intr_enabled[cpu_number()];
	boolean_t old = *flag;

	assert(get_interrupt_level() ? (enable == FALSE) : TRUE);
	*flag = enable ? true : false;
	/* 許可に戻ったとき、時刻の来たタイマーの割り込みがあれば配る (本物の CPU が sti の直後に受けるのと同じ) */
	if (enable && !old) {
		ydk_timer_check();
	}
	/*
	 * x86 の版は、許可に戻すときに急ぎの AST があればその場でプリエンプションの割り込みを起こす。タイマーと AST を
	 * 協調的に配る所 (x1-plan.md の X1d の 4) を作るときに、ここで配る
	 */
	return old;
}

/*
 * cpu_pause() から (パッチ 0034)。本物の CPU は、interrupt が許可のまま spin している間にも interrupt を受ける。ここでは
 * spin の中に届ける所が無く、mutex の interlock を待つ spin (lck_mtx_unlock_slow) が rendezvous の IPI を受けずに
 * 起動が止まっていた (todo の smphang)。interrupt が許可なら、時刻の来た timer と pending の IPI を配る。禁止なら何もしない
 */
void ydk_cpu_pause(void);
void
ydk_cpu_pause(void)
{
	if (ydk_intr_enabled[cpu_number()]) {
		ydk_timer_check();
	}
}

/*
 * panic の時の CPU の表 (最初に panic した CPU だけが出す)。mp_rendezvous に応えない CPU が出た時 (todo の smphang)、
 * その CPU が割り込みを見る所を最後にいつ通ったか、配っている最中のままか、IPI が保留のままか、何のスレッドを
 * 走らせているかを見る。ほかの CPU の rip と呼んだ所の鎖はホスト (ydkd-xnu) が出す
 */
extern volatile int ydk_ipi_pending[MAX_CPUS];          /* mp_ydk.c */
extern uint64_t ydk_timer_deadline[MAX_CPUS];           /* rtclock_ydk.c */
extern volatile uint64_t ydk_last_check_tsc[MAX_CPUS];  /* idle_ydk.c */
extern bool ydk_in_intr(int cpu);                       /* idle_ydk.c */
extern uint64_t tscFreq;

static void
ydk_panic_cpu_table(void)
{
	static int printed;
	if (__atomic_exchange_n(&printed, 1, __ATOMIC_ACQ_REL)) {
		return;
	}
	static char sym[160];
	uint64_t now = mach_absolute_time(), tsc = __builtin_ia32_rdtsc();
	uint64_t tpm = tscFreq ? tscFreq / 1000 : 1;
	ydk_kprintf_raw("ydk: panic の時の CPU の表 (自分は cpu %d)\n", cpu_number());
	for (uint32_t i = 0; i < ydk_host->ncpus && i < MAX_CPUS; i++) {
		cpu_data_t *cdp = cpu_datap((int)i);
		if (cdp == NULL) {
			ydk_kprintf_raw("ydk:   cpu %u: 登録なし\n", i);
			continue;
		}
		if (!cdp->cpu_running) {
			/* まだ起こしていない CPU の cpu_active_thread は読まない (ここで page fault して、ホストの dump が途中で切れた) */
			ydk_kprintf_raw("ydk:   cpu %u: まだ起こしていない\n", i);
			continue;
		}
		uint64_t last = ydk_last_check_tsc[i];
		uint64_t dl = ydk_timer_deadline[i];
		thread_t th = cdp->cpu_active_thread;
		ydk_kprintf_raw("ydk:   cpu %u: running %d 割り込み %s 配り中 %d IPI 保留 %d signals %#x 最後に見た %lld ms 前 "
		    "タイマー %s%lld ms preempt %d intlevel %d\n", i, (int)cdp->cpu_running,
		    ydk_intr_enabled[i] ? "許可" : "禁止", (int)ydk_in_intr((int)i), ydk_ipi_pending[i], (unsigned)cdp->cpu_signals,
		    last ? (long long)((tsc - last) / tpm) : -1LL, dl == 0 ? "なし " : dl > now ? "+" : "-",
		    dl == 0 ? 0LL : (long long)((dl > now ? dl - now : now - dl) / NSEC_PER_MSEC),
		    (int)cdp->cpu_preemption_level, (int)cdp->cpu_interrupt_level);
		if (th != THREAD_NULL) {
			if (!th->continuation ||
			    !ydk_host->addr2sym(ydk_host_addr((uint64_t)(uintptr_t)th->continuation), sym, sizeof(sym))) {
				sym[0] = 0;
			}
			ydk_kprintf_raw("ydk:     スレッド %p%s state %#x wait_event %#llx continuation %s\n", th,
			    cdp->cpu_processor && th == cdp->cpu_processor->idle_thread ? " (idle)" : "", (unsigned)th->state,
			    (unsigned long long)th->wait_event, sym[0] ? sym : "なし");
		}
	}
}

void
ml_panic_trap_to_debugger(const char *panic_format_str, va_list *panic_args, unsigned int reason, void *ctx,
    uint64_t panic_options_mask, unsigned long panic_caller, const char *panic_initiator)
{
	(void)reason;
	(void)ctx;
	(void)panic_options_mask;
	va_list ap;

	static char sym[160];

	ydk_kprintf_flush();
	if (!ydk_host->addr2sym(ydk_host_addr(panic_caller), sym, sizeof(sym))) {
		sym[0] = 0;
	}
	ydk_kprintf_raw("panic(cpu %d caller %#lx%s%s%s%s): ", cpu_number(), panic_caller, sym[0] ? " " : "", sym,
	    panic_initiator ? " initiator " : "", panic_initiator ? panic_initiator : "");
	va_copy(ap, *panic_args);
	ydk_kvprintf(panic_format_str, &ap);
	va_end(ap);
	ydk_kprintf_raw("\n");
	ydk_panic_cpu_table();
	/* 呼んだ所の鎖 (rbp の鎖。今のスレッドのカーネルのスタックの中だけ) */
	{
		thread_t th = current_thread();
		uint64_t lo = th ? ydk_host_addr(th->kernel_stack) : 0, hi = lo + kernel_stack_size;
		uint64_t *fp = (uint64_t *)__builtin_frame_address(0);
		uint64_t prev = 0;
		for (int i = 0; i < 24 && fp; i++) {
			uint64_t f = (uint64_t)(uintptr_t)fp;
			if (lo && (ydk_host_addr(f) < lo || ydk_host_addr(f) + 16 > hi)) {
				break;
			}
			/*
			 * スタックの範囲が分からないとき (起動の初めの試験など) は、鎖がホストのスタックの残り物に入っても
			 * 止まるように、上へ進む 8 バイトそろいの番地だけをたどる (この PC では 0x14 → 0x1 を読んで落ちた)
			 */
			if ((f & 7) || f <= prev) {
				break;
			}
			prev = f;
			uint64_t ret = fp[1];
			if (!ydk_host->addr2sym(ydk_host_addr(ret), sym, sizeof(sym))) {
				sym[0] = 0;
			}
			ydk_kprintf_raw("  from %#llx %s\n", (unsigned long long)ret, sym);
			fp = (uint64_t *)(uintptr_t)fp[0];
		}
	}
	ydk_host->halt(YDK_HALT_PANIC);
	__builtin_unreachable();
}

/*
 * 電源を切る / 再起動 (boot.c が PE_halt_restart に置く)。reboot(2) は host_reboot → halt_all_cpus (「CPU halted」か
 * 「MACH Reboot」) → PEHaltRestart → IOPlatformExpert::haltRestart と進み、最後にこの関数ポインタを呼ぶ。本物の
 * Intel Mac では AppleACPIPlatform が置き、ACPI で電源を切るかリセットする。無いと -1 が返って halt_all_cpus の
 * while (1) で回り続けていた (ydkd-xnu が終わらない)。ファイルシステムの unmount と書き出しは、ここに来る前に
 * reboot_kernel が済ませている。ほかの種類 (panic の通知など) は、置かれていない時と同じく -1
 */
int ydk_halt_restart(unsigned int type);
int
ydk_halt_restart(unsigned int type)
{
	int32_t code;
	if (type == kPEHaltCPU) {
		code = YDK_HALT_POWEROFF;
	} else if (type == kPERestartCPU) {
		/* x86 の haltRestart は panic の再起動 (kPEPanicRestartCPU) もこれにする。panic の途中なら panic として止める */
		code = panic_active() ? YDK_HALT_PANIC : YDK_HALT_RESTART;
	} else {
		return -1;
	}
	if (code != YDK_HALT_PANIC) {
		extern void ydk_user_halt_report(void);
		ydk_user_halt_report(); /* user_ydk.c: syscall の表 (ydk_scstat) と帳簿の数 */
	}
	ydk_kprintf_flush();
	ydk_host->halt(code);
	__builtin_unreachable();
}

/* --- 元の machine_routines.c の変数 (ほかのファイルが読む)。値は ml_init_lock_timeout などが入れる (まだ) --- */
uint64_t LockTimeOut;
uint64_t TLBTimeOut;
uint64_t LockTimeOutTSC;
uint32_t LockTimeOutUsec;
uint64_t MutexSpin;
uint64_t low_MutexSpin;
int64_t high_MutexSpin;
uint64_t LastDebuggerEntryAllowance;
uint64_t delay_spin_threshold;
boolean_t virtualized = FALSE;
uint32_t ml_timer_eager_evaluations;
uint64_t ml_timer_eager_evaluation_max;
int plctrace_enabled = 0;

/* --- プリエンプションとスレッド (数は cpu_data の中。CPU_DATA() はパッチ 0002 で TLS から読む) --- */
void
_disable_preemption(void)
{
	disable_preemption_internal();
}

void
_enable_preemption(void)
{
	enable_preemption_internal();
}

thread_t
current_thread(void)
{
	return current_thread_fast();
}

boolean_t
ml_at_interrupt_context(void)
{
	return get_interrupt_level() != 0;
}

/*
 * x86 の版は、急ぎの AST があって割り込みが許されていれば、その場でプリエンプションのトラップ (int T_PREEMPT) を
 * 起こす。トラップと AST を協調的に配る所 (x1-plan.md の X1d の 4) を作るまでは何もしない
 */
void
kernel_preempt_check(void)
{
	assert(get_preemption_level() == 0);
}

extern unsigned int max_ncpus;
extern uint32_t max_cpus_from_firmware;

int
ml_early_cpu_max_number(void)
{
	int n = (int)max_ncpus;

	assert(startup_phase >= STARTUP_SUB_TUNABLES);
	if (max_cpus_from_firmware && (int)max_cpus_from_firmware < n) {
		n = (int)max_cpus_from_firmware;
	}
	return n - 1;
}

void
plctrace_disable(void)
{
	plctrace_enabled = 0;
}

vm_offset_t
ml_stack_remaining(void)
{
	uintptr_t local = (uintptr_t)&local;

	if (ml_at_interrupt_context()) {
		return local - (current_cpu_datap()->cpu_int_stack_top - INTSTACK_SIZE);
	}
	return local - current_thread()->kernel_stack;
}

boolean_t
ml_delay_should_spin(uint64_t interval)
{
	return interval < delay_spin_threshold;
}

uint64_t
ml_get_timebase_entropy(void)
{
	return __builtin_ia32_rdtsc();
}

/* --- 起動で使う短い関数 (x86 の版と同じ意味) --- */
uint64_t
ml_get_booter_memory_size(void)
{
	return 0;
}

void
ml_init_delay_spin_threshold(int threshold_us)
{
	nanoseconds_to_absolutetime((uint64_t)threshold_us * NSEC_PER_USEC, &delay_spin_threshold);
}

void
ml_init_interrupt(void)
{
	(void)ml_set_interrupts_enabled(TRUE);
}

kern_return_t
ml_static_protect(vm_offset_t vmaddr, vm_size_t size, vm_prot_t prot)
{
	assert(prot & VM_PROT_READ);
	pmap_mark_range(kernel_pmap, vmaddr, size, !(prot & VM_PROT_EXECUTE), !(prot & VM_PROT_WRITE));
	return KERN_SUCCESS;
}

boolean_t
ml_validate_nofault(vm_offset_t virtsrc, vm_size_t size)
{
	while (size > 0) {
		addr64_t pa = kvtophys(virtsrc);
		if (pa == 0 || !pmap_valid_page(i386_btop(pa))) {
			return FALSE;
		}
		vm_size_t n = PAGE_SIZE - (pa & PAGE_MASK);
		if (n > size) {
			n = size;
		}
		virtsrc += n;
		size -= n;
	}
	return TRUE;
}

size_t
ml_get_vm_reserved_regions(bool vm_is64bit, const struct vm_reserved_region **regions)
{
	(void)vm_is64bit;
	*regions = NULL;
	return 0;
}

int
ml_page_protection_type(void)
{
	return 0;
}

bool
ml_addr_in_non_xnu_stack(uintptr_t addr)
{
	(void)addr;
	return false;
}

void
ml_delay_on_yield(void)
{
}

bool
ml_unsafe_kernel_text(void)
{
	return true;
}

unsigned int
ml_get_cpu_types(void)
{
	return 1 << CLUSTER_TYPE_SMP;
}

unsigned int
ml_get_cluster_count(void)
{
	return 1;
}

void
ml_task_post_signature_processing_hook(task_t task)
{
	(void)task;
}

static boolean_t ydk_quiescing;

boolean_t
ml_is_quiescing(void)
{
	return ydk_quiescing;
}

void
ml_set_is_quiescing(boolean_t quiescing)
{
	ydk_quiescing = quiescing;
}

unsigned int
ml_get_cpu_number_type(cluster_type_t cluster_type, bool logical, bool available)
{
	(void)cluster_type;
	if (logical) {
		return available ? machine_info.logical_cpu : machine_info.logical_cpu_max;
	}
	return available ? machine_info.physical_cpu : machine_info.physical_cpu_max;
}

void
ml_get_cluster_type_name(cluster_type_t cluster_type, char *name, size_t name_size)
{
	(void)cluster_type;
	strlcpy(name, "Standard", name_size);
}

void
ml_map_cpus_to_clusters(uint8_t *table)
{
	for (int i = 0; i < machine_info.logical_cpu_max; i++) {
		table[i] = 0;
	}
}

/* CPU は今は 1 つで、起動の前に数が決まっている (boot.c)。待つことは無い */
void
ml_set_max_cpus(unsigned int max_cpus)
{
	if (max_cpus > 0 && max_cpus <= MAX_CPUS) {
		machine_info.max_cpus = (integer_t)(max_cpus < max_ncpus ? max_cpus : max_ncpus);
	}
}

unsigned int
ml_wait_max_cpus(void)
{
	return machine_info.max_cpus;
}

/* x86 の版は TLB の shootdown やスピンロックの時間切れの最中かを見る。ここではその仕組みが無いので panic の最中だけ */
boolean_t
machine_timeout_suspended(void)
{
	return panic_active();
}

/*
 * タイマーの合流 (coalescing) の設定が変わったときに呼ばれる (timer_set_user_idle_level、task_policy など。Recovery の
 * GUI が動き始めると来る)。x86 の版は thread_call の遅延タイマーと各 CPU のタイマーの列を並べ直す。ここでは thread_call
 * の方だけを並べ直す (CPU ごとの列は、次にタイマーを掛けるときに新しい設定で並ぶ)。並べ直しは「最中」の印
 * (ml_timer_forced_evaluation) が立っていることを assert で確かめるので、x86 の版と同じく錠の中で立てる
 */
static SIMPLE_LOCK_DECLARE(ydk_timer_eval_slock, 0);
static boolean_t ydk_timer_eval_in_progress;

boolean_t
ml_timer_forced_evaluation(void)
{
	return ydk_timer_eval_in_progress;
}

extern void thread_call_delayed_timer_rescan_all(void);
void
ml_timer_evaluate(void)
{
	simple_lock(&ydk_timer_eval_slock, LCK_GRP_NULL);
	ydk_timer_eval_in_progress = TRUE;
	thread_call_delayed_timer_rescan_all();
	ydk_timer_eval_in_progress = FALSE;
	simple_unlock(&ydk_timer_eval_slock);
}

/*
 * 起動に使った静的な領域 (低いメモリ、__KLD など) を VM に返す。ここでは image がセクションの外にあり、その静的な物理
 * 番地の physmap は触れないようにしてあるので (ydkd-xnu の physmem.c)、返さない。失うのは数 MB
 */
void
ml_static_mfree(vm_offset_t vaddr, vm_size_t size)
{
	(void)vaddr;
	(void)size;
}

/* --- CPU の起動と停止の知らせ (x86 の版と同じく、数えるもの以外は何もしない) --- */
void
ml_cpu_up_update_counts(int cpu_id)
{
	(void)cpu_id;
}

void
ml_cpu_down_update_counts(int cpu_id)
{
	(void)cpu_id;
}

void
ml_cpu_up(void)
{
}

void
ml_cpu_down(void)
{
	i386_deactivate_cpu();
}

void
ml_cpu_begin_state_transition(int cpu_id)
{
	(void)cpu_id;
}

void
ml_cpu_end_state_transition(int cpu_id)
{
	(void)cpu_id;
}

void
ml_cpu_power_enable(int cpu_id)
{
	(void)cpu_id;
}

void
ml_cpu_power_disable(int cpu_id)
{
	(void)cpu_id;
}

uint64_t
ml_gpu_stat(thread_t t)
{
	return t->machine.thread_gpu_ns;
}

void
ml_gpu_stat_update(uint64_t gpu_ns_delta)
{
	current_thread()->machine.thread_gpu_ns += gpu_ns_delta;
}

/* LDT は CPU に読ませない (lldt は特権命令)。どれを選んだかだけ覚える */
void
ml_cpu_set_ldt(int selector)
{
	current_cpu_datap()->cpu_ldt = selector;
}

bool
ml_did_interrupt_userspace(void)
{
	x86_saved_state_t *state = current_cpu_datap()->cpu_int_state;
	if (state == NULL) {
		return false;
	}
	uint64_t cs = is_saved_state64(state) ? saved_state64(state)->isf.cs : saved_state32(state)->cs;
	return (cs & SEL_PL) == SEL_PL_U;
}

/* 起動の終わりに x86 の版は __DATA_CONST を読み出しだけにする。image の保護はホストのもので、まだしない */
void
machine_lockdown(void)
{
}

/* 割り込みの中か、パッケージの CPU がすべて眠っているか (x86 の版は CPU の構成から数える。CPU が 1 つで、それが走って
 * いるので「すべて眠っている」ことは無い) */
void
ml_get_power_state(boolean_t *icp, boolean_t *pidlep)
{
	*icp = (get_interrupt_level() != 0);
	*pidlep = FALSE;
}

/*
 * CPU の情報 (ベクトルの命令の段階、キャッシュの大きさ)。cpuid から読む (cpuid はユーザーモードで使える)。x86 の版は
 * 「OS が SSE を使えるか」を CR4 で見るが、Windows のプロセスでは常に使える
 */
void
ml_cpu_get_info_type(ml_cpu_info_t *cpu_infop, cluster_type_t cluster_type)
{
	(void)cluster_type;
	if (cpu_infop == NULL) {
		return;
	}
	uint64_t f = cpuid_features();
	if (ml_fpu_avx_enabled()) {
		cpu_infop->vector_unit = 9;
	} else if (f & CPUID_FEATURE_SSE4_2) {
		cpu_infop->vector_unit = 8;
	} else if (f & CPUID_FEATURE_SSE4_1) {
		cpu_infop->vector_unit = 7;
	} else if (f & CPUID_FEATURE_SSSE3) {
		cpu_infop->vector_unit = 6;
	} else if (f & CPUID_FEATURE_SSE3) {
		cpu_infop->vector_unit = 5;
	} else if (f & CPUID_FEATURE_SSE2) {
		cpu_infop->vector_unit = 4;
	} else if (f & CPUID_FEATURE_SSE) {
		cpu_infop->vector_unit = 3;
	} else if (f & CPUID_FEATURE_MMX) {
		cpu_infop->vector_unit = 2;
	} else {
		cpu_infop->vector_unit = 0;
	}

	i386_cpu_info_t *ci = cpuid_info();
	cpu_infop->cache_line_size = ci->cache_linesize;
	cpu_infop->l1_icache_size = ci->cache_size[L1I];
	cpu_infop->l1_dcache_size = ci->cache_size[L1D];
	if (ci->cache_size[L2U] > 0) {
		cpu_infop->l2_settings = 1;
		cpu_infop->l2_cache_size = ci->cache_size[L2U];
	} else {
		cpu_infop->l2_settings = 0;
		cpu_infop->l2_cache_size = 0xFFFFFFFF;
	}
	if (ci->cache_size[L3U] > 0) {
		cpu_infop->l3_settings = 1;
		cpu_infop->l3_cache_size = ci->cache_size[L3U];
	} else {
		cpu_infop->l3_settings = 0;
		cpu_infop->l3_cache_size = 0xFFFFFFFF;
	}
}

void
ml_cpu_get_info(ml_cpu_info_t *ml_cpu_info)
{
	ml_cpu_get_info_type(ml_cpu_info, CLUSTER_TYPE_SMP);
}

/* シグナルを配るとき (sendsig) に、浮動小数点の状態を有効と印す (元の machine_routines.c と同じ) */
extern void fp_setvalid(boolean_t value);
void
ml_fp_setvalid(boolean_t value)
{
	fp_setvalid(value);
}

/* task_generate_corpse などが前もって浮動小数点の保存領域を取る (元の machine_routines.c と同じ) */
extern void fpnoextflt(void);
void
ml_fp_save_area_prealloc(void)
{
	fpnoextflt();
}

/*
 * --- kext に書き出す (config/Unsupported*.exports) のに要るもの。x86 の machine_routines.c と同じ中身 ---
 * KPI の symbol set (tools/wsl/mkkexts.py) を作る kextsymboltool は、書き出しの一覧の記号がカーネルに無いと止まる
 */

#include <kern/policy_internal.h>

/*
 * io_map の前後。kmem の前 (起動の画面の initialize_screen は PE_create_console から、kernel_map の無い時に呼ばれる) の
 * io_map は、virtual_avail (image の後) から pmap_map_bd で置く。本物の x86 ではそこのページの表を vstart の
 * Idle_PTs_init が作っておくが、arch 層は根の表しか作らないので「Invalid kernel address」で panic していた。
 * - 先にページの表を足す (pmap_pre_expand。pmap_steal_memory と同じ置き場から取る)
 * - pmap_map_bd は前の訳が無いと TLB を消さない (= ydk_pmap_sync が呼ばれない) ので、ホストのビューに写す
 * kmem の後の io_map は pmap_map → pmap_enter なので、そのまま写る
 */
extern vm_offset_t virtual_avail;
extern void ydk_pmap_sync(pmap_t pmap, vm_map_offset_t start, vm_map_offset_t end);
static vm_offset_t
ydk_io_map(vm_offset_t phys_addr, vm_size_t size, unsigned int flags, bool unmappable)
{
	if (startup_phase >= STARTUP_SUB_KMEM) {
		return io_map(phys_addr, size, flags, VM_PROT_DEFAULT, unmappable);
	}
	vm_offset_t start = virtual_avail;
	vm_size_t len = round_page(size + (phys_addr & PAGE_MASK));
	for (vm_offset_t va = start; va < start + len; va += PAGE_SIZE) {
		pmap_pre_expand(kernel_pmap, va);
	}
	vm_offset_t r = io_map(phys_addr, size, flags, VM_PROT_DEFAULT, unmappable);
	ydk_pmap_sync(kernel_pmap, start, start + len);
	return r;
}

vm_offset_t
ml_io_map(vm_offset_t phys_addr, vm_size_t size)
{
	return ydk_io_map(phys_addr, size, VM_WIMG_IO, false);
}

vm_offset_t
ml_io_map_wcomb(vm_offset_t phys_addr, vm_size_t size)
{
	return ydk_io_map(phys_addr, size, VM_WIMG_WCOMB, false);
}

/* 起動の画面 (initialize_screen) が framebuffer を置くのに使う */
vm_offset_t
ml_io_map_unmappable(vm_offset_t phys_addr, vm_size_t size, unsigned int flags)
{
	return ydk_io_map(phys_addr, size, flags, true);
}

void
ml_thread_policy(thread_t thread, __unused unsigned policy_id, unsigned policy_info)
{
	if (policy_info & MACHINE_NETWORK_WORKLOOP) {
		thread_precedence_policy_data_t info;
		info.importance = 1;
		(void)thread_policy_set_internal(thread, THREAD_PRECEDENCE_POLICY, (thread_policy_t)&info,
		    THREAD_PRECEDENCE_POLICY_COUNT);
	}
}

uint64_t
ml_cpu_int_event_time(void)
{
	return current_cpu_datap()->cpu_int_event_time;
}

/* CPU の登録 (ml_processor_register) と眠っている CPU を起こすこと (machine_signal_idle) は mp_ydk.c */
