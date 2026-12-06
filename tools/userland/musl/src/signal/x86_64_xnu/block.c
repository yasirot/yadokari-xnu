/* SPDX-License-Identifier: MIT */
/* yadokari-xnu: シグナルをまとめて止める・戻す (Darwin の sigprocmask。マスクは 32 ビット) */
#include <string.h>
#include "pthread_impl.h"
#include "syscall.h"

static const unsigned all_mask = 0xffffffffu;

static void save(void *set, unsigned o)
{
	if (set) {
		memset(set, 0, sizeof(sigset_t));
		((sigset_t *)set)->__bits[0] = o;
	}
}

void __block_all_sigs(void *set)
{
	unsigned o = 0;
	__syscall(SYS_sigprocmask, 1 /* SIG_BLOCK */, &all_mask, set ? &o : 0);
	save(set, o);
}

void __block_app_sigs(void *set)
{
	__block_all_sigs(set);
}

void __restore_sigs(void *set)
{
	unsigned m = (unsigned)((sigset_t *)set)->__bits[0];
	__syscall(SYS_sigprocmask, 3 /* SIG_SETMASK */, &m, 0);
}
