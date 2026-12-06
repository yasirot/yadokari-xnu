/* SPDX-License-Identifier: MIT */
/* yadokari-xnu: Darwin には nanosleep の syscall が無い。select の時間切れで待つ */
#include <time.h>
#include <errno.h>
#include <sys/time.h>
#include "syscall.h"

int __clock_gettime(clockid_t, struct timespec *);

int __clock_nanosleep(clockid_t clk, int flags, const struct timespec *req, struct timespec *rem)
{
	struct timespec rel = *req;
	if (flags & TIMER_ABSTIME) {
		struct timespec now;
		__clock_gettime(clk, &now);
		rel.tv_sec = req->tv_sec - now.tv_sec;
		rel.tv_nsec = req->tv_nsec - now.tv_nsec;
		if (rel.tv_nsec < 0) {
			rel.tv_nsec += 1000000000L;
			rel.tv_sec--;
		}
		if (rel.tv_sec < 0)
			return 0;
	}
	struct timeval tv = { .tv_sec = rel.tv_sec, .tv_usec = (rel.tv_nsec + 999) / 1000 };
	long r = __syscall_cp(SYS_select, 0, 0, 0, 0, &tv);
	if (r == -EINTR && rem) {
		rem->tv_sec = 0;
		rem->tv_nsec = 0;
	}
	return r < 0 ? -r : 0;
}

weak_alias(__clock_nanosleep, clock_nanosleep);
