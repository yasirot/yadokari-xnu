/* SPDX-License-Identifier: MIT */
/* yadokari-xnu: Darwin の BSD の syscall に sched_yield は無い (Mach の swtch_pri)。1 本のスレッドでは何もしない */
#include <sched.h>

int sched_yield()
{
	return 0;
}
