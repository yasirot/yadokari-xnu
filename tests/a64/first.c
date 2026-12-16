/*
 * SPDX-License-Identifier: MIT
 *
 * arm64 のプロセスの最初の試験 (internal/design/arm64.md の段 1)。dyld を使わない静的な arm64 の Mach-O。run-a64.ps1 が小さな環境で走らせる。
 * 引数なし: 一通りの確かめを書き出して 7 で終わる。「sigill」「segv」「brk」: その落ち方をする。「loop」: 約 1 秒計算する
 */
typedef unsigned long u64;
typedef long i64;
typedef unsigned int u32;
struct r { i64 v, v1; int err; };
static struct r sc(i64 nr, i64 a, i64 b, i64 c, i64 d, i64 e, i64 f)
{
	register i64 x0 __asm__("x0") = a, x1 __asm__("x1") = b, x2 __asm__("x2") = c, x3 __asm__("x3") = d, x4 __asm__("x4") = e, x5 __asm__("x5") = f, x16 __asm__("x16") = nr;
	i64 cf;
	__asm__ volatile("svc #0x80\n\tcset %0, cs" : "=r"(cf), "+r"(x0), "+r"(x1) : "r"(x2), "r"(x3), "r"(x4), "r"(x5), "r"(x16) : "cc", "memory");
	return (struct r){x0, x1, (int)cf};
}
static u64 len(const char *s) { u64 n = 0; while (s[n]) n++; return n; }
static void put(const char *s) { sc(4, 1, (i64)s, (i64)len(s), 0, 0, 0); }
static void num(const char *what, i64 v)
{
	char b[24]; int i = 23; b[i] = 0; u64 u = v < 0 ? 0 - (u64)v : (u64)v;
	do { b[--i] = (char)('0' + u % 10); u /= 10; } while (u);
	if (v < 0) b[--i] = '-';
	put("a64: "); put(what); put(" "); put(b + i); put("\n");
}
static void ok(const char *what, int good) { put(good ? "a64: OK " : "a64: NG "); put(what); put("\n"); }
static int same(const char *a, const char *b) { while (*a && *a == *b) a++, b++; return *a == *b; }
static u64 bss[4096]; /* 32 KB。触るとフォルトで 0 のページが来る */
static u64 data[3] = {11, 22, 33};
__attribute__((noinline)) static double mix(const double *p, int n) { double s = 0; for (int i = 0; i < n; i++) s += p[i] * 1.5; return s; }

__attribute__((used)) int start_c(u64 *sp)
{
	i64 argc = (i64)sp[0]; char **argv = (char **)(sp + 1);
	put("a64: hello from arm64\n");
	num("argc", argc);
	if (argc > 1 && same(argv[1], "sigill")) __asm__ volatile(".word 0x04200000"); /* SVE の命令 */
	if (argc > 1 && same(argv[1], "segv")) *(volatile int *)8 = 1;
	if (argc > 1 && same(argv[1], "brk")) __asm__ volatile("brk #1");
	if (argc > 1 && same(argv[1], "loop")) { u64 x = 1; for (u64 i = 0; i < 30000000; i++) x = x * 6364136223846793005ul + 1442695040888963407ul; num("loop", (i64)(x >> 40)); return 0; }
	struct r r = sc(4, 99, (i64)"x", 1, 0, 0, 0);
	ok("write(99) は EBADF (9)", r.err && r.v == 9);
	r = sc(4, 1, 8, 5, 0, 0, 0);
	ok("悪い番地の write は EFAULT (14)", r.err && r.v == 14);
	r = sc(20, 0, 0, 0, 0, 0, 0);
	struct r r2 = sc(0, 20, 0, 0, 0, 0, 0); /* 間接の syscall(20) */
	ok("getpid と、間接の syscall(getpid)", !r.err && r.v > 1 && r2.v == r.v);
	u64 s = 0; for (int i = 0; i < 4096; i += 64) s += bss[i]; for (int i = 0; i < 4096; i++) bss[i] = (u64)i; for (int i = 0; i < 4096; i++) s += bss[i];
	ok("bss (0 のページのフォルト)", s == 4096ul * 4095 / 2);
	data[1] += 20; ok("データへの書き込み (写しのフォルト)", data[0] + data[1] + data[2] == 86);
	r = sc(197, 0, 1 << 20, 3, 0x1002, -1, 0); /* mmap */
	ok("mmap 1 MB", !r.err);
	volatile u64 *m = (volatile u64 *)r.v; for (u64 i = 0; i < (1 << 17); i += 512) m[i] = i; s = 0; for (u64 i = 0; i < (1 << 17); i += 512) s += m[i];
	ok("mmap したページの読み書き", s == 512ul * 255 * 256 / 2);
	r2 = sc(74, r.v, 4096, 1, 0, 0, 0); /* mprotect */
	ok("mprotect", !r2.err);
	r2 = sc(73, r.v, 1 << 20, 0, 0, 0, 0); ok("munmap", !r2.err);
	double d[5]; for (int i = 0; i < 5; i++) d[i] = i + 1; ok("浮動小数点 (フォルトと syscall をまたいで)", mix(d, 5) == 22.5);
	r = sc(-28, 0, 0, 0, 0, 0, 0); /* task_self_trap */
	ok("Mach のトラップ (task_self)", r.v != 0);
	i64 t0 = sc(-3, 0, 0, 0, 0, 0, 0).v, c0 = sc(-4, 0, 0, 0, 0, 0, 0).v, t1 = sc(-3, 0, 0, 0, 0, 0, 0).v; i64 tv[2] = {0, 0}; sc(116, (i64)tv, 0, 0, 0, 0, 0); /* gettimeofday */
	ok("mach_absolute_time が進む", t0 > 0 && t1 > t0 && t1 - t0 < 1000000000 && c0 >= t0); ok("gettimeofday", tv[0] > 1700000000);
	sc(0x80000000, 0x12345678, 0, 0, 2, 0, 0); u64 tls; __asm__ volatile("mrs %0, tpidrro_el0" : "=r"(tls)); r = sc(0x80000000, 0, 0, 0, 3, 0, 0);
	ok("cthread self", tls == 0x12345678 && r.v == 0x12345678);
	if (argc > 1) { put("a64: argv[1] "); put(argv[1]); put("\n"); }
	put("a64: done\n");
	return 7;
}
__asm__(".globl _start\n.p2align 2\n_start:\n\tmov x0, sp\n\tand sp, x0, #-16\n\tmov x29, #0\n\tmov x30, #0\n\tbl _start_c\n\tmov x16, #1\n\tsvc #0x80\n\tbrk #1\n");