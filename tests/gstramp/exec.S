/*
 * SPDX-License-Identifier: MIT
 * gstramp-test.c の実行の口。gx_in の 16 個の GPR と算術のフラグを入れて gx_code へ飛び、gs_exec_ret に戻ったところで
 * 16 個の GPR とフラグを gx_out に書いて C に戻る。試験するコードは「ff 25 00000000 <gs_exec_ret>」で戻る
 * (レジスターもフラグも変えない)。例外のときは VEH が rip = gs_exec_done、rsp = gx_host_rsp にして戻す。
 * レジスターの並び: rax rcx rdx rbx rsp rbp rsi rdi r8 .. r15 (ModRM の番号の順)、128 がフラグ。XMM は gx_in_x /
 * gx_out_x に xmm0〜15 (16 バイトずつ) を同じように入れて出す。
 */
	.text
	.globl gs_exec
	.globl gs_exec_ret
	.globl gs_exec_done
gs_exec:
	push %rbx
	push %rbp
	push %rdi
	push %rsi
	push %r12
	push %r13
	push %r14
	push %r15
	sub $8, %rsp
	mov %rsp, gx_host_rsp(%rip)
	/* xmm6〜15 は Windows で呼ばれた側が保つ */
	movdqu %xmm6, gx_host_x+0(%rip)
	movdqu %xmm7, gx_host_x+16(%rip)
	movdqu %xmm8, gx_host_x+32(%rip)
	movdqu %xmm9, gx_host_x+48(%rip)
	movdqu %xmm10, gx_host_x+64(%rip)
	movdqu %xmm11, gx_host_x+80(%rip)
	movdqu %xmm12, gx_host_x+96(%rip)
	movdqu %xmm13, gx_host_x+112(%rip)
	movdqu %xmm14, gx_host_x+128(%rip)
	movdqu %xmm15, gx_host_x+144(%rip)
	movdqu gx_in_x+0(%rip), %xmm0
	movdqu gx_in_x+16(%rip), %xmm1
	movdqu gx_in_x+32(%rip), %xmm2
	movdqu gx_in_x+48(%rip), %xmm3
	movdqu gx_in_x+64(%rip), %xmm4
	movdqu gx_in_x+80(%rip), %xmm5
	movdqu gx_in_x+96(%rip), %xmm6
	movdqu gx_in_x+112(%rip), %xmm7
	movdqu gx_in_x+128(%rip), %xmm8
	movdqu gx_in_x+144(%rip), %xmm9
	movdqu gx_in_x+160(%rip), %xmm10
	movdqu gx_in_x+176(%rip), %xmm11
	movdqu gx_in_x+192(%rip), %xmm12
	movdqu gx_in_x+208(%rip), %xmm13
	movdqu gx_in_x+224(%rip), %xmm14
	movdqu gx_in_x+240(%rip), %xmm15
	/* 算術のフラグ (CF PF AF ZF SF OF = 0x8d5) だけ gx_in のものにする */
	pushfq
	pop %rax
	and $~0x8d5, %rax
	mov gx_in+128(%rip), %rcx
	and $0x8d5, %rcx
	or %rcx, %rax
	push %rax
	mov gx_in+0(%rip), %rax
	mov gx_in+8(%rip), %rcx
	mov gx_in+16(%rip), %rdx
	mov gx_in+24(%rip), %rbx
	mov gx_in+40(%rip), %rbp
	mov gx_in+48(%rip), %rsi
	mov gx_in+56(%rip), %rdi
	mov gx_in+64(%rip), %r8
	mov gx_in+72(%rip), %r9
	mov gx_in+80(%rip), %r10
	mov gx_in+88(%rip), %r11
	mov gx_in+96(%rip), %r12
	mov gx_in+104(%rip), %r13
	mov gx_in+112(%rip), %r14
	mov gx_in+120(%rip), %r15
	popfq
	mov gx_in+32(%rip), %rsp
	jmp *gx_code(%rip)
gs_exec_ret:
	mov %rax, gx_out+0(%rip)
	mov %rcx, gx_out+8(%rip)
	mov %rdx, gx_out+16(%rip)
	mov %rbx, gx_out+24(%rip)
	mov %rsp, gx_out+32(%rip)
	mov %rbp, gx_out+40(%rip)
	mov %rsi, gx_out+48(%rip)
	mov %rdi, gx_out+56(%rip)
	mov %r8, gx_out+64(%rip)
	mov %r9, gx_out+72(%rip)
	mov %r10, gx_out+80(%rip)
	mov %r11, gx_out+88(%rip)
	mov %r12, gx_out+96(%rip)
	mov %r13, gx_out+104(%rip)
	mov %r14, gx_out+112(%rip)
	mov %r15, gx_out+120(%rip)
	movdqu %xmm0, gx_out_x+0(%rip)
	movdqu %xmm1, gx_out_x+16(%rip)
	movdqu %xmm2, gx_out_x+32(%rip)
	movdqu %xmm3, gx_out_x+48(%rip)
	movdqu %xmm4, gx_out_x+64(%rip)
	movdqu %xmm5, gx_out_x+80(%rip)
	movdqu %xmm6, gx_out_x+96(%rip)
	movdqu %xmm7, gx_out_x+112(%rip)
	movdqu %xmm8, gx_out_x+128(%rip)
	movdqu %xmm9, gx_out_x+144(%rip)
	movdqu %xmm10, gx_out_x+160(%rip)
	movdqu %xmm11, gx_out_x+176(%rip)
	movdqu %xmm12, gx_out_x+192(%rip)
	movdqu %xmm13, gx_out_x+208(%rip)
	movdqu %xmm14, gx_out_x+224(%rip)
	movdqu %xmm15, gx_out_x+240(%rip)
	mov gx_host_rsp(%rip), %rsp
	pushfq
	pop %rax
	mov %rax, gx_out+128(%rip)
gs_exec_done:
	movdqu gx_host_x+0(%rip), %xmm6
	movdqu gx_host_x+16(%rip), %xmm7
	movdqu gx_host_x+32(%rip), %xmm8
	movdqu gx_host_x+48(%rip), %xmm9
	movdqu gx_host_x+64(%rip), %xmm10
	movdqu gx_host_x+80(%rip), %xmm11
	movdqu gx_host_x+96(%rip), %xmm12
	movdqu gx_host_x+112(%rip), %xmm13
	movdqu gx_host_x+128(%rip), %xmm14
	movdqu gx_host_x+144(%rip), %xmm15
	add $8, %rsp
	pop %r15
	pop %r14
	pop %r13
	pop %r12
	pop %rsi
	pop %rdi
	pop %rbp
	pop %rbx
	ret
