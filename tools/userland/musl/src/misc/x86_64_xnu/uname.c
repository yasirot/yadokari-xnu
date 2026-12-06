/* SPDX-License-Identifier: MIT */
/*
 * yadokari-xnu: Darwin には uname の syscall が無い。sysctl の kern.ostype などから作る。Darwin の sysctl は
 * バッファが足りないと何も写さないので、大きなバッファで受けてから切り詰める
 */
#include <sys/utsname.h>
#include <string.h>
#include "syscall.h"

static void get(int a, int b, char *buf, size_t len)
{
	char tmp[512];
	int mib[2] = { a, b };
	size_t l = sizeof tmp - 1;
	if (__syscall(SYS_sysctl, mib, 2, tmp, &l, 0, 0) < 0)
		l = 0;
	tmp[l < sizeof tmp ? l : sizeof tmp - 1] = 0;
	strncpy(buf, tmp, len - 1);
	buf[len - 1] = 0;
}

int uname(struct utsname *uts)
{
	memset(uts, 0, sizeof *uts);
	get(1, 1, uts->sysname, sizeof uts->sysname);     /* CTL_KERN, KERN_OSTYPE */
	get(1, 10, uts->nodename, sizeof uts->nodename);  /* KERN_HOSTNAME */
	get(1, 2, uts->release, sizeof uts->release);     /* KERN_OSRELEASE */
	get(1, 4, uts->version, sizeof uts->version);     /* KERN_VERSION */
	get(6, 1, uts->machine, sizeof uts->machine);     /* CTL_HW, HW_MACHINE */
	return 0;
}
