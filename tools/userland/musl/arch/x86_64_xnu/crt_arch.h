/*
 * SPDX-License-Identifier: MIT
 * yadokari-xnu: 入口 (Mach-O、LC_UNIXTHREAD の静的なバイナリ)。XNU は rsp に argc、argv...、NULL、envp...、NULL、
 * apple...、NULL を積んで入る (Linux と同じく rsp が argc を指す)。Mach-O の記号は C の名前の前に _ が付く
 */
__asm__(
".text \n"
".globl _" START " \n"
"_" START ": \n"
"	xor %rbp,%rbp \n"
"	mov %rsp,%rdi \n"
"	xor %esi,%esi \n"
"	andq $-16,%rsp \n"
"	call _" START "_c \n"
"	hlt \n"
);
