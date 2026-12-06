/*
 * SPDX-License-Identifier: MIT
 *
 * yadokari-xnu の arch 層: スレッドの切り替え。osfmk/x86_64/cswitch.s の代わり (同じ記号を定義する)。
 *
 * x86 の版と同じ手順 (保存するレジスタ、x86_kernel_state の置き場所、戻り値) で、違いは 2 つ:
 * - CPU のデータは %gs: の決まった位置ではなく、Windows の TLS のスロット (パッチ 0002 の CPU_DATA() と同じ。
 *   %gs:0x1480 + 8 * ydk_cpu_tls_index) から cpu_data_t * を引いて、その中の位置 (assym.s の CPU_*) を読み書きする
 * - スタックを替えるたびに、TEB のスタックの範囲 (StackBase = %gs:0x8、StackLimit = %gs:0x10) を新しいスタックに
 *   合わせる。合わせないと、例外の配送や SEH を使う Windows の処理が「スタックの外」と見てプロセスごと落ちる
 *   (実験 E6、exp/e6-stack-switch)
 * 使ってよいレジスタは x86 の版と同じ (rax、rcx、rdx、r11 は呼び出しをまたいで保たない)。
 */
#include <i386/asm.h>
#include <i386/proc_reg.h>
#include <assym.s>

#define TEB_STACK_BASE  0x8
#define TEB_STACK_LIMIT 0x10
#define TEB_TLS_SLOTS   0x1480

/* %r11 = 今の CPU の cpu_data_t * (%r11 だけを使う) */
#define LOAD_CPU_DATA \
	movl	EXT(ydk_cpu_tls_index)(%rip), %r11d ; \
	movq	%gs:TEB_TLS_SLOTS(,%r11,8), %r11

/* TEB のスタックの範囲を [lo, lo + kernel_stack_size) にする。lo は reg。%rcx を使う */
#define SET_TEB_KSTACK(reg) \
	movq	reg, %gs:TEB_STACK_LIMIT ; \
	movq	reg, %rcx ; \
	addq	EXT(kernel_stack_size)(%rip), %rcx ; \
	movq	%rcx, %gs:TEB_STACK_BASE

/*
 * 案 A (src/xnu-arch/include/ydk_xnu/window.h): C が書いた番地の整数 (thread の kernel_stack、cpu_data の
 * cpu_kernel_stack / cpu_int_stack_top、machine_stack_attach が書く k_rsp / k_rip / k_rbx) は本物の形 (上位 20 ビットが 1)。
 * メモリを指す、rsp や TEB に入れる、飛ぶ前に窓の形 (ホストの番地) にする。どれもカーネルの番地なので、上位 20 ビットを
 * 落とせばよい (窓の形の値は変わらない)。%r9 を使う
 */
#define TO_HOST(reg) 	movabsq	$0x00000FFFFFFFFFFF, %r9 ; 	andq	%r9, reg

/*
 * 新しいスレッド (%rdx) のスタックに移り、保存したレジスタを戻す。飛ぶ先 (窓の形) を %r10 に置く。%r11 = cpu_data。
 * cpu_active_stack / cpu_kernel_stack には整数のまま (本物の形) 書く (C が読む)
 */
#define SWITCH_IN 	movq	TH_KERNEL_STACK(%rdx), %rdx ; 	lea	-IKS_SIZE(%rdx), %rcx ; 	add	EXT(kernel_stack_size)(%rip), %rcx ; 	movq	%rdx, CPU_ACTIVE_STACK(%r11) ; 	movq	%rcx, CPU_KERNEL_STACK(%r11) ; 	TO_HOST(%rdx) ; 	TO_HOST(%rcx) ; 	movq	%rcx, %r10 ; 	SET_TEB_KSTACK(%rdx) ; 	movq	%r10, %rcx ; 	movq	KSS_RSP(%rcx), %rsp ; 	TO_HOST(%rsp) ; 	movq	KSS_RBX(%rcx), %rbx ; 	movq	KSS_RBP(%rcx), %rbp ; 	movq	KSS_R12(%rcx), %r12 ; 	movq	KSS_R13(%rcx), %r13 ; 	movq	KSS_R14(%rcx), %r14 ; 	movq	KSS_R15(%rcx), %r15 ; 	movq	KSS_RIP(%rcx), %r10 ; 	TO_HOST(%r10)

	.text

/*
 * cpu_data_t *ydk_cpu_data(void): 今の CPU の cpu_data_t *。%rax と %r11 だけを壊す (パッチ 0005 の
 * call_continuation が、呼び出しをまたいで保つべきレジスタを持ったまま呼ぶ)
 */
Entry(ydk_cpu_data)
	LOAD_CPU_DATA
	movq	%r11, %rax
	ret

/*
 * void Load_context(thread_t thread)   // %rdi
 * CPU で最初のスレッドを走らせる (前のスレッドは無い)。戻り値 (%rax) は NULL
 */
Entry(Load_context)
	LOAD_CPU_DATA
	movq	%rdi, %rdx
	movq	%rdx, CPU_ACTIVE_THREAD(%r11)		/* new thread is active */
	SWITCH_IN
	xorl	%eax, %eax				/* no old thread */
	jmp	*%r10

/*
 * thread_t Switch_context(thread_t old,                  // %rdi
 *                         thread_continue_t continuation, // %rsi
 *                         thread_t new)                   // %rdx
 * 戻り値 (%rax) は old
 */
Entry(Switch_context)
	popq	%rax					/* return PC */
	LOAD_CPU_DATA
	/* continuation があれば状態を保存しない */
	cmpq	$0, %rsi
	jne	5f
	movq	CPU_KERNEL_STACK(%r11), %rcx		/* old kernel stack top */
	TO_HOST(%rcx)
	movq	%rbx, KSS_RBX(%rcx)
	movq	%rbp, KSS_RBP(%rcx)
	movq	%r12, KSS_R12(%rcx)
	movq	%r13, KSS_R13(%rcx)
	movq	%r14, KSS_R14(%rcx)
	movq	%r15, KSS_R15(%rcx)
	movq	%rax, KSS_RIP(%rcx)			/* return PC */
	movq	%rsp, KSS_RSP(%rcx)			/* SP */
5:
	movq	%rdi, %rax				/* return old thread */
	movq	%rdx, CPU_ACTIVE_THREAD(%r11)		/* new thread is active */
	SWITCH_IN
	jmp	*%r10					/* old thread in %rax */

/*
 * machine_stack_attach がスタックの RIP にする所。%rbx が呼ぶ C の関数、%rax が渡す値 (Switch_context が返した
 * old のスレッド)
 */
Entry(Thread_continue)
	movq	%rax, %rdi
	TO_HOST(%rbx)
	call	*%rbx
	int3

/*
 * thread_t Shutdown_context(thread_t thread,               // %rdi
 *                           void (*routine)(processor_t),  // %rsi
 *                           processor_t processor)         // %rdx
 * スレッドの状態を保存し、割り込みのスタックに移って routine を走らせる
 */
Entry(Shutdown_context)
	LOAD_CPU_DATA
	movq	CPU_KERNEL_STACK(%r11), %rcx		/* old kernel stack top */
	TO_HOST(%rcx)
	movq	%rbx, KSS_RBX(%rcx)
	movq	%rbp, KSS_RBP(%rcx)
	movq	%r12, KSS_R12(%rcx)
	movq	%r13, KSS_R13(%rcx)
	movq	%r14, KSS_R14(%rcx)
	movq	%r15, KSS_R15(%rcx)
	popq	%r8					/* return PC */
	movq	%r8, KSS_RIP(%rcx)
	movq	%rsp, KSS_RSP(%rcx)
	movq	CPU_ACTIVE_STACK(%r11), %rcx		/* old kernel stack */
	movq	%rdi, %rax
	movq	%rcx, TH_KERNEL_STACK(%rax)		/* save old stack */
	/* 割り込みのスタック [top - INTSTACK_SIZE, top) に移る */
	movq	CPU_INT_STACK_TOP(%r11), %rcx		/* 本物の形 */
	movq	%rcx, CPU_ACTIVE_STACK(%r11)
	movq	EXT(kernel_stack_size)(%rip), %r10
	subq	%r10, CPU_ACTIVE_STACK(%r11)
	TO_HOST(%rcx)
	movq	%rcx, %rsp
	movq	%rcx, %gs:TEB_STACK_BASE
	subq	$(INTSTACK_SIZE), %rcx
	movq	%rcx, %gs:TEB_STACK_LIMIT
	pushq	%r8					/* call frame on new stack */
	pushq	%rbp
	movq	%rsp, %rbp
	movq	%rdx, %rdi
	call	*%rsi
	int3

/*
 * void ydk_call_on_stack(void (*fn)(void), uint64_t lo, uint64_t hi)   // %rdi, %rsi, %rdx
 * 試験用: スタック [lo, hi) に移り (TEB の範囲も合わせる)、fn を呼ぶ。fn は戻らないこと
 * (panic、assert、まだ無い記号を、カーネルのスタックと同じ形の小さいスタックから起こすため)
 */
Entry(ydk_call_on_stack)
	movq	%rsi, %gs:TEB_STACK_LIMIT
	movq	%rdx, %gs:TEB_STACK_BASE
	movq	%rdx, %rsp
	xorq	%rbp, %rbp
	call	*%rdi
	int3

/*
 * カーネルのページフォルトの入口 (trap_ydk.c)。ydkd-xnu が rip をここに、rsp をフォルトの時の rsp - 128 にして
 * 続ける。レジスタは ydk_trap_regs にあり、ここでは何も保っていなくてよい。枠 (struct ydk_resume、136 バイト) を
 * 取って ydk_trap_c を呼び、返ってきた枠から全部のレジスタを戻して、フォルトした命令から続ける
 */
Entry(ydk_trap_entry)
	andq	$-16, %rsp
	subq	$144, %rsp
	xorq	%rbp, %rbp
	movq	%rsp, %rdi
	call	EXT(ydk_trap_c)
	movq	0(%rsp), %rax
	movq	8(%rsp), %rcx
	movq	16(%rsp), %rdx
	movq	24(%rsp), %rbx
	movq	40(%rsp), %rbp
	movq	48(%rsp), %rsi
	movq	56(%rsp), %rdi
	movq	64(%rsp), %r8
	movq	72(%rsp), %r9
	movq	80(%rsp), %r10
	movq	88(%rsp), %r11
	movq	96(%rsp), %r12
	movq	104(%rsp), %r13
	movq	112(%rsp), %r14
	movq	120(%rsp), %r15
	movq	128(%rsp), %rsp
	popfq
	ret

/*
 * 試験用 (kmap_test.c の --test=fault): 全部の汎用レジスタと CF に決まった値を入れ、%rdi の番地の 8 バイトに
 * 1 を足す (読んで書く)。その後のレジスタと rflags を ydk_fault_out に書く。%rdi は番地のまま
 */
Entry(ydk_fault_selftest)
	pushq	%rbp
	movq	%rsp, %rbp
	pushq	%rbx
	pushq	%r12
	pushq	%r13
	pushq	%r14
	pushq	%r15
	movabsq	$0x1111111111111111, %rax
	movabsq	$0x2222222222222222, %rcx
	movabsq	$0x3333333333333333, %rdx
	movabsq	$0x4444444444444444, %rbx
	movabsq	$0x6666666666666666, %rsi
	movabsq	$0x8888888888888888, %r8
	movabsq	$0x9999999999999999, %r9
	movabsq	$0xaaaaaaaaaaaaaaaa, %r10
	movabsq	$0xbbbbbbbbbbbbbbbb, %r11
	movabsq	$0xcccccccccccccccc, %r12
	movabsq	$0xdddddddddddddddd, %r13
	movabsq	$0xeeeeeeeeeeeeeeee, %r14
	movabsq	$0xffffffffffffffff, %r15
	stc
	incq	(%rdi)			/* inc は CF を変えない */
	pushfq
	popq	EXT(ydk_fault_out)+128(%rip)
	movq	%rax, EXT(ydk_fault_out)+0(%rip)
	movq	%rcx, EXT(ydk_fault_out)+8(%rip)
	movq	%rdx, EXT(ydk_fault_out)+16(%rip)
	movq	%rbx, EXT(ydk_fault_out)+24(%rip)
	movq	%rsp, EXT(ydk_fault_out)+32(%rip)
	movq	%rbp, EXT(ydk_fault_out)+40(%rip)
	movq	%rsi, EXT(ydk_fault_out)+48(%rip)
	movq	%rdi, EXT(ydk_fault_out)+56(%rip)
	movq	%r8, EXT(ydk_fault_out)+64(%rip)
	movq	%r9, EXT(ydk_fault_out)+72(%rip)
	movq	%r10, EXT(ydk_fault_out)+80(%rip)
	movq	%r11, EXT(ydk_fault_out)+88(%rip)
	movq	%r12, EXT(ydk_fault_out)+96(%rip)
	movq	%r13, EXT(ydk_fault_out)+104(%rip)
	movq	%r14, EXT(ydk_fault_out)+112(%rip)
	movq	%r15, EXT(ydk_fault_out)+120(%rip)
	popq	%r15
	popq	%r14
	popq	%r13
	popq	%r12
	popq	%rbx
	popq	%rbp
	ret
