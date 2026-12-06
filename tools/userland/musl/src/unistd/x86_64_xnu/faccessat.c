/* SPDX-License-Identifier: MIT */
/* yadokari-xnu: Darwin の faccessat (AT_ の値は include/fcntl.h を Darwin に直してある) */
#include <unistd.h>
#include <fcntl.h>
#include "syscall.h"

int faccessat(int fd, const char *filename, int amode, int flag)
{
	return syscall(SYS_faccessat, fd, filename, amode, flag);
}
