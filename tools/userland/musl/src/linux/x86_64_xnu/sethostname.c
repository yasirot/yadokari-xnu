/* SPDX-License-Identifier: MIT */
/* yadokari-xnu: Darwin には sethostname の syscall が無い。sysctl の kern.hostname に書く */
#define _GNU_SOURCE
#include <unistd.h>
#include "syscall.h"

int sethostname(const char *name, size_t len)
{
	int mib[2] = { 1, 10 }; /* CTL_KERN, KERN_HOSTNAME */
	return syscall(SYS_sysctl, mib, 2, 0, 0, name, len);
}
