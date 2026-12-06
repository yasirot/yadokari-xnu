# E8: rsp の下 N qword に印を置いて int3 / ページフォルトを起こし、壊れていない深さ (qword) を返す
# int depth_test(void *fault_addr, int nq)   (%rcx, %edx)。戻り値: 先頭 (rsp-8) から数えて最初に壊れた qword の番号 (壊れなければ nq)
	.text
	.globl	depth_test
depth_test:
	pushq	%rbx
	pushq	%rsi
	movq	%rcx, %r8
	movl	%edx, %esi
	movabsq	$0x0101010101010101, %r9
	xorl	%eax, %eax
	movl	%esi, %ecx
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
	leaq	-8(%rsp), %rdx
2:	addq	$1, %rax
	movq	%rax, %r11
	imulq	%r9, %r11
	cmpq	%r11, (%rdx)
	jne	3f
	incl	%ebx
	subq	$8, %rdx
	cmpl	%esi, %ebx
	jb	2b
3:	movl	%ebx, %eax
	popq	%rsi
	popq	%rbx
	ret
