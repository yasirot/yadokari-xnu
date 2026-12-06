/*
 * SPDX-License-Identifier: MIT
 * yadokari-xnu: Darwin の sigaction の syscall に渡す形 (bsd/sys/signal.h の struct __sigaction)。sa_tramp は
 * カーネルがシグナルを配るときに呼ぶ口 (src/signal/x86_64_xnu/sigtramp.s)。マスクは 32 ビット
 */
#include <features.h>

struct k_sigaction {
	void (*handler)(int);
	void (*tramp)(void);
	unsigned mask;
	int flags;
};

hidden void __ydk_sigtramp();
