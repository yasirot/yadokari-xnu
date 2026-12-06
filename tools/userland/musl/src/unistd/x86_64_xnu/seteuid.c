/* SPDX-License-Identifier: MIT */
/* yadokari-xnu: Darwin には seteuid の syscall がある (setresuid は無い) */
#include <unistd.h>
#include "syscall.h"

int seteuid(uid_t euid)
{
	return syscall(SYS_seteuid, euid);
}
