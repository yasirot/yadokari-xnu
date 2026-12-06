/* SPDX-License-Identifier: MIT */
/* yadokari-xnu: Darwin には exit_group が無い。exit (1) で終わる */
#include <stdlib.h>
#include "syscall.h"

_Noreturn void _Exit(int ec)
{
	for (;;)
		__syscall(SYS_exit, ec);
}
