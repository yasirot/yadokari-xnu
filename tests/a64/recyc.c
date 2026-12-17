/*
 * arm64 の ydkproc の使い回しの試験 (src/ydkd-xnu/uproc.c の a64_reuse_work): 前のゲストのプロセスのものが、次のプロセスから見えないこと。
 *   recyc put   目印をレジスタ、スタック、メモリ、コードのページに置いて、そのまま終わる
 *   recyc look  目印を探す。JIT のコードは番地をそのままホストに渡すので、ydkproc の中のもの (変換したコード、帳簿、レジスタの置き場、ホストの
 *               スタック) も読める。固定の番地に前のメモリが残っていないかも見る
 *   recyc self  置いてから自分で探す (探し方が正しければ、必ず見つかる)
 *   recyc code N  固定の番地に N を返すコードを置いて呼ぶ (前の変換が残っていれば違う答えになる)
 *   recyc patch N 同じページに並べた 2 行 (128 バイト) の関数の、1 行だけを N 回書き換えて、その関数とほかの関数を、じかにと BL で呼ぶ (jit.c の inval_line)
 * libSystem に動的に結ぶ (build-dyn.sh)
 */
typedef unsigned int u32;
typedef unsigned long u64;
extern int printf(const char *, ...);
extern void *mmap(void *, u64, int, int, int, long);
extern int mprotect(void *, u64, int);
extern void sys_icache_invalidate(void *, u64);
extern int sigsetjmp(int *, int);
extern void siglongjmp(int *, int);
struct sa { void (*fn)(int); u32 mask; int flags; };
extern int sigaction(int, const struct sa *, struct sa *);
extern int strcmp(const char *, const char *);
extern int atoi(const char *);

#define FIXED 0x300000000ul
#define JIT 0x7e0000000000ul
static volatile u64 k1 = 0x1122334455667788ul, k2 = 0x99aabbccddeeff00ul, mask = 0xa5c3965a3c69f00ful; /* 目印そのものは、実行ファイルの中に置かない */
static int jb[64] __attribute__((aligned(16)));
static void on_fault(int s) { siglongjmp(jb, s); }

static u64 *map_fixed(void)
{
	u64 *p = mmap((void *)FIXED, 0x10000, 3, 0x1012, -1, 0); /* MAP_FIXED | MAP_ANON | MAP_PRIVATE */
	return p == (void *)FIXED ? p : 0;
}

/* 目印を全部の所に置く。quit なら、レジスタに入れたまま exit する */
static void put(int quit)
{
	volatile u64 stack[512];
	u64 a = k1 ^ mask, b = k2 ^ mask, *p = map_fixed();
	if (!p) {
		printf("recyc: NG mmap\n");
		return;
	}
	for (int i = 0; i < 512; i += 2)
		stack[i] = a, stack[i + 1] = b;
	for (int i = 0; i < 0x1000; i += 2) /* 前の 32 KB はデータ */
		p[i] = a, p[i + 1] = b;
	u32 *c = (u32 *)(p + 0x1000); /* 後ろは、後ろに目印の付いたコード */
	c[0] = 0x52800540; /* mov w0, #42 */
	c[1] = 0xd65f03c0; /* ret */
	((u64 *)c)[2] = a;
	((u64 *)c)[3] = b;
	mprotect(c, 0x8000, 5);
	sys_icache_invalidate(c, 64);
	if (((int (*)(void))c)() != 42)
		printf("recyc: NG code\n");
	/* 呼び出しの間もレジスタに入れておく (枠と cpu に写る) */
	__asm__ volatile(
	    "mov x19, %0\n mov x20, %1\n mov x21, %0\n mov x22, %1\n mov x23, %0\n mov x24, %1\n mov x25, %0\n mov x26, %1\n"
	    "fmov d0, %0\n mov v0.d[1], %1\n mov v8.16b, v0.16b\n mov v20.16b, v0.16b\n mov v31.16b, v0.16b\n"
	    "mov x16, #20\n svc #0x80\n"
	    "cbz %w2, 1f\n mov x0, #0\n mov x3, x19\n mov x4, x20\n mov x5, x19\n mov x16, #1\n svc #0x80\n 1:\n"
	    : : "r"(a), "r"(b), "r"(quit)
	    : "x0", "x1", "x3", "x4", "x5", "x16", "x19", "x20", "x21", "x22", "x23", "x24", "x25", "x26", "v0", "v8", "v20", "v31", "memory", "cc");
}

static volatile u64 at, pages;
static int scan(u64 lo, u64 hi, u64 skip, int once)
{
	volatile int n = 0;
	at = lo;
	while (at < hi) {
		if (sigsetjmp(jb, 1)) { /* 読めない: 次の塊へ */
			if (once)
				break;
			at = (at + skip) & ~(skip - 1);
			continue;
		}
		const volatile u64 *p = (const volatile u64 *)at;
		u64 a = k1 ^ mask, b = k2 ^ mask;
		for (int i = 0; i < 511; i++)
			if (p[i] == a && p[i + 1] == b) {
				n++;
				if (n <= 4)
					printf("recyc:   %#lx\n", at + 8ul * (u64)i);
			}
		pages++;
		at += 4096;
	}
	return n;
}

static int look(void)
{
	struct sa s = {on_fault, 0, 0};
	sigaction(11, &s, 0);
	sigaction(10, &s, 0);
	int low = scan(0x10000, 0xfffff000ul, 0x10000, 0); /* ydkproc のスタック、レジスタの置き場、ヒープ */
	u64 lp = pages;
	int code = scan(JIT, JIT + (1ul << 30), 4096, 1), meta = scan(JIT + (1ul << 30), JIT + (2ul << 30), 4096, 1);
	printf("recyc: 4GB の下 %d 個 (%lu ページ)、変換したコード %d 個、帳簿 %d 個 (%lu ページ)\n", low, lp, code, meta, pages - lp);
	return low + code + meta;
}

/* 1 行 (64 バイト) だけの書き換え。関数 k は a[k] + b[k] を返し、a は 1 行目、b は 2 行目の命令の中にある */
#define NF 64
static int patch(int n)
{
	static int a[NF], b[NF];
	u32 *c = (u32 *)map_fixed(), *call = c + 32 * NF;
	u64 r = 88172645463325252ul;
	int bad = 0;
	if (!c)
		return 2;
	for (int k = 0; k < NF; k++) {
		u32 *p = c + 32 * k;
		for (int i = 0; i < 32; i++)
			p[i] = 0xd503201f;
		p[0] = 0x52800000u;
		p[17] = 0x11000000u;
		p[18] = 0xd65f03c0;
		call[4 * k] = 0xa9bf7bfd;
		call[4 * k + 1] = 0x94000000u | ((u32)(p - (call + 4 * k + 1)) & 0x3ffffff);
		call[4 * k + 2] = 0xa8c17bfd;
		call[4 * k + 3] = 0xd65f03c0;
	}
	mprotect(c, 0x10000, 5);
	sys_icache_invalidate(c, 0x4000);
	for (int i = 0; i < n; i++) {
		r ^= r << 13, r ^= r >> 7, r ^= r << 17;
		int k = (int)(r % NF), v = (int)(r >> 20 & 0xfff), second = (int)(r >> 40 & 1);
		u32 *p = c + 32 * k + (second ? 17 : 0);
		mprotect(c, 0x10000, 3);
		if (second)
			b[k] = v, *p = 0x11000000u | (u32)v << 10;
		else
			a[k] = v, *p = 0x52800000u | (u32)v << 5;
		mprotect(c, 0x10000, 5);
		sys_icache_invalidate(p, 4);
		for (int j = 0; j < 6; j++) {
			int q = j < 2 ? k : (int)((r >> (8 * j)) % NF);
			int got = j & 1 ? ((int (*)(void))(call + 4 * q))() : ((int (*)(void))(c + 32 * q))();
			if (got != a[q] + b[q] && bad++ < 5)
				printf("recyc: patch NG (%d 回目、関数 %d: %d のはずが %d)\n", i, q, a[q] + b[q], got);
		}
	}
	printf("recyc: patch %s (%d 回、違い %d)\n", bad ? "NG" : "OK", n, bad);
	return bad != 0;
}

int main(int argc, char **argv)
{
	const char *m = argc > 1 ? argv[1] : "";
	if (!strcmp(m, "put"))
		put(1);
	if (!strcmp(m, "self")) {
		put(0);
		int n = look();
		printf("recyc: self %s\n", n > 0 ? "OK (見つかる)" : "NG (探せていない)");
		return n <= 0;
	}
	if (!strcmp(m, "look")) {
		struct sa s = {on_fault, 0, 0};
		sigaction(11, &s, 0);
		sigaction(10, &s, 0);
		volatile int bad = 0;
		for (volatile int i = 0; i < 16; i++)
			if (!sigsetjmp(jb, 1)) {
				(void)*(volatile u64 *)(FIXED + 4096ul * (u64)i);
				bad++; /* 置いていない番地が読めた */
			}
		int n = look();
		printf("recyc: look %s (残っていた目印 %d、読めてしまったページ %d)\n", n || bad ? "NG" : "OK", n, bad);
		return n || bad;
	}
	if (!strcmp(m, "patch"))
		return patch(argc > 2 ? atoi(argv[2]) : 5000);
	if (!strcmp(m, "code")) {
		int want = atoi(argv[2]);
		u32 *c = (u32 *)map_fixed();
		if (!c)
			return 2;
		c[0] = 0x52800000u | (u32)want << 5;
		c[1] = 0xd65f03c0;
		mprotect(c, 0x10000, 5);
		sys_icache_invalidate(c, 8);
		int got = ((int (*)(void))c)();
		if (got != want)
			printf("recyc: code NG (%d のはずが %d)\n", want, got);
		return got != want;
	}
	return 0;
}
