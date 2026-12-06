/* SPDX-License-Identifier: MIT */
/* yadokari-xnu: Darwin の sigsuspend はマスクを値で受け取る (32 ビット) */
#include <signal.h>
#include "syscall.h"

int sigsuspend(const sigset_t *mask)
{
	return syscall_cp(SYS_sigsuspend, (unsigned)mask->__bits[0]);
}
