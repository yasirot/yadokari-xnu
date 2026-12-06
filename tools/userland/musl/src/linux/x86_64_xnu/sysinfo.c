/* SPDX-License-Identifier: MIT */
/* yadokari-xnu: Darwin に sysinfo の syscall は無い。メモリの大きさは sysctl の hw.memsize から、ほかは 0 */
#include <sys/sysinfo.h>
#include <string.h>
#include "syscall.h"

int __lsysinfo(struct sysinfo *info)
{
	memset(info, 0, sizeof *info);
	int mib[2] = { 6, 24 }; /* CTL_HW, HW_MEMSIZE */
	unsigned long long mem = 0;
	size_t len = sizeof mem;
	__syscall(SYS_sysctl, mib, 2, &mem, &len, 0, 0);
	info->totalram = mem;
	info->freeram = mem / 2;
	info->mem_unit = 1;
	info->procs = 1;
	return 0;
}

weak_alias(__lsysinfo, sysinfo);
