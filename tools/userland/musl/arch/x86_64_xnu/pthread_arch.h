/*
 * SPDX-License-Identifier: MIT
 * yadokari-xnu: スレッドの印 (thread pointer)。x86_64 の musl は %fs:0 を読むが、ydkproc は Windows のプロセスで
 * %fs / %gs を自由に使えない (%gs は Windows の TEB)。いまは 1 本のスレッドだけなので、大域の変数に置く
 * (src/thread/x86_64_xnu/__set_thread_area.c が書く)
 */
extern hidden uintptr_t __ydk_tp;

static inline uintptr_t __get_tp()
{
	return __ydk_tp;
}

#define MC_PC gregs[REG_RIP]
