# YMM の上半分を使った状態にする (XSAVE が AVX の欄を書くように)
	.text
	.globl	dirty_ymm
dirty_ymm:
	vpcmpeqd	%ymm0, %ymm0, %ymm0
	vmovdqa	%ymm0, %ymm1
	vmovdqa	%ymm0, %ymm2
	vmovdqa	%ymm0, %ymm3
	vmovdqa	%ymm0, %ymm4
	vmovdqa	%ymm0, %ymm5
	vmovdqa	%ymm0, %ymm6
	vmovdqa	%ymm0, %ymm7
	vmovdqa	%ymm0, %ymm8
	vmovdqa	%ymm0, %ymm9
	vmovdqa	%ymm0, %ymm10
	vmovdqa	%ymm0, %ymm11
	vmovdqa	%ymm0, %ymm12
	vmovdqa	%ymm0, %ymm13
	vmovdqa	%ymm0, %ymm14
	vmovdqa	%ymm0, %ymm15
	ret
