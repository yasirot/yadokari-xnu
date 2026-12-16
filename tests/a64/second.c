/*
 * SPDX-License-Identifier: MIT
 *
 * arm64 のプロセスの試験、段 2: シグナル、スレッド、fork (internal/design/arm64.md)。dyld を使わない静的な Mach-O。second.ps1 が走らせる。
 * 引数で選ぶ (無ければ全部): sig thr fork jit
 */
typedef unsigned long u64;
typedef long i64;
typedef unsigned int u32;
typedef int i32;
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
static int same(const char *a, const char *b) { while (*a && *a == *b) a++, b++; return *a == *b; }
static int ngs;
static void ok(const char *what, int good)
{
	char b[200]; u64 n = 0; const char *p = good ? "a64: OK " : "a64: NG ";
	while (*p) b[n++] = *p++; while (*what && n < 198) b[n++] = *what++; b[n++] = '\n';
	sc(4, 1, (i64)b, (i64)n, 0, 0, 0); if (!good) __atomic_fetch_add(&ngs, 1, __ATOMIC_SEQ_CST);
}
static i64 now(void) { return sc(-3, 0, 0, 0, 0, 0, 0).v; }

/* --- シグナル --- */
struct uctx { i32 onstack; u32 mask; u64 ss_sp, ss_size; i32 ss_flags, pad; u64 link, mcsize; struct mc *mc; };
struct mc { u64 far; u32 esr, exc; u64 x[29], fp, lr, sp, pc; u32 cpsr, pad; __uint128_t v[32]; u32 fpsr, fpcr; u64 pad2; };
struct si { i32 signo, err, code, pid; u32 uid; i32 status; u64 addr; };
__attribute__((visibility("hidden"))) void tramp(void);
__asm__(".p2align 2\n_tramp:\n\tstp x4, x5, [sp, #-32]!\n\tstr x1, [sp, #16]\n\tmov x9, x0\n\tmov x0, x2\n\tmov x1, x3\n\tmov x2, x4\n\tblr x9\n\tldp x0, x2, [sp]\n\tldr x1, [sp, #16]\n\tmov x16, #184\n\tsvc #0x80\n\tbrk #2\n");
static void on(int sig, void (*h)(int, struct si *, struct uctx *), int flags, u32 mask)
{
	struct { void *h, *tr; u32 mask; i32 flags; } sa = {(void *)h, (void *)tramp, mask, flags | 0x40 /* SA_SIGINFO */};
	if (sc(46, sig, (i64)&sa, 0, 0, 0, 0).err) ok("sigaction", 0);
}
static volatile int hits[32], depth, maxdepth; static volatile u64 faddr, altsp; static int pid;
static void h_count(int s, struct si *i, struct uctx *u) { hits[s]++; (void)i; (void)u; __asm__ volatile("movi v8.16b, #0x55\n\tmovi v20.16b, #0x66\n\tmov x9, #-1\n\tmov x15, #-1" : : : "v8", "v20", "x9", "x15"); }
static void h_nest(int s, struct si *i, struct uctx *u) { hits[s]++; depth++; if (depth > maxdepth) maxdepth = depth; if (s == 30) sc(37, pid, 31, 1, 0, 0, 0); depth--; (void)i; (void)u; }
static void h_skip(int s, struct si *i, struct uctx *u) { hits[s]++; faddr = i->addr; u->mc->x[3] = 0x1234; u->mc->v[5] = 77; u->mc->pc += 4; }
static void h_alt(int s, struct si *i, struct uctx *u) { hits[s]++; u64 sp; __asm__("mov %0, sp" : "=r"(sp)); altsp = sp; (void)i; (void)u; }
static char alt[65536];
/* x8〜x28 (x16〜x18 を除く) と v0〜v31 に印を入れて svc か命令を 1 つ走らせ、全部が残っているか */
#define KEEP(insn) ({ u64 bad_ = 1; u64 r0_ = 0; __asm__ volatile( \
	"mov x9, #109\n mov x10, #110\n mov x11, #111\n mov x12, #112\n mov x13, #113\n mov x14, #114\n mov x15, #115\n mov x19, #119\n mov x20, #120\n mov x21, #121\n mov x22, #122\n mov x23, #123\n mov x24, #124\n mov x25, #125\n mov x26, #126\n mov x27, #127\n mov x28, #128\n" \
	"dup v0.2d, x9\n dup v8.2d, x10\n dup v15.2d, x11\n dup v20.2d, x12\n dup v31.2d, x13\n cmp x9, x9\n" insn "\n cset x8, ne\n" \
	"sub x9, x9, #109\n orr x8, x8, x9\n sub x10, x10, #110\n orr x8, x8, x10\n sub x11, x11, #111\n orr x8, x8, x11\n sub x12, x12, #112\n orr x8, x8, x12\n sub x13, x13, #113\n orr x8, x8, x13\n sub x14, x14, #0x72\n orr x8, x8, x14\n" \
	"sub x15, x15, #115\n orr x8, x8, x15\n sub x19, x19, #119\n orr x8, x8, x19\n sub x20, x20, #120\n orr x8, x8, x20\n sub x21, x21, #121\n orr x8, x8, x21\n sub x22, x22, #122\n orr x8, x8, x22\n sub x23, x23, #123\n orr x8, x8, x23\n sub x24, x24, #124\n orr x8, x8, x24\n" \
	"sub x25, x25, #125\n orr x8, x8, x25\n sub x26, x26, #126\n orr x8, x8, x26\n sub x27, x27, #127\n orr x8, x8, x27\n sub x28, x28, #128\n orr x8, x8, x28\n" \
	"umov x9, v0.d[1]\n sub x9, x9, #109\n orr x8, x8, x9\n umov x9, v8.d[0]\n sub x9, x9, #110\n orr x8, x8, x9\n umov x9, v15.d[1]\n sub x9, x9, #111\n orr x8, x8, x9\n umov x9, v20.d[1]\n sub x9, x9, #112\n orr x8, x8, x9\n umov x9, v31.d[0]\n sub x9, x9, #113\n orr x8, x8, x9\n mov %0, x8\n mov %1, x0" \
	: "=r"(bad_), "=r"(r0_) : : "x0", "x1", "x2", "x3", "x4", "x5", "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "x19", "x20", "x21", "x22", "x23", "x24", "x25", "x26", "x27", "x28", "v0", "v5", "v8", "v15", "v20", "v31", "cc", "memory"); bad_ == 0; })
static u64 work(u64 n) { u64 x = 1; double d = 0; for (u64 i = 0; i < n; i++) { x = x * 6364136223846793005ul + 1442695040888963407ul; d += (double)(x >> 60); } return x ^ (u64)d; }
static void t_sig(void)
{
	pid = (int)sc(20, 0, 0, 0, 0, 0, 0).v;
	on(30, h_count, 0, 0);
	struct r r = sc(37, pid, 30, 1, 0, 0, 0); /* kill(自分, SIGUSR1) */
	ok("自分への kill でハンドラーが走り、kill は 0 を返す", hits[30] == 1 && !r.err && r.v == 0);
	/* 32 ビットの getpid の代わりに kill を、印を入れたレジスタで */
	static i64 a[2]; a[0] = pid; register i64 *pa __asm__("x7") = a; __asm__ volatile("" : : "r"(pa));
	int k = KEEP("ldr x0, [x7]\n mov x1, #30\n mov x2, #1\n mov x16, #37\n svc #0x80\n cmp x9, x9");
	ok("ハンドラーをまたいで、レジスタと NEON が残る", k && hits[30] == 2);
	on(11, h_skip, 0, 0);
	u64 x3; __uint128_t v5; __asm__ volatile("mov x3, #0\n movi v5.2d, #0\n mov x2, #0x10\n ldr x3, [x2]\n mov %0, x3\n str q5, [%1]" : "=r"(x3) : "r"(&v5) : "x2", "x3", "v5", "memory");
	ok("SIGSEGV: 番地が正しく、ハンドラーが変えた pc、x3、v5 で続く", hits[11] == 1 && faddr == 0x10 && x3 == 0x1234 && v5 == 77);
	k = KEEP("mov x2, #0x18\n str x9, [x2], #8\n sub x2, x2, #0x18\n cmp x2, #0");
	ok("SIGSEGV: 書き戻しのある命令は途中まで進まず、ほかのレジスタも残る", k && hits[11] == 2 && faddr == 0x18);
	on(4, h_skip, 0, 0); k = KEEP(".word 0x04200000\n cmp x9, x9"); ok("SIGILL を飛ばして続く", k && hits[4] == 1);
	on(5, h_skip, 0, 0); k = KEEP("brk #7\n cmp x9, x9"); ok("brk (SIGTRAP) を飛ばして続く", k && hits[5] == 1);
	hits[30] = 0; on(30, h_nest, 0, 0); on(31, h_nest, 0, 0); sc(37, pid, 30, 1, 0, 0, 0); ok("ハンドラーの中で別のシグナル", hits[30] == 1 && hits[31] == 1 && maxdepth == 2);
	volatile struct { void *sp; u64 size; i32 flags; } ss; ss.sp = alt; ss.size = sizeof alt; ss.flags = 0; sc(53, (i64)&ss, 0, 0, 0, 0, 0); on(31, h_alt, 1 /* SA_ONSTACK */, 0); sc(37, pid, 31, 1, 0, 0, 0);
	ok("sigaltstack の上で走る", altsp > (u64)alt && altsp < (u64)alt + sizeof alt); altsp = 0; sc(37, pid, 31, 1, 0, 0, 0); ok("sigaltstack: 2 回目も同じ所から", altsp > (u64)alt + 60000);
	/* syscall を呼ばない計算の途中に、1 ms ごとのタイマー */
	u64 want = work(3000000); on(14, h_count, 0, 0); hits[14] = 0; i64 it[4] = {0, 1000, 0, 1000}, z[4] = {0, 0, 0, 0}; sc(83, 0, (i64)it, 0, 0, 0, 0); u64 got = work(3000000); i64 t0 = now(); while (hits[14] < 20 && now() - t0 < 5000000000) work(1000); sc(83, 0, (i64)z, 0, 0, 0, 0);
	ok("走っている途中のタイマーのシグナル (20 回以上) で、計算の答えが変わらない", got == want && hits[14] >= 20);
	/* 待っている read */
	struct r p = sc(42, 0, 0, 0, 0, 0, 0); i64 one[4] = {0, 0, 0, 20000}; char ch = 0; sc(83, 0, (i64)one, 0, 0, 0, 0); r = sc(3, p.v, (i64)&ch, 1, 0, 0, 0); ok("待っている read は EINTR", r.err && r.v == 4);
	on(14, h_count, 2 /* SA_RESTART */, 0); int h0 = hits[14]; i64 rep[4] = {0, 5000, 0, 5000}; sc(83, 0, (i64)rep, 0, 0, 0, 0); struct r f = sc(2, 0, 0, 0, 0, 0, 0);
	if (f.v1 == 1) { i64 tv[2] = {0, 60000}; sc(93, 0, 0, 0, 0, (i64)tv, 0); sc(4, p.v1, (i64)"z", 1, 0, 0, 0); sc(1, 0, 0, 0, 0, 0, 0); }
	r = sc(3, p.v, (i64)&ch, 1, 0, 0, 0); sc(83, 0, (i64)z, 0, 0, 0, 0); ok("SA_RESTART なら read はやり直して読める", !r.err && r.v == 1 && ch == 'z' && hits[14] > h0); i32 st; sc(7, f.v, (i64)&st, 0, 0, 0, 0);
	/* マスク */
	u32 m = 1u << 29, om; on(30, h_count, 0, 0); hits[30] = 0; sc(48, 1, (i64)&m, (i64)&om, 0, 0, 0); sc(37, pid, 30, 1, 0, 0, 0); int before = hits[30]; sc(48, 2, (i64)&m, 0, 0, 0, 0); ok("sigprocmask で止めたシグナルが、外した時に届く", before == 0 && hits[30] == 1);
}

/* --- スレッド --- */
__attribute__((visibility("hidden"))) void spin_(u64 k);
#define NT 8
static char stk[NT][65536] __attribute__((aligned(16))); static char pth[NT][16384] __attribute__((aligned(64)));
static volatile int started, finished; static volatile u64 sum, tlsbad; static volatile int lock_;
static void body(u64 k)
{
	u64 tls; __asm__ volatile("mrs %0, tpidrro_el0" : "=r"(tls)); u64 mine = tls; __atomic_fetch_add(&started, 1, __ATOMIC_SEQ_CST);
	while (started < NT) sc(-59, 0, 0, 0, 0, 0, 0);
	u64 w = work(20000 + k); for (int i = 0; i < 2000; i++) {
		__atomic_fetch_add(&sum, 1, __ATOMIC_RELAXED);
		int z = 0; while (!__atomic_compare_exchange_n(&lock_, &z, 1, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) z = 0; static u64 plain; plain += 1; if (plain == NT * 2000) sum += 1000000; __atomic_store_n(&lock_, 0, __ATOMIC_RELEASE);
	}
	__asm__ volatile("mrs %0, tpidrro_el0" : "=r"(tls)); if (tls != mine || w != work(20000 + k)) __atomic_fetch_add(&tlsbad, 1, __ATOMIC_SEQ_CST);
}
__attribute__((used)) void thr_c(void *self, u32 port, void (*fn)(u64), u64 arg) { (void)self; fn(arg); __atomic_fetch_add(&finished, 1, __ATOMIC_SEQ_CST); sc(361, 0, 0, port, 0, 0, 0); for (;;) ; }
__attribute__((visibility("hidden"))) void thr_start(void);
__asm__(".p2align 2\n_thr_start:\n\tmov x29, #0\n\tmov x30, #0\n\tb _thr_c\n");
static void t_thr(void)
{
	struct r r = sc(366, (i64)thr_start, (i64)thr_start, 16384, 0, 0, 0); ok("bsdthread_register", !r.err);
	for (int round = 0; round < 3; round++) {
		started = finished = 0; sum = 0; int bad = 0;
		for (u64 k = 0; k < NT; k++) { r = sc(360, (i64)body, (i64)k, (i64)(stk[k] + 65536), (i64)pth[k], 0x01000000, 0); bad += r.err; }
		i64 t0 = now(); while (finished < NT && now() - t0 < 10000000000) sc(-59, 0, 0, 0, 0, 0, 0);
		if (round == 0) ok("スレッド 8 本を作る", !bad); if (finished < NT || tlsbad || sum != NT * 2000 + (round == 0 ? 1000000 : 0)) { ok("スレッドの足し算と鍵", 0); return; }
	}
	ok("8 本 × 3 回: 足し算、鍵、スレッドごとの TLS", 1);
	/* 1 本が syscall なしで走り続けている間に、ほかのスレッドから終わる (止める頼み) → プロセスの終わりで見る */
}

/* --- fork --- */
static int child(int how)
{
	struct r f; int k;
	k = KEEP("mov x16, #2\n svc #0x80\n mov x5, x1\n cmp x9, x9\n cbz x5, 1f\n mov x0, #0\n1:\n mov x6, x0"); register i64 v __asm__("x6"); __asm__ volatile("" : "=r"(v)); f.v = v;
	if (f.v == 0) { /* 子 */
		int good = k; if (how == 1) { char *volatile av[3]; av[0] = (char *)"/apple/a64first"; av[1] = (char *)"exec"; av[2] = 0; char *volatile ev[1]; ev[0] = 0; sc(59, (i64)av[0], (i64)av, (i64)ev, 0, 0, 0); good = 0; }
		if (how == 2) { for (;;) ; } sc(1, good ? 42 : 43, 0, 0, 0, 0, 0);
	}
	if (how == 2) { i64 tv[2] = {0, 30000}; sc(93, 0, 0, 0, 0, (i64)tv, 0); sc(37, f.v, 9, 1, 0, 0, 0); }
	i32 st = 0; struct r w = sc(7, f.v, (i64)&st, 0, 0, 0, 0); return k && w.v == f.v ? st : -1;
}
static void t_fork(void)
{
	int bad = 0; ok("fork: 親と子のどちらもレジスタと NEON が残り、子の終わりの値が届く", child(0) == 42 << 8);
	for (int i = 0; i < 10; i++) bad += child(0) != 42 << 8; ok("fork を続けて 10 回", !bad);
	ok("fork して exec (a64first が 7 で終わる)", child(1) == 7 << 8);
	ok("syscall を呼ばずに走り続ける子を kill -9 で止められる", child(2) == 9);
}

/* --- 自分でコードを書くプログラム (JIT の変換を捨てる道。段 5) --- */
static void wcode(volatile u32 *p, u32 v)
{
	*p = v; __asm__ volatile("dc cvau, %0\n\tdsb ish\n\tic ivau, %0\n\tdsb ish\n\tisb" : : "r"(p) : "memory");
}
static volatile u32 *cpage;
__attribute__((noinline)) static void patch_caller(void) { wcode(cpage + 2, 0x52800040); /* mov w0, #2 */ }
static void loop_body(u64 k) { ((void (*)(void))k)(); }
static void t_jit(void)
{
	struct r m = sc(197, 0, 65536, 7, 0x1002, -1, 0); if (m.err) m = sc(197, 0, 65536, 3, 0x1002, -1, 0); ok("コードを書く場所", !m.err); if (m.err) return;
	volatile u32 *p = cpage = (volatile u32 *)m.v; int bad = 0;
	for (u32 i = 0; i < 200; i++) { wcode(p + 1, 0xd65f03c0); wcode(p, 0x52800000 | i << 5); bad += ((u32 (*)(void))(u64)p)() != i; } ok("同じ番地のコードを 200 回書き換えて呼ぶ", !bad);
	/* 呼び出しの途中で、戻り先のコードを書き換える */
	wcode(p + 0, 0xa9bf7bfd); wcode(p + 1, 0xd63f0000); wcode(p + 2, 0x52800020); wcode(p + 3, 0xa8c17bfd); wcode(p + 4, 0xd65f03c0); u32 (*f)(void *) = (u32 (*)(void *))(u64)p;
	bad = 0; for (int i = 0; i < 50; i++) { wcode(p + 2, 0x52800020); bad += f((void *)patch_caller) != 2; } ok("戻り先のコードを、呼んだ先が書き換える", !bad);
	/* ほかのスレッドが回っている輪を、外から ret に替える */
	if (!pid) sc(366, (i64)thr_start, (i64)thr_start, 16384, 0, 0, 0); bad = 0;
	for (int i = 0; i < 20; i++) {
		wcode(p + 64, 0x91000400); wcode(p + 65, 0x17ffffff); finished = 0; struct r r = sc(360, (i64)loop_body, (i64)(p + 64), (i64)(stk[0] + 65536), (i64)pth[0], 0x01000000, 0); bad += r.err;
		i64 t0 = now(); while (now() - t0 < 3000000) sc(-59, 0, 0, 0, 0, 0, 0); bad += finished; wcode(p + 65, 0xd65f03c0); t0 = now(); while (!finished && now() - t0 < 3000000000) sc(-59, 0, 0, 0, 0, 0, 0); if (!finished) { bad = 99; break; }
	}
	ok("走っている輪を、ほかのスレッドから書き換えて抜けさせる 20 回", !bad);
	/* 外して貼り直した所 (新しいページなので IC IVAU は出さない) */
	bad = 0; for (u32 i = 0; i < 20; i++) { p[256] = 0x52800000 | i << 5; p[257] = 0xd65f03c0; bad += ((u32 (*)(void))(u64)(p + 256))() != i; sc(73, (i64)p, 65536, 0, 0, 0, 0); m = sc(197, (i64)p, 65536, 7, 0x1012, -1, 0); if (m.err) m = sc(197, (i64)p, 65536, 3, 0x1012, -1, 0); if (m.err) { bad = 99; break; } }
	ok("munmap して同じ番地に別のコード", !bad);
}

__attribute__((used)) int start_c(u64 *sp)
{
	i64 argc = (i64)sp[0]; char **argv = (char **)(sp + 1); const char *w = argc > 1 ? argv[1] : "";
	if (!*w || same(w, "sig")) t_sig(); if (!*w || same(w, "thr")) t_thr(); if (!*w || same(w, "fork")) t_fork(); if (!*w || same(w, "jit")) t_jit();
	if (same(w, "spin")) { sc(366, (i64)thr_start, (i64)thr_start, 16384, 0, 0, 0); started = NT; sc(360, (i64)spin_, 0, (i64)(stk[0] + 65536), (i64)pth[0], 0x01000000, 0); i64 tv[2] = {0, 30000}; sc(93, 0, 0, 0, 0, (i64)tv, 0); return 5; }
	put(ngs ? "a64: second NG\n" : "a64: second 全部 OK\n"); return ngs ? 1 : 7;
}
void spin_(u64 k) { for (;;) __asm__ volatile("" : : "r"(k)); }
__asm__(".globl _start\n.p2align 2\n_start:\n\tmov x0, sp\n\tand sp, x0, #-16\n\tmov x29, #0\n\tmov x30, #0\n\tbl _start_c\n\tmov x16, #1\n\tsvc #0x80\n\tbrk #1\n");