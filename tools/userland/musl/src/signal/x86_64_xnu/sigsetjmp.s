/* yadokari-xnu: musl の x86_64 の sigsetjmp を Mach-O の記号の名前にした */
.text
.globl _sigsetjmp
.globl ___sigsetjmp
_sigsetjmp:
___sigsetjmp:
	test %esi,%esi
	jz 1f
	popq 64(%rdi)
	mov %rbx,72+8(%rdi)
	mov %rdi,%rbx
	call _setjmp
	pushq 64(%rbx)
	mov %rbx,%rdi
	mov %eax,%esi
	mov 72+8(%rbx),%rbx
	jmp ___sigsetjmp_tail
1:	jmp _setjmp
