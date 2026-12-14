/*
 * SPDX-License-Identifier: MIT
 *
 * yadokari-xnu の arch 層: CPU の停止 (hlt) と、タイマーの割り込みを配ること (internal/design/x1-plan.md の X1d の 4)。
 *
 * x86 の machine_idle は割り込みを許して hlt し、ローカル APIC のタイマー (rtclock_ydk.c が覚えた次の時刻) か IPI で
 * 起きる。ここでは (パッチ 0005 の pal_hlt):
 * - 次の時刻まで、ホストの取り決めの idle_wait で待つ (ほかの CPU やホストの入出力が起こせる)
 * - 時刻が来ていたら、タイマーの割り込みを配る: x86 の割り込みの入口 (idt64.s) と同じく、割り込みの許可の印を落とし、
 *   プリエンプションと割り込みの深さを上げ、cpu_int_state に割り込まれた所の状態を置いて rtclock_intr を呼ぶ
 * 割り込みを許したとき (ml_set_interrupts_enabled(TRUE)) に時刻が来ていれば、そこでも配る (協調的な割り込み)。
 * ほかの CPU からの IPI (mp_ydk.c の保留の印) も同じ所で、cpu_signal_handler に配る。
 */
#include <stdint.h>
#include <string.h>
#include <i386/cpu_data.h>
#include <i386/cpu_number.h>
#include <i386/machine_routines.h>
#include <i386/mp.h>
#include <i386/seg.h>
#include <mach/i386/thread_status.h>
#include <kern/clock.h>
#include <ydk_xnu/host.h>

extern const struct ydk_host_ops *ydk_host;
extern uint64_t ydk_timer_deadline[MAX_CPUS];
/* x86 では mach_absolute_time の単位はナノ秒で、rtclock の時刻 (rtc_set の now) と同じ */
extern int rtclock_intr(x86_saved_state_t *tregs);
extern void ydk_dump_threads(const char *why);
extern int ydk_user_pending(void);
extern int ydk_user_before_halt(void);
extern bool ydk_vpark_parked(void); /* vpark_ydk.c */
extern void ydk_user_poll(void);
extern volatile int ydk_ipi_pending[MAX_CPUS]; /* mp_ydk.c */
extern int cpu_signal_handler(x86_saved_state_t *regs);
extern int ydk_input_pending(void); /* input_ydk.c */
extern void ydk_input_intr(void);
extern int ydk_net_pending(void); /* net_ydk.c */
extern void ydk_net_intr(void);
extern int ydk_gpu_pending(void); /* gpu_ydk.c */
extern void ydk_gpu_intr(void);
extern int ydk_dscfill_pending(void); /* dscfill_ydk.c */
extern void ydk_dscfill_intr(void);
extern int ydk_disk_pending(void); /* disk_ydk.c */
extern void ydk_disk_intr(void);

/* 配っている最中 (配る処理の中で割り込みを許し直しても、もう一度配らない) */
static bool ydk_in_timer_intr[MAX_CPUS];

/*
 * CPU ごとに、最後に割り込みを見に来た時の TSC。panic の時の CPU の表 (machine_routines.c) が「何秒前か」を出す。
 * IPI に応えない CPU が、割り込みを見る所を通っていないのか、通っても配っていないのかを分ける (todo の smphang)
 */
volatile uint64_t ydk_last_check_tsc[MAX_CPUS];

bool ydk_in_intr(int cpu);
bool
ydk_in_intr(int cpu)
{
	return ydk_in_timer_intr[cpu];
}

/* 時刻が来ていれば、タイマーの割り込みを配る。呼んだ所の割り込みの許可の印は保つ */
void ydk_timer_check(void);
void ydk_fault_sample(void); /* user_ydk.c: 長いフォルトの待ちの見本 (CPU 0 で 1 ms ごと) */
void
ydk_timer_check(void)
{
	int cpu = cpu_number();
	ydk_last_check_tsc[cpu] = __builtin_ia32_rdtsc();
	if (cpu == 0) {
		ydk_fault_sample();
	}
	/* 配っている最中なら何もしない (下の受け取りの判定は ydk_pollclaim=1 で数を取るので、取ってから戻らないよう先に見る) */
	if (ydk_in_timer_intr[cpu]) {
		return;
	}
	uint64_t dl = ydk_timer_deadline[cpu];
	bool timer_due = dl != 0 && mach_absolute_time() >= dl;
	/*
	 * ユーザーのプロセス (ydkproc) から届いたトラップも、同じ割り込みとして配る (user_ydk.c)。休む CPU (vpark_ydk.c。勧めて
	 * いない CPU) は受け取りに行かない
	 */
	bool user_due = !ydk_vpark_parked() && ydk_user_pending();
	bool ipi_due = ydk_ipi_pending[cpu] != 0;
	/* ホストのウィンドウの入力 (キーボードとマウス。input_ydk.c) も同じ割り込みとして配る */
	bool input_due = ydk_input_pending();
	/* ネットワークのフレーム (net_ydk.c) も */
	bool net_due = ydk_net_pending();
	/* GPU の割り込み (gpu_ydk.c) も */
	bool gpu_due = ydk_gpu_pending();
	/* 共有キャッシュの中身を読む頼み (dscfill_ydk.c) も */
	bool dsc_due = ydk_dscfill_pending();
	/* 非同期ディスク I/O の完了 (disk_ydk.c) も */
	bool disk_due = ydk_disk_pending();
	if (ydk_in_timer_intr[cpu] || (!timer_due && !user_due && !ipi_due && !input_due && !net_due && !gpu_due && !dsc_due && !disk_due)) {
		return;
	}
	ydk_in_timer_intr[cpu] = true;
	if (timer_due) {
		ydk_timer_deadline[cpu] = 0;
	}

	cpu_data_t *cdp = current_cpu_datap();
	x86_saved_state_t st;
	memset(&st, 0, sizeof(st));
	st.flavor = x86_SAVED_STATE64;
	st.ss_64.isf.cs = KERNEL64_CS;
	st.ss_64.isf.ss = KERNEL_DS;
	st.ss_64.isf.rip = (uint64_t)(uintptr_t)__builtin_return_address(0);

	boolean_t istate = ml_set_interrupts_enabled(FALSE);
	disable_preemption();
	cdp->cpu_interrupt_level++;
	void *old_state = cdp->cpu_int_state;
	cdp->cpu_int_state = &st;
	cdp->cpu_int_event_time = mach_absolute_time();

	if (ipi_due && __atomic_exchange_n(&ydk_ipi_pending[cpu], 0, __ATOMIC_SEQ_CST)) {
		cpu_signal_handler(&st);
	}
	if (timer_due) {
		rtclock_intr(&st);
	}
	if (user_due) {
		ydk_user_poll();
	}
	if (input_due) {
		ydk_input_intr();
	}
	if (net_due) {
		ydk_net_intr();
	}
	if (gpu_due) {
		ydk_gpu_intr();
	}
	if (dsc_due) {
		ydk_dscfill_intr();
	}
	if (disk_due) {
		ydk_disk_intr();
	}

	cdp->cpu_int_state = old_state;
	cdp->cpu_interrupt_level--;
	enable_preemption();
	ydk_in_timer_intr[cpu] = false;
	(void)ml_set_interrupts_enabled(istate);
}

/*
 * ホストの見張り (ydkd-xnu の watchdog_fire) が 1 を立てる: 起きたらスレッドの一覧を書き出す。どの CPU も止まる前に
 * 見るので、1 → 2 (書き出し中) を取れた CPU だけが書き、終わったら 0 に戻す (ホストは 0 になるまで待つ)
 */
__attribute__((visibility("default"), used))
volatile int32_t ydk_dump_request;

static void
ydk_dump_if_requested(void)
{
	int32_t want = 1;
	if (ydk_dump_request == 1 &&
	    __atomic_compare_exchange_n(&ydk_dump_request, &want, 2, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
		ydk_dump_threads("watchdog");
		__atomic_store_n(&ydk_dump_request, 0, __ATOMIC_RELEASE);
	}
}

/* pal_hlt (sti; hlt): 割り込みを許し、次のタイマーの時刻か起こされるまで待ち、来ていれば配る */
void ydk_cpu_halt(void);
void
ydk_cpu_halt(void)
{
	ydk_dump_if_requested();
	/* 休む CPU (vpark_ydk.c): トラップを見張らない待ち。IPI (勧めが戻った時やスレッドを回された時) と自分のタイマーでだけ起きる */
	bool parked = ydk_vpark_parked();
	/*
	 * syscall の速い経路で utake だけで受け取った後なら、眠らずに upoll を一度呼んで戻る (user_ydk.c の
	 * took_since_poll。ホストの idle_wait が比べる数をそろえる。起こしたスレッドがあれば、アイドルのループが走らせる)
	 */
	if (!parked && ydk_user_before_halt()) {
		ydk_timer_check();
		(void)ml_set_interrupts_enabled(TRUE);
		return;
	}
	int cpu = cpu_number();
	uint64_t dl = ydk_timer_deadline[cpu];
	uint64_t now = mach_absolute_time();
	if (ydk_ipi_pending[cpu]) {
		/* もう IPI が来ている (止まらずに配る) */
	} else if (dl == 0) {
		/*
		 * タイマーも無い: 起こされなければ永久に止まる。CPU が 1 つなら、最初の 1 回は、何を待っているかを書き出す
		 * (CPU が複数なら、仕事の無い CPU がタイマー無しで止まるのはふつう)
		 */
		static bool dumped;
		if (!dumped && ydk_host->ncpus == 1) {
			dumped = true;
			ydk_dump_threads("idle with no timer");
		}
		(parked ? ydk_host->idle_park : ydk_host->idle_wait)(UINT64_MAX);
	} else if (dl > now) {
		(parked ? ydk_host->idle_park : ydk_host->idle_wait)(dl - now);
	}
	ydk_dump_if_requested();
	ydk_timer_check();
	(void)ml_set_interrupts_enabled(TRUE);
}

void ydk_pal_sti(void);
void
ydk_pal_sti(void)
{
	(void)ml_set_interrupts_enabled(TRUE);
}

void ydk_pal_cli(void);
void
ydk_pal_cli(void)
{
	(void)ml_set_interrupts_enabled(FALSE);
}
