/*
 * SPDX-License-Identifier: MIT
 * yadokari-xnu: Darwin には clock_gettime の syscall が無い (libc は commpage を読む)。gettimeofday の syscall に
 * する (CLOCK_MONOTONIC も同じ値)。Darwin の struct timeval の tv_usec は 32 ビットなので、0 で埋めてから渡す
 */
#include <time.h>
#include <errno.h>
#include <sys/time.h>
#include "syscall.h"

int __clock_gettime(clockid_t clk, struct timespec *ts)
{
	struct timeval tv = { 0 };
	(void)clk;
	long r = __syscall(SYS_gettimeofday, &tv, 0, 0);
	if (r < 0)
		return __syscall_ret(r);
	ts->tv_sec = tv.tv_sec;
	ts->tv_nsec = (int)tv.tv_usec * 1000L;
	return 0;
}

weak_alias(__clock_gettime, clock_gettime);
