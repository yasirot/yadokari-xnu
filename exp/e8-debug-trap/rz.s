# E8: red zone (rsp の下 128 バイト) に値を置いたまま、int3 とページフォルトを起こし、値が残っているかを数える
# int rz_test(void *fault_addr)   (Windows x64: %rcx)。戻り値は壊れていた qword の数
	.text
	.globl	rz_test
rz_test:
	pushq	%rbx
	movq	%rcx, %r8
	movabsq	$0x0101010101010101, %r9
	xorl	%eax, %eax
	movl	$16, %ecx
	leaq	-8(%rsp), %rdx
1:	addq	$1, %rax
	movq	%rax, %r11
	imulq	%r9, %r11
	movq	%r11, (%rdx)
	subq	$8, %rdx
	decl	%ecx
	jnz	1b
	int3
	movb	(%r8), %r10b
	xorl	%ebx, %ebx
	xorl	%eax, %eax
	movl	$16, %ecx
	leaq	-8(%rsp), %rdx
2:	addq	$1, %rax
	movq	%rax, %r11
	imulq	%r9, %r11
	cmpq	%r11, (%rdx)
	je	3f
	incl	%ebx
3:	subq	$8, %rdx
	decl	%ecx
	jnz	2b
	movl	%ebx, %eax
	popq	%rbx
	ret

# void trap_once(void): int3 を 1 回 (速さを測る)
	.globl	trap_once
trap_once:
	int3
	ret
