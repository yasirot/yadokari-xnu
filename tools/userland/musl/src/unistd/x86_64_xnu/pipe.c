/* SPDX-License-Identifier: MIT */
/* yadokari-xnu: Darwin の pipe は 2 つの fd を rax と rdx に返す */
#include <unistd.h>
#include "syscall.h"

int pipe(int fd[2])
{
	long rdx;
	long r = __ydk_syscall_rdx(SYS_pipe, 0, &rdx);
	if (r < 0)
		return __syscall_ret(r);
	fd[0] = r;
	fd[1] = rdx;
	return 0;
}
