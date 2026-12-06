/* SPDX-License-Identifier: MIT */
/* yadokari-xnu: Darwin には getcwd の syscall が無い。"." を開いて fcntl(F_GETPATH) で道を得る */
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <string.h>
#include <stdlib.h>
#include "syscall.h"

char *getcwd(char *buf, size_t size)
{
	char tmp[1024];
	long fd = __syscall(SYS_open, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC, 0);
	if (fd < 0) {
		errno = -fd;
		return 0;
	}
	long r = __syscall(SYS_fcntl, fd, F_GETPATH, tmp);
	__syscall(SYS_close, fd);
	if (r < 0) {
		errno = -r;
		return 0;
	}
	size_t len = strlen(tmp) + 1;
	if (!buf) {
		if (size && size < len) {
			errno = ERANGE;
			return 0;
		}
		return strdup(tmp);
	}
	if (len > size) {
		errno = ERANGE;
		return 0;
	}
	memcpy(buf, tmp, len);
	return buf;
}
