/* SPDX-License-Identifier: MIT */
/*
 * yadokari-xnu: Darwin に utimensat の syscall は無い。utimes / futimes にする (マイクロ秒まで。UTIME_NOW と
 * UTIME_OMIT は「今」として扱う。fd が AT_FDCWD でないときの相対の道は扱わない)
 */
#include <sys/stat.h>
#include <sys/time.h>
#include <fcntl.h>
#include <errno.h>
#include "syscall.h"

int utimensat(int fd, const char *path, const struct timespec times[2], int flags)
{
	struct timeval tv[2], *tvp = 0;
	(void)flags;
	if (times && times[0].tv_nsec != UTIME_NOW && times[0].tv_nsec != UTIME_OMIT &&
	    times[1].tv_nsec != UTIME_NOW && times[1].tv_nsec != UTIME_OMIT) {
		for (int i = 0; i < 2; i++) {
			tv[i].tv_sec = times[i].tv_sec;
			tv[i].tv_usec = times[i].tv_nsec / 1000;
		}
		tvp = tv;
	}
	if (!path)
		return syscall(SYS_futimes, fd, tvp);
	if (fd != AT_FDCWD && path[0] != '/')
		return __syscall_ret(-ENOSYS);
	return syscall(SYS_utimes, path, tvp);
}
