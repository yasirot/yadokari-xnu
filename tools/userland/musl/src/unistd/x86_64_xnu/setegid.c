/* SPDX-License-Identifier: MIT */
/* yadokari-xnu: Darwin には setegid の syscall がある (setresgid は無い) */
#include <unistd.h>
#include "syscall.h"

int setegid(gid_t egid)
{
	return syscall(SYS_setegid, egid);
}
