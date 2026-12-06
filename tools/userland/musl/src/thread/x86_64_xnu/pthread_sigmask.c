/* SPDX-License-Identifier: MIT */
/* yadokari-xnu: Darwin の sigprocmask (how は 1 から、マスクは 32 ビット)。musl の SIG_BLOCK は 0 から */
#include <signal.h>
#include <errno.h>
#include <string.h>
#include "syscall.h"

int pthread_sigmask(int how, const sigset_t *restrict set, sigset_t *restrict old)
{
	unsigned nset = 0, oset = 0;
	if (set && (unsigned)how - SIG_BLOCK > 2U)
		return EINVAL;
	if (set)
		nset = (unsigned)set->__bits[0];
	int ret = -__syscall(SYS_sigprocmask, how + 1, set ? &nset : 0, old ? &oset : 0);
	if (!ret && old) {
		memset(old, 0, sizeof *old);
		old->__bits[0] = oset;
	}
	return ret;
}
