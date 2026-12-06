/*
 * SPDX-License-Identifier: MIT
 *
 * Darwin のプログラムの開始。
 *
 * ゲストのスレッドは Windows のスレッドで、そのスタックをそのままゲストのスタックにする (yadokari の start.c と
 * 同じ。TEB のスタックの範囲とゲストのスタックが食い違わない)。大きさは Darwin の主スレッドの既定と同じ 8MB で、
 * 最初から全部コミットする (ゲストのコードはガードページを 1 ページずつ踏む前提で書かれていない)。
 *
 * 初期のスタック (XNU の bsd/kern/kern_exec.c の exec_copyout_strings。internal/research/darwin-x86_64-abi.md の E):
 *     rsp → argc, argv[0..argc-1], NULL, envp[...], NULL, apple[...], NULL
 * apple[0] は "executable_path=<パス>"。静的なバイナリには mach_header の番地を積まない (dyld のときだけ)。
 * rsp は 16 バイトにそろえる (XNU が 16 にそろえるかは確かめていない。8 でしか確かめられなかった)。
 *
 * レジスタは LC_UNIXTHREAD の値を全部入れ、rsp だけを組んだスタックに替える (mach_loader.c)。
 * 環境変数は今は渡さない (偽のカーネルの試験を決まった形にするため)。
 */
#include <stdlib.h>
#include <string.h>
#include "darwin.h"

#define STACK_SIZE (8u << 20)

struct start_ctx {
	struct macho_image *img;
	int argc;
	char **argv;
	const char *exec_path;
};

/* darwin_enter: rcx = レジスタの組 (TS_* の並び)。全部入れて rip へ飛ぶ。mov はフラグを変えないので、先に popfq する */
u64 darwin_enter_rip;
void darwin_enter(const u64 *regs) __attribute__((noreturn));
__asm__(".text\n"
	".globl darwin_enter\n"
	"darwin_enter:\n"
	"	mov %rcx, %rax\n"
	"	mov 128(%rax), %rcx\n" /* TS_RIP */
	"	mov %rcx, darwin_enter_rip(%rip)\n"
	"	pushq 136(%rax)\n" /* TS_RFLAGS */
	"	popfq\n"
	"	mov 8(%rax), %rbx\n"
	"	mov 16(%rax), %rcx\n"
	"	mov 24(%rax), %rdx\n"
	"	mov 32(%rax), %rdi\n"
	"	mov 40(%rax), %rsi\n"
	"	mov 48(%rax), %rbp\n"
	"	mov 64(%rax), %r8\n"
	"	mov 72(%rax), %r9\n"
	"	mov 80(%rax), %r10\n"
	"	mov 88(%rax), %r11\n"
	"	mov 96(%rax), %r12\n"
	"	mov 104(%rax), %r13\n"
	"	mov 112(%rax), %r14\n"
	"	mov 120(%rax), %r15\n"
	"	mov 56(%rax), %rsp\n" /* TS_RSP */
	"	mov 0(%rax), %rax\n"
	"	jmp *darwin_enter_rip(%rip)\n");

static char *push_str(char **sp, const char *s)
{
	size_t n = strlen(s) + 1;
	*sp -= n;
	memcpy(*sp, s, n);
	return *sp;
}

static DWORD WINAPI guest_main(void *arg)
{
	struct start_ctx *sc = arg;
	struct macho_image *img = sc->img;
	static u64 regs[TS_COUNT];

	ULONG guarantee = 64 << 10;
	SetThreadStackGuarantee(&guarantee);

	/* 今のフレームより 64KB 下から組む (組み立て中に呼ぶ関数のスタックと重ならないように) */
	char *sp = (char *)__builtin_frame_address(0) - (64 << 10);
	size_t plen = strlen(sc->exec_path);
	char *apple0buf = malloc(plen + 32);
	char **argv = malloc((size_t)(sc->argc + 1) * sizeof *argv);
	if (!apple0buf || !argv) {
		core_log("初期のスタックを組めない");
		ExitProcess(127);
	}
	memcpy(apple0buf, "executable_path=", 16);
	memcpy(apple0buf + 16, sc->exec_path, plen + 1);
	char *apple0 = push_str(&sp, apple0buf);
	for (int i = sc->argc - 1; i >= 0; i--)
		argv[i] = push_str(&sp, sc->argv[i]);

	size_t nwords = 1 + (size_t)sc->argc + 1 + 1 + 2;
	sp = (char *)(((u64)sp - nwords * 8) & ~15ull);
	u64 *w = (u64 *)sp;
	*w++ = (u64)sc->argc;
	for (int i = 0; i < sc->argc; i++)
		*w++ = (u64)argv[i];
	*w++ = 0; /* argv の終わり */
	*w++ = 0; /* envp の終わり (環境変数は渡さない) */
	*w++ = (u64)apple0;
	*w++ = 0; /* apple の終わり */
	free(argv);
	free(apple0buf);

	memcpy(regs, img->regs, sizeof regs);
	regs[TS_RSP] = (u64)sp;
	regs[TS_RIP] = img->entry;
	/* 算術のフラグと DF だけを受ける (TF などは入れない) */
	regs[TS_RFLAGS] = (img->regs[TS_RFLAGS] & 0xcd5) | 0x202;
	core_vlog(1, "エントリ %#llx へ (rsp %#llx、argc %d、%s)", (unsigned long long)img->entry,
		  (unsigned long long)regs[TS_RSP], sc->argc, img->lc_main ? "LC_MAIN" : "LC_UNIXTHREAD");

	/* 浮動小数点の初期状態 (x87 の制御語 0x37f、MXCSR 0x1f80)。Windows のスレッドは 0x27f で始まる */
	u16 fcw = 0x37f;
	u32 mxcsr = 0x1f80;
	__asm__ volatile("fninit\n\tfldcw %0\n\tldmxcsr %1" : : "m"(fcw), "m"(mxcsr));
	darwin_enter(regs);
}

int darwin_start(struct macho_image *img, int argc, char **argv, const char *exec_path)
{
	static struct start_ctx sc;
	sc = (struct start_ctx){img, argc, argv, exec_path};
	/* STACK_SIZE_PARAM_IS_A_RESERVATION を付けないので、STACK_SIZE がそのままコミットされる */
	HANDLE t = CreateThread(NULL, STACK_SIZE, guest_main, &sc, CREATE_SUSPENDED, &darwin_guest_tid);
	if (!t) {
		core_log("ゲストのスレッドを作れない (err=%lu)", GetLastError());
		return -1;
	}
	ResumeThread(t);
	WaitForSingleObject(t, INFINITE);
	/* ゲストは exit の syscall でプロセスごと終わるので、ここには来ない */
	core_log("ゲストのスレッドが exit を呼ばずに終わった");
	return -1;
}
