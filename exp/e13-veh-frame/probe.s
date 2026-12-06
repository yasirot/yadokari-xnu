# E13: rsp の下 nq qword に印を置き、AVX の状態を決めてから int3 かページフォルトを起こし、残った深さを返す
# uint64_t rz_probe(void *fault_addr, int nq, int mode, int adj)   (Windows x64: %rcx, %edx, %r8d, %r9d)
#   mode の下の 8 ビット: 0 きれい (vzeroupper)、1 YMM を汚す、2 YMM を汚してから vzeroupper、3 VEX.128 だけ
#                         (vzeroupper の後 vpaddd xmm)、4 SSE だけ (vzeroupper の後 paddd xmm)
#   mode の 0x100: int3 で (無ければ fault_addr を読んでページフォルト)
#   adj: rsp をさらに下げるバイト数 (rsp mod 64 を変える)
# 戻り値: 下の 32 ビット = rsp-8 から下へ続けて残った qword の数、上の 32 ビット = red zone (16 qword) のうち壊れた数
# 例外の直前の XINUSE (xgetbv(1)) を rz_xinuse に書く
	.data
	.globl	rz_xinuse
	.p2align 3
rz_xinuse:
	.quad	0
	.text
	.globl	rz_probe
rz_probe:
	pushq	%rbx
	pushq	%rsi
	pushq	%rdi
	pushq	%rbp
	movq	%rsp, %rbp
	movq	%rcx, %rsi
	movl	%edx, %edi
	movl	%r8d, %ebx
	movl	%r9d, %r9d
	subq	%r9, %rsp
	movabsq	$0x0101010101010101, %r9
	xorl	%eax, %eax
	movl	%edi, %ecx
	leaq	-8(%rsp), %rdx
1:	addq	$1, %rax
	movq	%rax, %r11
	imulq	%r9, %r11
	movq	%r11, (%rdx)
	subq	$8, %rdx
	decl	%ecx
	jnz	1b
	movzbl	%bl, %eax
	vzeroupper
	cmpl	$1, %eax
	je	10f
	cmpl	$2, %eax
	je	11f
	cmpl	$3, %eax
	je	12f
	cmpl	$4, %eax
	je	13f
	jmp	20f
10:	vpcmpeqd	%ymm0, %ymm0, %ymm0
	vmovdqa	%ymm0, %ymm1
	vmovdqa	%ymm0, %ymm2
	vmovdqa	%ymm0, %ymm3
	jmp	20f
11:	vpcmpeqd	%ymm0, %ymm0, %ymm0
	vmovdqa	%ymm0, %ymm1
	vzeroupper
	jmp	20f
12:	vpaddd	%xmm0, %xmm0, %xmm0
	jmp	20f
13:	paddd	%xmm0, %xmm0
20:	movl	$1, %ecx
	xgetbv
	shlq	$32, %rdx
	orq	%rdx, %rax
	movq	%rax, rz_xinuse(%rip)
	testl	$0x100, %ebx
	jz	21f
	int3
	jmp	22f
21:	movb	(%rsi), %al
22:	movabsq	$0x0101010101010101, %r9
	xorl	%r8d, %r8d
	xorl	%r10d, %r10d
	xorl	%eax, %eax
	leaq	-8(%rsp), %rdx
	movl	$1, %r11d
2:	addq	$1, %rax
	movq	%rax, %rcx
	imulq	%r9, %rcx
	cmpq	%rcx, (%rdx)
	je	3f
	xorl	%r11d, %r11d
	cmpq	$16, %rax
	ja	3f
	incl	%r10d
3:	addl	%r11d, %r8d
	subq	$8, %rdx
	cmpl	%edi, %eax
	jb	2b
	vzeroupper
	movl	%r8d, %eax
	shlq	$32, %r10
	orq	%r10, %rax
	movq	%rbp, %rsp
	popq	%rbp
	popq	%rdi
	popq	%rsi
	popq	%rbx
	ret
