/* SPDX-License-Identifier: MIT */
/* yadokari-xnu: Darwin に times の syscall は無い。getrusage から作り、戻り値は今の時刻 (時計の刻み = 100 Hz) */
#include <sys/times.h>
#include <sys/resource.h>
#include <sys/time.h>
#include "syscall.h"

#define TICK(tv) ((clock_t)(tv).tv_sec * 100 + (int)(tv).tv_usec / 10000)

clock_t times(struct tms *tms)
{
	struct rusage ru, rc;
	if (tms) {
		__syscall(SYS_getrusage, RUSAGE_SELF, &ru);
		__syscall(SYS_getrusage, RUSAGE_CHILDREN, &rc);
		tms->tms_utime = TICK(ru.ru_utime);
		tms->tms_stime = TICK(ru.ru_stime);
		tms->tms_cutime = TICK(rc.ru_utime);
		tms->tms_cstime = TICK(rc.ru_stime);
	}
	struct timeval tv = { 0 };
	__syscall(SYS_gettimeofday, &tv, 0, 0);
	return TICK(tv);
}
