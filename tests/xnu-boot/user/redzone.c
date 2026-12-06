/*
 * SPDX-License-Identifier: MIT
 * red zone の試験 (internal/design/x1-plan.md の「実験 E8」)。rsp の下 128 バイト (red zone) に印を置き、YMM を使った状態で
 * 新しいページに初めて書いて (ページフォルトで XNU に渡る)、印が残っているかを数える。
 * VEH で受けると Windows が例外の記録を rsp のすぐ下に積むので壊れる。デバッガーの口 (YDK_TRAP=debug) では壊れない。
 * 自分で作るほかのプログラムは -mno-red-zone だが、ここはアセンブリで red zone を直接使う。
 */
#include <stdio.h>
#include <sys/mman.h>

int rz_probe(volatile char *fresh);

__asm__(
    "	.text\n"
    "	.globl	_rz_probe\n"
    "_rz_probe:\n"
    "	movabsq	$0x0101010101010101, %r9\n"
    "	xorl	%eax, %eax\n"
    "	movl	$16, %ecx\n"
    "	leaq	-8(%rsp), %rdx\n"
    "1:	addq	$1, %rax\n"
    "	movq	%rax, %r11\n"
    "	imulq	%r9, %r11\n"
    "	movq	%r11, (%rdx)\n"
    "	subq	$8, %rdx\n"
    "	decl	%ecx\n"
    "	jnz	1b\n"
    "	vpcmpeqd	%ymm0, %ymm0, %ymm0\n"
    "	vmovdqa	%ymm0, %ymm1\n"
    "	vmovdqa	%ymm0, %ymm2\n"
    "	vmovdqa	%ymm0, %ymm3\n"
    "	movb	$1, (%rdi)\n"
    "	xorl	%r8d, %r8d\n"
    "	xorl	%eax, %eax\n"
    "	movl	$16, %ecx\n"
    "	leaq	-8(%rsp), %rdx\n"
    "2:	addq	$1, %rax\n"
    "	movq	%rax, %r11\n"
    "	imulq	%r9, %r11\n"
    "	cmpq	%r11, (%rdx)\n"
    "	je	3f\n"
    "	incl	%r8d\n"
    "3:	subq	$8, %rdx\n"
    "	decl	%ecx\n"
    "	jnz	2b\n"
    "	vzeroupper\n"
    "	movl	%r8d, %eax\n"
    "	ret\n");

int main(void)
{
	int broken = 0;
	for (int i = 0; i < 8; i++) {
		char *p = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
		if (p == MAP_FAILED) {
			printf("redzone: mmap failed\n");
			return 2;
		}
		broken += rz_probe(p);
	}
	printf("redzone: broken %d\n", broken);
	return broken ? 1 : 0;
}
