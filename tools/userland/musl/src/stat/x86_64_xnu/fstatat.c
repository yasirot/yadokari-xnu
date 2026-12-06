/* SPDX-License-Identifier: MIT */
/* yadokari-xnu: struct stat は Darwin の stat64 の形なので、fstatat64 / fstat64 の結果をそのまま使う */
#define _BSD_SOURCE
#include <sys/stat.h>
#include <fcntl.h>
#include <errno.h>
#include "syscall.h"

int __fstatat(int fd, const char *restrict path, struct stat *restrict st, int flag)
{
	long ret;
	if ((flag & AT_EMPTY_PATH) && fd >= 0 && !*path)
		ret = __syscall(SYS_fstat64, fd, st);
	else
		ret = __syscall(SYS_fstatat64, fd, path, st, flag & ~AT_EMPTY_PATH);
	return __syscall_ret(ret);
}

weak_alias(__fstatat, fstatat);
