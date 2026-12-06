/*
 * SPDX-License-Identifier: MIT
 * yadokari-xnu: musl の __libc_start_main を Darwin の静的な Mach-O にした。
 * - envp の後ろは ELF の auxv ではなく apple の文字列 (と NULL)。auxv は読まない (ページの大きさは 4KB)
 * - .init_array (ELF の __init_array_start / end) は無い (Mach-O の __mod_init_func は使わない)
 */
#include <poll.h>
#include <fcntl.h>
#include <signal.h>
#include <unistd.h>
#include "syscall.h"
#include "atomic.h"
#include "libc.h"

static void dummy1(void *p) {}
weak_alias(dummy1, __init_ssp);

#define AUX_CNT 38

__attribute__((__noinline__))
void __init_libc(char **envp, char *pn)
{
	static size_t aux[AUX_CNT];
	size_t i;
	__environ = envp;
	libc.auxv = aux;
	libc.page_size = 4096;
	if (!pn) pn = "";
	__progname = __progname_full = pn;
	for (i=0; pn[i]; i++) if (pn[i]=='/') __progname = pn+i+1;
	__init_tls(aux);
	__init_ssp((void *)0);
}

static void libc_start_init(void)
{
}

weak_alias(libc_start_init, __libc_start_init);

typedef int lsm2_fn(int (*)(int,char **,char **), int, char **);
static lsm2_fn libc_start_main_stage2;

int __libc_start_main(int (*main)(int,char **,char **), int argc, char **argv,
	void (*init_dummy)(), void(*fini_dummy)(), void(*ldso_dummy)())
{
	char **envp = argv+argc+1;
	__init_libc(envp, argv[0]);
	lsm2_fn *stage2 = libc_start_main_stage2;
	__asm__ ( "" : "+r"(stage2) : : "memory" );
	return stage2(main, argc, argv);
}

static int libc_start_main_stage2(int (*main)(int,char **,char **), int argc, char **argv)
{
	char **envp = argv+argc+1;
	__libc_start_init();
	exit(main(argc, argv, envp));
	return 0;
}
