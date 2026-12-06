/*
 * 実験 E6: Windows のスレッドの中で、自分で確保した小さなスタック (XNU のカーネルのスタックに当たる) に切り替えて、
 * 例外 (VEH) と Windows の API が動くか。
 *
 * XNU は continuation でブロックしたスレッドのスタックを次のスレッドに渡す (osfmk/kern/sched_prim.c の stack_handoff)
 * ので、「XNU の CPU 1 つ = Windows のスレッド 1 本」にして、XNU のスタックの切り替えを同じ Windows のスレッドの中で
 * 行う形になる。そのとき Windows の TEB のスタックの範囲 (NtTib.StackBase / StackLimit) が実際のスタックと食い違う。
 *
 * 2 つの形で試す:
 *   raw  : TEB はそのまま、rsp だけを替える
 *   teb  : TEB の StackBase / StackLimit も新しいスタックに合わせる (Windows のファイバーと同じこと)
 * 新しいスタックの上で: アクセス違反 (VEH で次の命令へ進める)、int3 (VEH で進める)、WriteFile、IsBadReadPtr
 * (kernelbase の中で SEH を使う)、それと、例外の処理が新しいスタックをどこまで使ったか (埋めた印で測る)。
 *
 * ビルド: x86_64-w64-mingw32-gcc -O1 -o e6.exe e6.c
 */
#include <windows.h>
#include <stdio.h>
#include <string.h>

#define STACK_SIZE (16u << 10)
#define GUARD (64u << 10) /* 例外の記録がはみ出したときに分かるよう、下に触れない領域を置く */

static int av_seen, bp_seen;
static void do_av(void);
static volatile int *volatile null_ptr;

static LONG CALLBACK veh(EXCEPTION_POINTERS *ep)
{
	DWORD code = ep->ExceptionRecord->ExceptionCode;
	/* do_av の中のアクセス違反だけを受ける (IsBadReadPtr の中のものは、その中の SEH に任せる) */
	if (code == EXCEPTION_ACCESS_VIOLATION && ep->ContextRecord->Rip >= (DWORD64)do_av &&
	    ep->ContextRecord->Rip < (DWORD64)do_av + 32) {
		/* do_av の `mov (%rax), %eax` (2 バイト) を飛ばす */
		av_seen++;
		ep->ContextRecord->Rip += 2;
		return EXCEPTION_CONTINUE_EXECUTION;
	}
	if (code == EXCEPTION_BREAKPOINT) {
		bp_seen++;
		ep->ContextRecord->Rip += 1;
		return EXCEPTION_CONTINUE_EXECUTION;
	}
	return EXCEPTION_CONTINUE_SEARCH;
}

__attribute__((noinline)) static void do_av(void)
{
	__asm__ volatile("xor %%eax, %%eax\n\tmov (%%rax), %%eax" ::: "rax", "memory");
}

static int results[4];

/* 新しいスタックの上で動く本体 */
static void on_stack(void)
{
	av_seen = bp_seen = 0;
	do_av();
	__asm__ volatile("int3");
	results[0] = av_seen == 1;
	results[1] = bp_seen == 1;
	DWORD w = 0;
	results[2] = WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), "    (新しいスタックから WriteFile)\n", 37, &w, NULL) != 0;
	results[3] = IsBadReadPtr((void *)8, 4) != 0; /* 中で SEH を使う。読めないので TRUE */
}

/* rsp を top に替えて fn を呼び、戻ったら rsp を戻す (MS x64: 32 バイトの影の領域、16 バイトにそろえる) */
static void call_on_stack(void (*fn)(void), void *top)
{
	__asm__ volatile(
		"mov %%rsp, %%rbx\n\t"
		"mov %1, %%rsp\n\t"
		"and $-16, %%rsp\n\t"
		"sub $32, %%rsp\n\t"
		"call *%0\n\t"
		"mov %%rbx, %%rsp\n\t"
		:
		: "r"(fn), "r"(top)
		: "rbx", "rax", "rcx", "rdx", "r8", "r9", "r10", "r11", "memory");
}

static void run(const char *mode, int set_teb)
{
	unsigned char *mem = VirtualAlloc(NULL, GUARD + STACK_SIZE, MEM_RESERVE, PAGE_NOACCESS);
	unsigned char *stk = VirtualAlloc(mem + GUARD, STACK_SIZE, MEM_COMMIT, PAGE_READWRITE);
	memset(stk, 0xa5, STACK_SIZE);
	NT_TIB *tib = (NT_TIB *)NtCurrentTeb();
	void *old_base = tib->StackBase, *old_limit = tib->StackLimit;
	if (set_teb) {
		tib->StackBase = stk + STACK_SIZE;
		tib->StackLimit = stk;
	}
	memset(results, 0, sizeof results);
	call_on_stack(on_stack, stk + STACK_SIZE);
	if (set_teb) {
		tib->StackBase = old_base;
		tib->StackLimit = old_limit;
	}
	size_t used = 0;
	for (size_t i = 0; i < STACK_SIZE; i++)
		if (stk[i] != 0xa5) {
			used = STACK_SIZE - i;
			break;
		}
	printf("%-4s: アクセス違反 %s、int3 %s、WriteFile %s、IsBadReadPtr (SEH) %s、使ったスタック %zu バイト\n", mode,
	       results[0] ? "OK" : "NG", results[1] ? "OK" : "NG", results[2] ? "OK" : "NG", results[3] ? "OK" : "NG", used);
	VirtualFree(mem, 0, MEM_RELEASE);
}

int main(int argc, char **argv)
{
	AddVectoredExceptionHandler(1, veh);
	/* 引数で片方だけを動かせる (片方が落ちても、もう片方の結果を見られるように) */
	if (argc < 2 || !strcmp(argv[1], "teb"))
		run("teb", 1);
	if (argc < 2 || !strcmp(argv[1], "raw"))
		run("raw", 0);
	return 0;
}
