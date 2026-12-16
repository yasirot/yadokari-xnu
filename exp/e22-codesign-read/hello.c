/*
 * SPDX-License-Identifier: MIT
 *
 * e22 の相手: ydkd-xnu が書き換える命令 (syscall、%gs) を 8 ページに持つ小さなプログラム。全部が正しく動けば 42 で終わる。
 * 引数を付けると、その回数くり返す (走っている間にファイルを読む試験のため)
 */
int getpid(void);
int atoi(const char *);
void _exit(int) __attribute__((noreturn));
#define F(n)                                                                                                          \
	__attribute__((noinline, aligned(4096))) static int f##n(int pid)                                             \
	{                                                                                                             \
		long r = 0x2000014, self = 0;                                                                         \
		__asm__ volatile("movq %%rcx, %%r10\n\tsyscall" : "+a"(r) : : "rcx", "r10", "r11", "rdx", "memory"); \
		__asm__ volatile("movq %%gs:0, %0" : "=r"(self));                                                     \
		return r == pid && self != 0 ? 1 : 0;                                                                 \
	}
F(0) F(1) F(2) F(3) F(4) F(5) F(6) F(7)
int main(int argc, char **argv)
{
	int pid = getpid(), n = argc > 1 ? atoi(argv[1]) : 1;
	for (int i = 0; i < n; i++)
		if (f0(pid) + f1(pid) + f2(pid) + f3(pid) + f4(pid) + f5(pid) + f6(pid) + f7(pid) != 8)
			_exit(9);
	_exit(42);
}
