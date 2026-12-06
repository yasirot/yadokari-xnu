/* SPDX-License-Identifier: MIT */
/*
 * yadokari-xnu: ioctl をそのまま Darwin に渡す (Linux の time64 の変換の表は要らない)。Darwin の ioctl の番号は
 * 0x80000000 以上のものがあるので、符号を広げずに渡す
 */
#include <sys/ioctl.h>
#include <stdarg.h>
#include "syscall.h"

int ioctl(int fd, int req, ...)
{
	void *arg;
	va_list ap;
	va_start(ap, req);
	arg = va_arg(ap, void *);
	va_end(ap);
	return syscall(SYS_ioctl, fd, (unsigned long)(unsigned)req, arg);
}
