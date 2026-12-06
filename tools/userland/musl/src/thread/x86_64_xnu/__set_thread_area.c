/* SPDX-License-Identifier: MIT */
/* yadokari-xnu: スレッドの印を大域の変数に置く (arch/x86_64_xnu/pthread_arch.h)。1 本のスレッドだけ */
#include <stdint.h>
#include "pthread_impl.h"

hidden uintptr_t __ydk_tp;

int __set_thread_area(void *p)
{
	__ydk_tp = (uintptr_t)p;
	return 0;
}
