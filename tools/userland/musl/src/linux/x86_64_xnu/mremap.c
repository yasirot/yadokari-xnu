/* SPDX-License-Identifier: MIT */
/* yadokari-xnu: Darwin に mremap は無い。いつも失敗する (malloc の realloc は新しく取って写す) */
#define _GNU_SOURCE
#include <sys/mman.h>
#include <errno.h>
#include "syscall.h"

void *__mremap(void *old_addr, size_t old_len, size_t new_len, int flags, ...)
{
	(void)old_addr; (void)old_len; (void)new_len; (void)flags;
	errno = ENOMEM;
	return MAP_FAILED;
}

weak_alias(__mremap, mremap);
