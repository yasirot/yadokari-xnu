/* SPDX-License-Identifier: MIT */
/* yadokari-xnu: すべてのスレッドで関数を呼ぶ (setuid などが使う)。スレッドは 1 本なので、そのまま呼ぶ */
#include "pthread_impl.h"

void __synccall(void (*func)(void *), void *ctx)
{
	func(ctx);
}
