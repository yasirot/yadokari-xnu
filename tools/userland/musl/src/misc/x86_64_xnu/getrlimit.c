/* SPDX-License-Identifier: MIT */
/* yadokari-xnu: RLIMIT の番号 (musl は Linux の値) を Darwin の値にする。無限は Darwin では 2^63-1 */
#include <sys/resource.h>
#include <errno.h>
#include "syscall.h"

hidden int __ydk_rlimit_res(int r)
{
	switch (r) {
	case RLIMIT_CPU: return 0;
	case RLIMIT_FSIZE: return 1;
	case RLIMIT_DATA: return 2;
	case RLIMIT_STACK: return 3;
	case RLIMIT_CORE: return 4;
	case RLIMIT_RSS: return 5;
	case RLIMIT_AS: return 5;
	case RLIMIT_MEMLOCK: return 6;
	case RLIMIT_NPROC: return 7;
	case RLIMIT_NOFILE: return 8;
	default: return -1;
	}
}

#define DARWIN_INF 0x7fffffffffffffffULL

int getrlimit(int resource, struct rlimit *rlim)
{
	int d = __ydk_rlimit_res(resource);
	if (d < 0)
		return __syscall_ret(-EINVAL);
	int r = __syscall_ret(__syscall(SYS_getrlimit, d, rlim));
	if (!r) {
		if (rlim->rlim_cur >= DARWIN_INF) rlim->rlim_cur = RLIM_INFINITY;
		if (rlim->rlim_max >= DARWIN_INF) rlim->rlim_max = RLIM_INFINITY;
	}
	return r;
}
