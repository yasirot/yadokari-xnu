/* Copyright 2011-2012 Nicholas J. Kain, licensed under standard MIT license */
/* yadokari-xnu: Mach-O の記号の名前 (前に _) にした */
.text
.globl ___setjmp
.globl __setjmp
.globl _setjmp
___setjmp:
__setjmp:
_setjmp:
	mov %rbx,(%rdi)
	mov %rbp,8(%rdi)
	mov %r12,16(%rdi)
	mov %r13,24(%rdi)
	mov %r14,32(%rdi)
	mov %r15,40(%rdi)
	lea 8(%rsp),%rdx
	mov %rdx,48(%rdi)
	mov (%rsp),%rdx
	mov %rdx,56(%rdi)
	xor %eax,%eax
	ret
