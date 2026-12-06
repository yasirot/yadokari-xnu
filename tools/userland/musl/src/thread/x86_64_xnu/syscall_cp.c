/* SPDX-License-Identifier: MIT */
/* yadokari-xnu: 取り消しのできる syscall (pthread_cancel)。スレッドは 1 本なので、ふつうの syscall にする */
#include "syscall.h"

hidden long __syscall_cp_asm(volatile void *cancel, syscall_arg_t nr, syscall_arg_t u, syscall_arg_t v,
                             syscall_arg_t w, syscall_arg_t x, syscall_arg_t y, syscall_arg_t z)
{
	(void)cancel;
	return __syscall6(nr, u, v, w, x, y, z);
}
