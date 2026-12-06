/*
 * SPDX-License-Identifier: MIT
 * yadokari-xnu: Darwin のカーネルがシグナルを配るときに呼ぶ口 (sa_tramp)。bsd/dev/i386/unix_signal.c の sendsig:
 * rdi = ハンドラ、esi = infostyle、edx = シグナルの番号、rcx = siginfo、r8 = ucontext、r9 = sigreturn の印。
 * ハンドラを (sig, siginfo, ucontext) で呼び、sigreturn(ucontext, infostyle, 印) で元の所に戻る。r12〜r14 は
 * 戻らないので壊してよい (sigreturn がすべてのレジスタを ucontext から戻す)。siginfo は Darwin の形
 */
.text
.globl ___ydk_sigtramp
.private_extern ___ydk_sigtramp
___ydk_sigtramp:
	mov %rdi, %rax
	mov %esi, %r12d
	mov %r8, %r13
	mov %r9, %r14
	mov %edx, %edi
	mov %rcx, %rsi
	mov %r8, %rdx
	and $-16, %rsp
	call *%rax
	mov %r13, %rdi
	mov %r12d, %esi
	mov %r14, %rdx
	mov $0x20000b8, %eax
	syscall
	hlt
