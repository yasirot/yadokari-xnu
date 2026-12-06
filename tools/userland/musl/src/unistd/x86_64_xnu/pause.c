/* SPDX-License-Identifier: MIT */
/* yadokari-xnu: 今のマスクのまま sigsuspend で待つ */
#include <unistd.h>
#include <signal.h>
#include "syscall.h"

int pause(void)
{
	unsigned cur = 0;
	__syscall(SYS_sigprocmask, 1 /* SIG_BLOCK */, 0, &cur);
	return syscall_cp(SYS_sigsuspend, cur);
}
