/*
 * SPDX-License-Identifier: MIT
 * yadokari-xnu: mmap の MAP_ のフラグを Darwin の値にする (musl の見出しは Linux の値: SHARED 1、PRIVATE 2、
 * FIXED 0x10、ANON 0x20。Darwin は ANON が 0x1000、NORESERVE 0x40)
 */
#include <unistd.h>
#include <sys/mman.h>
#include <errno.h>
#include <stdint.h>
#include "syscall.h"

static void dummy(void) { }
weak_alias(dummy, __vm_wait);

void *__mmap(void *start, size_t len, int prot, int flags, int fd, off_t off)
{
	int df = flags & (0x01 | 0x02 | 0x10);
	if (flags & 0x20)
		df |= 0x1000;
	if (flags & 0x4000)
		df |= 0x40;
	if (off & 4095) {
		errno = EINVAL;
		return MAP_FAILED;
	}
	if (len >= PTRDIFF_MAX) {
		errno = ENOMEM;
		return MAP_FAILED;
	}
	if (flags & MAP_FIXED)
		__vm_wait();
	long ret = __syscall(SYS_mmap, start, len, prot, df, (flags & 0x20) ? -1 : fd, off);
	return (void *)__syscall_ret(ret);
}

weak_alias(__mmap, mmap);
