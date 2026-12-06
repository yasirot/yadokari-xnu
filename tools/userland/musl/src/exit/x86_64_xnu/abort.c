/* SPDX-License-Identifier: MIT */
/* yadokari-xnu: SIGABRT を自分に送り、ハンドラが戻ったら既定の動作に戻してもう一度送る (Darwin の sigaction) */
#include <stdlib.h>
#include <signal.h>
#include <string.h>
#include "syscall.h"

_Noreturn void abort(void)
{
	raise(SIGABRT);
	struct sigaction sa;
	memset(&sa, 0, sizeof sa);
	sa.sa_handler = SIG_DFL;
	sigaction(SIGABRT, &sa, 0);
	unsigned m = 1u << (SIGABRT - 1);
	__syscall(SYS_sigprocmask, 2 /* SIG_UNBLOCK */, &m, 0);
	raise(SIGABRT);
	raise(SIGKILL);
	_Exit(127);
}
