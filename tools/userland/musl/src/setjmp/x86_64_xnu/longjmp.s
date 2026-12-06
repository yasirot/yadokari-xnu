/* Copyright 2011-2012 Nicholas J. Kain, licensed under standard MIT license */
/* yadokari-xnu: Mach-O の記号の名前 (前に _) にした */
.text
.globl __longjmp
.globl _longjmp
__longjmp:
_longjmp:
	xor %eax,%eax
	cmp $1,%esi
	adc %esi,%eax
	mov (%rdi),%rbx
	mov 8(%rdi),%rbp
	mov 16(%rdi),%r12
	mov 24(%rdi),%r13
	mov 32(%rdi),%r14
	mov 40(%rdi),%r15
	mov 48(%rdi),%rsp
	jmp *56(%rdi)
