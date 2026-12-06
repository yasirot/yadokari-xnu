/* SPDX-License-Identifier: MIT */
/* yadokari-xnu: getrlimit.c と同じく、番号と無限を Darwin の値にする */
#include <sys/resource.h>
#include <errno.h>
#include "syscall.h"

hidden int __ydk_rlimit_res(int r);

int setrlimit(int resource, const struct rlimit *rlim)
{
	int d = __ydk_rlimit_res(resource);
	if (d < 0)
		return __syscall_ret(-EINVAL);
	struct rlimit l = *rlim;
	if (l.rlim_cur == RLIM_INFINITY) l.rlim_cur = 0x7fffffffffffffffULL;
	if (l.rlim_max == RLIM_INFINITY) l.rlim_max = 0x7fffffffffffffffULL;
	return __syscall_ret(__syscall(SYS_setrlimit, d, &l));
}
