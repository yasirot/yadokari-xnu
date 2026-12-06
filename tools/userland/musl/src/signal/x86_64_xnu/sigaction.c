/*
 * SPDX-License-Identifier: MIT
 * yadokari-xnu: sigaction を Darwin の sigaction(sig, struct __sigaction *nsa, struct sigaction *osa) にする。
 * カーネルはシグナルを配るとき、ハンドラではなく sa_tramp (__ydk_sigtramp) を呼ぶ。マスクは 32 ビット
 * (シグナルの番号 1〜31)。musl の sigset_t の先頭の 32 ビットと同じ並び
 */
#include <signal.h>
#include <errno.h>
#include <string.h>
#include "syscall.h"
#include "pthread_impl.h"
#include "libc.h"
#include "lock.h"
#include "ksigaction.h"

static unsigned long handler_set[_NSIG/(8*sizeof(long))];

void __get_handler_set(sigset_t *set)
{
	memcpy(set, handler_set, sizeof handler_set);
}

volatile int __eintr_valid_flag;

/* Darwin の osa (struct sigaction: ハンドラ、マスク、フラグ) */
struct darwin_osa {
	void (*handler)(int);
	unsigned mask;
	int flags;
};

int __libc_sigaction(int sig, const struct sigaction *restrict sa, struct sigaction *restrict old)
{
	struct k_sigaction ksa;
	struct darwin_osa kold;
	if (sa) {
		if ((uintptr_t)sa->sa_handler > 1UL) {
			a_or_l(handler_set+(sig-1)/(8*sizeof(long)), 1UL<<(sig-1)%(8*sizeof(long)));
			if (!(sa->sa_flags & SA_RESTART))
				a_store(&__eintr_valid_flag, 1);
		}
		ksa.handler = sa->sa_handler;
		ksa.tramp = __ydk_sigtramp;
		ksa.mask = (unsigned)sa->sa_mask.__bits[0];
		ksa.flags = sa->sa_flags & 0x7f;
	}
	int r = __syscall(SYS_sigaction, sig, sa ? &ksa : 0, old ? &kold : 0);
	if (old && !r) {
		memset(old, 0, sizeof *old);
		old->sa_handler = kold.handler;
		old->sa_flags = kold.flags;
		old->sa_mask.__bits[0] = kold.mask;
	}
	return __syscall_ret(r);
}

int __sigaction(int sig, const struct sigaction *restrict sa, struct sigaction *restrict old)
{
	if (sig < 1 || sig > 31) {
		errno = EINVAL;
		return -1;
	}
	return __libc_sigaction(sig, sa, old);
}

weak_alias(__sigaction, sigaction);
