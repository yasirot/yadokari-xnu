/*
 * SPDX-License-Identifier: MIT
 *
 * yadokari-xnu の arch 層: osfmk/i386/rtclock_native.c の代わり (タイマーの割り込みを出す仕組み)。
 *
 * x86 の版はローカル APIC のタイマー (または TSC deadline) に次の時刻を書き、APIC が割り込みを起こす。ここには APIC が
 * 無いので、次の時刻 (ナノ秒、rtclock の時計) を CPU ごとに覚えるだけにする。時刻が来たら timer の割り込みの処理
 * (rtclock_intr → timer_intr) を呼ぶのは、ホストのスレッドとイベントで作る (internal/design/x1-plan.md の X1d の 4)。
 * 時間の換算 (rtclock.c) と、タイマーの待ち行列 (timer_call、etimer) は XNU のものをそのまま使う。
 */
#include <stdint.h>
#include <i386/cpu_number.h>
#include <i386/mp.h>
#include <i386/rtclock_protos.h>
#include <kern/clock.h>

/* 元は rtclock_native.c の中の変数 */
static uint64_t rtc_decrementer_min, rtc_decrementer_max;

/* CPU ごとの次の時刻 (ナノ秒)。0 は「無し」 */
uint64_t ydk_timer_deadline[MAX_CPUS];

static void
ydk_rtc_config(void)
{
}

static uint64_t
ydk_rtc_set(uint64_t deadline, uint64_t now)
{
	uint64_t set = 0;
	if (deadline > 0) {
		uint64_t delta = deadline > now ? deadline - now : 0;
		if (delta < rtc_decrementer_min) {
			delta = rtc_decrementer_min;
		}
		if (delta > rtc_decrementer_max) {
			delta = rtc_decrementer_max;
		}
		set = now + delta;
	}
	ydk_timer_deadline[cpu_number()] = set;
	return set;
}

rtc_timer_t rtc_timer_lapic = { .rtc_config = ydk_rtc_config, .rtc_set = ydk_rtc_set };
rtc_timer_t rtc_timer_tsc_deadline = { .rtc_config = ydk_rtc_config, .rtc_set = ydk_rtc_set };
rtc_timer_t *rtc_timer = &rtc_timer_tsc_deadline;

void rtc_timer_init(void);
void
rtc_timer_init(void)
{
	/* TSC deadline と同じ範囲 (1µs から上限なし) */
	rtc_decrementer_min = 1 * NSEC_PER_USEC;
	rtc_decrementer_max = UINT64_MAX;
}

/*
 * patches/xnu/0005 から (IOPlatformExpert::getUTCTimeOfDay): RTC のドライバー (kext) が無いので、時刻はホストから。
 * clock_initialize_calendar が起動のときに読む
 */
#include <ydk_xnu/host.h>
extern const struct ydk_host_ops *ydk_host;
void ydk_utc_time(clock_sec_t *secs, clock_nsec_t *nsecs);
void
ydk_utc_time(clock_sec_t *secs, clock_nsec_t *nsecs)
{
	uint64_t s = 0;
	uint32_t ns = 0;
	ydk_host->utc_time(&s, &ns);
	*secs = (clock_sec_t)s;
	*nsecs = (clock_nsec_t)ns;
}
