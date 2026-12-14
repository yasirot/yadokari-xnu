/*
 * SPDX-License-Identifier: MIT
 *
 * yadokari-xnu の arch 層: 使う vCPU の数を、走れるスレッドの数に合わせて変える (起動の引数 ydk_vpark=最少の数。0 か無しで
 * 切る。todo の simcpu、12-13)。
 *
 * vCPU は Windows のスレッド 1 本で、idle の vCPU は只ではない: XNU のスケジューラーが起きたスレッドを idle の CPU に回すと、
 * ホストのイベントでその vCPU を起こし、用が済むとその vCPU は眠る前に空回りする。本物の機械では idle の CPU は HLT で
 * 只なので、XNU は軽い仕事も空いている CPU に散らす。ここではそれが CPU を食うだけで速くならない: ping-pong 1 組の 1 往復は
 * vCPU 1 個で 27 µs、12 個で 56 µs (壁時計は同じ)。iOS シミュレーターの起動は vCPU 12 個で 37.6 秒、PC の平均 84%、6 個で
 * 25.1 秒、69% (exp/stage3/cpuload-run.ps1、simcpu-run.ps1)。ゲストのユーザーのコードは ydkproc のスレッドで走り、vCPU を
 * 使うのはカーネルの仕事だけなので、たいてい少ない vCPU で足りる。
 *
 * 形: カーネルのスレッド 1 本が ydk_vpark_ms (既定 4) ごとに、走れるスレッドの数 (sched_run_buckets[TH_BUCKET_RUN]。走って
 * いるものを含み、idle のスレッドは含まない) を読み、勧める vCPU を番号の小さい方から「数 + ydk_vpark_spare (既定 1)」個に
 * する (ydk_vpark 以上、ydk_vpark_max 以下。既定は全部)。増やすのはすぐ、減らすのは ydk_vpark_hold (既定 25) 回続けて少ない
 * 時に 1 つずつ。勧める CPU の集まりは XNU の CLPC と同じ道で変える (パッチ 0045 の ydk_sched_set_recommended_cores。勧めて
 * いない CPU には、そこに縛られたスレッドのほかは回らない)。
 */
#include <stdint.h>
#include <stdbool.h>
#include <kern/assert.h>
#include <kern/kern_types.h>
#include <kern/sched.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <kern/clock.h>
#include <kern/startup.h>
#include <kern/processor.h>
#include <pexpert/pexpert.h>
#include <ydk_xnu/host.h>

extern const struct ydk_host_ops *ydk_host;
extern void ydk_sched_set_recommended_cores(uint64_t recommended_cores); /* パッチ 0045 */
extern kern_return_t kernel_thread_start(thread_continue_t fn, void *arg, thread_t *new_thread);
extern int printf(const char *fmt, ...);

static uint32_t vp_min, vp_max, vp_ms = 4, vp_spare = 1, vp_hold = 25;
static volatile int vp_on;

/*
 * idle_ydk.c から: この CPU は休む (勧めていない) か。休む CPU は、ydkproc から届いたトラップを受け取りに行かず (upoll しない)、
 * ホストの idle_park で眠る (mailbox を見張らず、全部の CPU に共通の起こしでも起きない)。勧めの外の CPU も受け取りを取り合うと、
 * スケジューラーの勧めを狭めても vCPU 12 個の費用が残った (vpark だけの 221317 は 34.8 秒、577 コア秒。vCPU 6 個に決めた
 * 215704 は 25.1 秒、349 コア秒)。CPU 0 はいつも勧める (マスクは番号の小さい方から) ので、受け取る CPU は必ず残る
 */
bool ydk_vpark_parked(void);
bool
ydk_vpark_parked(void)
{
	return vp_on && ydk_host->idle_park != NULL && !current_processor()->is_recommended;
}
static uint32_t vp_ncpu;
static int vp_chan;

/* 調べるため: 勧めた数ごとの回数 (見回りの回数で数える) と、変えた回数 */
static uint64_t vp_hist[YDK_MAX_CPUS + 1], vp_changes, vp_samples;

static void
vp_set(uint32_t n)
{
	uint64_t mask = n >= 64 ? ~0ull : ((1ull << n) - 1);
	ydk_sched_set_recommended_cores(mask);
	vp_changes++;
}

static void
vp_thread(__unused void *arg, __unused wait_result_t wr)
{
	uint32_t cur = vp_max, low = 0;
	uint64_t last_log = mach_absolute_time(), log_every;
	nanoseconds_to_absolutetime(60ull * NSEC_PER_SEC, &log_every);
	vp_set(cur);
	for (;;) {
		assert_wait_timeout((event_t)&vp_chan, THREAD_UNINT, vp_ms, 1000 * NSEC_PER_USEC);
		thread_block(THREAD_CONTINUE_NULL);
		/* 自分 (この見回りのスレッド) も走っているので 1 引く */
		uint32_t run = os_atomic_load(&sched_run_buckets[TH_BUCKET_RUN], relaxed);
		run = run > 0 ? run - 1 : 0;
		uint32_t want = run + vp_spare;
		want = want < vp_min ? vp_min : want > vp_max ? vp_max : want;
		if (want > cur) {
			cur = want;
			low = 0;
			vp_set(cur);
		} else if (want < cur) {
			if (++low >= vp_hold) {
				cur--;
				low = 0;
				vp_set(cur);
			}
		} else {
			low = 0;
		}
		vp_hist[cur]++;
		vp_samples++;
		uint64_t now = mach_absolute_time();
		if (now - last_log >= log_every) {
			last_log = now;
			char b[256];
			int k = 0;
			for (uint32_t i = 1; i <= vp_ncpu && k < (int)sizeof(b) - 16; i++) {
				if (vp_hist[i]) {
					k += snprintf(b + k, sizeof(b) - (size_t)k, " %u:%llu%%", i, vp_hist[i] * 100 / (vp_samples ? vp_samples : 1));
				}
			}
			printf("ydk: vpark: 勧めた vCPU の数の割合 (見回り %llu 回、変えた %llu 回):%s\n", vp_samples, vp_changes, b);
		}
	}
}

static void
ydk_vpark_start(void)
{
	uint32_t v = 0;
	if (!PE_parse_boot_argn("ydk_vpark", &v, sizeof(v)) || v == 0) {
		return;
	}
	vp_ncpu = ydk_host->ncpus;
	if (vp_ncpu < 2) {
		return;
	}
	vp_min = v > vp_ncpu ? vp_ncpu : v;
	vp_max = vp_ncpu;
	uint32_t x;
	if (PE_parse_boot_argn("ydk_vpark_max", &x, sizeof(x)) && x >= vp_min && x <= vp_ncpu) {
		vp_max = x;
	}
	if (PE_parse_boot_argn("ydk_vpark_ms", &x, sizeof(x)) && x > 0) {
		vp_ms = x;
	}
	if (PE_parse_boot_argn("ydk_vpark_spare", &x, sizeof(x))) {
		vp_spare = x;
	}
	if (PE_parse_boot_argn("ydk_vpark_hold", &x, sizeof(x)) && x > 0) {
		vp_hold = x;
	}
	thread_t th;
	if (kernel_thread_start(vp_thread, NULL, &th) == KERN_SUCCESS) {
		thread_deallocate(th);
		vp_on = 1;
		printf("ydk: vpark: 使う vCPU を %u〜%u 個で変える (%u ms ごと、走れる数 + %u、減らすのは %u 回続けて少ない時)\n", vp_min,
		    vp_max, vp_ms, vp_spare, vp_hold);
	}
}
/* mp_ydk.c の ydk_smp_boot (LOCKDOWN の頭) が全部の CPU を起こした後 */
STARTUP(LOCKDOWN, STARTUP_RANK_LAST, ydk_vpark_start);
