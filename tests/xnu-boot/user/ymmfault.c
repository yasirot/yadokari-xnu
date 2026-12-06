/*
 * SPDX-License-Identifier: MIT
 * YMM の試験 (internal/design/x1-plan.md の「X3 の前提」): YMM の上半分に印を置いたまま新しいページに初めて書き
 * (ページフォルトで XNU に渡る)、印が残っているかを見る。Apple の x86_64h のコード (memcpy など) は AVX を使うので、
 * ページフォルトの往復で YMM が壊れると、本物の macOS のバイナリが静かに壊れる。終了コード: 0 残った、1 壊れた
 */
#include <sys/mman.h>

int ymm_probe(volatile char *fresh);

__asm__(
    "	.text\n"
    "	.globl	_ymm_probe\n"
    "_ymm_probe:\n"
    "	vpcmpeqd	%ymm0, %ymm0, %ymm0\n"   /* すべて 1 */
    "	vmovdqa	%ymm0, %ymm5\n"
    "	vmovdqa	%ymm0, %ymm9\n"
    "	vmovdqa	%ymm0, %ymm15\n"
    "	movb	$1, (%rdi)\n"                 /* ページフォルト */
    "	vpcmpeqd	%ymm0, %ymm5, %ymm1\n"
    "	vpand	%ymm1, %ymm9, %ymm1\n"
    "	vpand	%ymm1, %ymm15, %ymm1\n"
    "	vextracti128	$1, %ymm1, %xmm2\n"   /* 上半分 */
    "	vpand	%xmm2, %xmm1, %xmm1\n"
    "	vpmovmskb	%xmm1, %eax\n"
    "	vzeroupper\n"
    "	xorl	%ecx, %ecx\n"
    "	cmpl	$0xffff, %eax\n"
    "	setne	%cl\n"
    "	movl	%ecx, %eax\n"
    "	ret\n");

int main(void)
{
	int broken = 0;
	for (int i = 0; i < 8; i++) {
		char *p = mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
		if (p == MAP_FAILED)
			return 2;
		broken += ymm_probe(p);
	}
	return broken ? 1 : 0;
}
