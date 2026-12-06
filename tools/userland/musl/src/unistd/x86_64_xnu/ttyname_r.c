/* SPDX-License-Identifier: MIT */
/* yadokari-xnu: /proc が無い。Darwin の fcntl の F_GETPATH で端末のパスを得る */
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include "syscall.h"

int ttyname_r(int fd, char *name, size_t size)
{
	char buf[1024];
	if (!isatty(fd))
		return errno;
	long r = __syscall(SYS_fcntl, fd, F_GETPATH, buf);
	if (r < 0)
		return (int)-r;
	size_t l = strnlen(buf, sizeof buf - 1);
	if (l >= size)
		return ERANGE;
	memcpy(name, buf, l);
	name[l] = 0;
	return 0;
}
