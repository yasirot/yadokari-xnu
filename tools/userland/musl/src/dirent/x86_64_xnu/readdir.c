/* SPDX-License-Identifier: MIT */
/* yadokari-xnu: Darwin の getdirentries64 (struct dirent は bits/dirent.h の Darwin の形) */
#include <dirent.h>
#include <errno.h>
#include <stddef.h>
#include "../__dirent.h"
#include "syscall.h"

typedef char dirstream_buf_alignment_check[1-2*(int)(
	offsetof(struct __dirstream, buf) % sizeof(long long))];

struct dirent *readdir(DIR *dir)
{
	struct dirent *de;
	if (dir->buf_pos >= dir->buf_end) {
		long long base = 0;
		long len = __syscall(SYS_getdirentries64, dir->fd, dir->buf, sizeof dir->buf, &base);
		if (len <= 0) {
			if (len < 0 && len != -ENOENT) errno = -len;
			return 0;
		}
		dir->buf_end = len;
		dir->buf_pos = 0;
	}
	de = (void *)(dir->buf + dir->buf_pos);
	dir->buf_pos += de->d_reclen;
	dir->tell = de->d_seekoff;
	return de;
}
