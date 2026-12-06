/* SPDX-License-Identifier: MIT */
/* yadokari-xnu: Darwin に pipe2 は無い。pipe と fcntl で */
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include "syscall.h"

int pipe2(int fd[2], int flag)
{
	if (!flag)
		return pipe(fd);
	if (flag & ~(O_CLOEXEC | O_NONBLOCK))
		return __syscall_ret(-EINVAL);
	int ret = pipe(fd);
	if (ret)
		return ret;
	for (int i = 0; i < 2; i++) {
		if (flag & O_CLOEXEC)
			__syscall(SYS_fcntl, fd[i], F_SETFD, FD_CLOEXEC);
		if (flag & O_NONBLOCK)
			__syscall(SYS_fcntl, fd[i], F_SETFL, O_NONBLOCK);
	}
	return 0;
}
