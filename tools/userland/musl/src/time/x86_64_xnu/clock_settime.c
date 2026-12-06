/* SPDX-License-Identifier: MIT */
/* yadokari-xnu: Darwin に clock_settime の syscall は無い。settimeofday で */
#include <time.h>
#include <errno.h>
#include <sys/time.h>
#include "syscall.h"

int clock_settime(clockid_t clk, const struct timespec *ts)
{
	if (clk != CLOCK_REALTIME)
		return __syscall_ret(-EINVAL);
	struct timeval tv = { .tv_sec = ts->tv_sec, .tv_usec = ts->tv_nsec / 1000 };
	return syscall(SYS_settimeofday, &tv, 0);
}
