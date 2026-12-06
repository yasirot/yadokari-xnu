/* SPDX-License-Identifier: MIT */
/*
 * yadokari-xnu: musl の exit から ELF の .fini_array を外した (Mach-O には __fini_array_start / end が無い)。
 * crt1.o が弱い参照で渡す _init / _fini も、ここで空の弱い定義を置く (Mach-O の静的なリンクでは、弱い未定義の
 * 記号を 0 にできない)
 */
#include <stdlib.h>
#include <stdint.h>
#include "libc.h"

static void dummy()
{
}

weak_alias(dummy, __funcs_on_exit);
weak_alias(dummy, __stdio_exit);

__attribute__((__weak__)) void _init(void)
{
}

__attribute__((__weak__)) void _fini(void)
{
}

static void libc_exit_fini(void)
{
	_fini();
}

weak_alias(libc_exit_fini, __libc_exit_fini);

_Noreturn void exit(int code)
{
	__funcs_on_exit();
	__libc_exit_fini();
	__stdio_exit();
	_Exit(code);
}
