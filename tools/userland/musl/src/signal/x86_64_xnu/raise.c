/* SPDX-License-Identifier: MIT */
/* yadokari-xnu: スレッドは 1 本なので、自分のプロセスに送る */
#include <signal.h>
#include "syscall.h"

int raise(int sig)
{
	return syscall(SYS_kill, __syscall(SYS_getpid), sig, 1);
}
