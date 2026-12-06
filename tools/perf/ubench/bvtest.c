/*
 * SPDX-License-Identifier: MIT
 *
 * 64KB のビュー (ydkd-xnu の YDK_BIGVIEW=1 と起動の引数 ydk_contig=1。internal/design/perf-3.md の 21) の、割る道と外す道の
 * 中身の確かめ。0 埋めの先置きで続きの物理ページになる大きさ (4MB) を書いてから、塊の一部だけの munmap、ビューの中の
 * 1 ページの保護の変更 (読むだけ、実行できる)、fork の後の親と子の書き込み、2 本のスレッドの続けての書き込みをして、
 * どのページも自分の模様のままかを読み比べる。ゲストが違うページを見ていれば「ずれ」を出す。
 *   bvtest            結果は「bvtest: OK」か「bvtest: NG ...」
 * 作り (Mac で): clang -O2 -Wall -arch x86_64 -mmacosx-version-min=11.0 -o bvtest bvtest.c
 * ゲストでは run-guest.ps1 の -Bin に、この実行ファイルを ubench の名前で置いたディレクトリを渡す
 */
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#define PG 4096ul
#define LEN (4ul << 20)
#define NP (LEN / PG)

static int bad;

static uint64_t pat(uint64_t tag, uint64_t i, uint64_t k)
{
	return (tag << 48) ^ (i << 16) ^ k ^ 0x5a5a5a5a5a5aull;
}

static void fill(volatile uint64_t *p, uint64_t tag, uint64_t from, uint64_t to)
{
	for (uint64_t i = from; i < to; i++)
		for (uint64_t k = 0; k < PG / 8; k += 64) /* ページあたり 8 語 */
			p[i * (PG / 8) + k] = pat(tag, i, k);
}

static int check(const char *what, volatile uint64_t *p, uint64_t tag, uint64_t from, uint64_t to, uint64_t skip_lo,
		 uint64_t skip_hi)
{
	int n = 0;
	for (uint64_t i = from; i < to; i++) {
		if (i >= skip_lo && i < skip_hi)
			continue;
		for (uint64_t k = 0; k < PG / 8; k += 64) {
			uint64_t v = p[i * (PG / 8) + k], w = pat(tag, i, k);
			if (v != w) {
				if (n++ < 4)
					printf("bvtest: ずれ (%s) ページ %llu +%llu: %#llx (期待 %#llx)\n", what, (unsigned long long)i,
					       (unsigned long long)(k * 8), (unsigned long long)v, (unsigned long long)w);
				break;
			}
		}
	}
	if (n)
		bad++;
	return n;
}

static volatile uint64_t *anon(void)
{
	void *p = mmap(NULL, LEN, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
	if (p == MAP_FAILED) {
		perror("mmap");
		exit(2);
	}
	return p;
}

struct half {
	volatile uint64_t *p;
	uint64_t tag, from, to;
};

/*
 * 落ちる道 (続きのページの席の後始末の確かめ。internal/design/perf-3.md の 25): 4MB を頭から続けて書き、64KB の境の
 * ページを PROT_NONE にしておく。書き込みがそこに来ると、トラップの道の前に席を取ったまま vm_fault が失敗する
 */
static sigjmp_buf jb;
static volatile int segv_n;

static void on_segv(int sig)
{
	(void)sig;
	segv_n++;
	siglongjmp(jb, 1);
}

static volatile uint64_t *guarded(uint64_t *guard_pg)
{
	volatile uint64_t *p = anon();
	uint64_t g = (((uintptr_t)p + 0x100000) & ~0xffffull) - (uintptr_t)p; /* 頭から 1MB あたりの 64KB の境 */
	mprotect((void *)((uintptr_t)p + g), PG, PROT_NONE);
	*guard_pg = g / PG;
	return p;
}

static void *writer(void *a)
{
	struct half *h = a;
	fill(h->p, h->tag, h->from, h->to);
	return NULL;
}

int main(void)
{
	setvbuf(stdout, NULL, _IONBF, 0);
	printf("bvtest: start\n");
	/* 1. 書いて読む (続きの物理ページと 64KB のビューになるはず) */
	volatile uint64_t *a = anon();
	fill(a, 1, 0, NP);
	check("書いた直後", a, 1, 0, NP, 0, 0);

	/* 2. 塊の途中の 4KB だけ munmap (ほかの 15 枚は 4KB のビューに割れる) */
	munmap((void *)((uintptr_t)a + 0x23000), PG);
	check("途中の 4KB を外した後", a, 1, 0, NP, 0x23, 0x24);

	/* 3. 塊をまたぐ範囲の munmap */
	munmap((void *)((uintptr_t)a + 0x58000), 0x30000);
	check("塊をまたいで外した後", a, 1, 0, 0x58, 0x23, 0x24);
	check("塊をまたいで外した後 (2)", a, 1, 0x88, NP, 0, 0);

	/* 4. 1 ページを読むだけにして戻す (ビューの中の保護だけ変える) */
	mprotect((void *)((uintptr_t)a + 0x105000), PG, PROT_READ);
	check("読むだけにした後", a, 1, 0x100, 0x110, 0, 0);
	mprotect((void *)((uintptr_t)a + 0x105000), PG, PROT_READ | PROT_WRITE);
	fill(a, 3, 0x105, 0x106);
	check("戻して書いた後", a, 3, 0x105, 0x106, 0, 0);
	check("戻して書いた後 (隣)", a, 1, 0x100, 0x110, 0x105, 0x106);

	/* 5. 1 ページを実行できる保護にして戻す (上げられなければ割る道) */
	mprotect((void *)((uintptr_t)a + 0x205000), PG, PROT_READ | PROT_EXEC);
	check("実行できる保護の後", a, 1, 0x200, 0x210, 0, 0);
	mprotect((void *)((uintptr_t)a + 0x205000), PG, PROT_READ | PROT_WRITE);
	fill(a, 4, 0x205, 0x206);
	check("戻して書いた後 (実行)", a, 4, 0x205, 0x206, 0, 0);
	check("戻して書いた後 (実行、隣)", a, 1, 0x200, 0x210, 0x205, 0x206);

	/* 6. fork: 子が書いて自分の中身を見る、親は子の後も自分の中身のまま */
	volatile uint64_t *b = anon();
	fill(b, 5, 0, NP);
	pid_t pid = fork();
	if (pid == 0) {
		fill(b, 6, 0x300, 0x340);
		int n = check("子が書いた後", b, 6, 0x300, 0x340, 0, 0) + check("子 (書いていない所)", b, 5, 0, 0x300, 0, 0);
		_exit(n ? 1 : 0);
	}
	int st = 0;
	waitpid(pid, &st, 0);
	if (!WIFEXITED(st) || WEXITSTATUS(st) != 0) {
		printf("bvtest: 子が NG (%#x)\n", st);
		bad++;
	}
	check("子の後の親", b, 5, 0, NP, 0, 0);
	fill(b, 7, 0x310, 0x320); /* 親の写しの書き込み */
	check("親が書いた後", b, 7, 0x310, 0x320, 0, 0);
	check("親が書いた後 (隣)", b, 5, 0x300, 0x340, 0x310, 0x320);

	/* 7. 2 本のスレッドが同じ領域の前と後ろを続けて書く */
	volatile uint64_t *c = anon();
	struct half h1 = {c, 8, 0, NP / 2}, h2 = {c, 8, NP / 2, NP};
	pthread_t t1, t2;
	pthread_create(&t1, NULL, writer, &h1);
	pthread_create(&t2, NULL, writer, &h2);
	pthread_join(t1, NULL);
	pthread_join(t2, NULL);
	check("2 本のスレッド", c, 8, 0, NP, 0, 0);

	/* 8. 全部外して、同じ番地にもう一度 (外した跡の 64KB の placeholder に置き直す) */
	munmap((void *)c, LEN);
	volatile uint64_t *d = anon();
	fill(d, 9, 0, NP);
	check("外して置き直した後", d, 9, 0, NP, 0, 0);

	/*
	 * 8b. 64KB の倍数のビュー (YDK_BIGVIEW=2 と ydk_bigrun=1。先置きの窓 1 つ分) の途中の 64KB だけを外す、ビューの途中から
	 * 外へまたがって外す、1 ページだけ外す
	 */
	volatile uint64_t *m = anon();
	fill(m, 13, 0, NP);
	uint64_t m0 = ((((uintptr_t)m + 0xffff) & ~0xffffull) - (uintptr_t)m) / PG; /* 頭から最初の 64KB の境のページ */
	uint64_t c1 = m0 + 0x230, c2 = m0 + 0x2d8, c3 = m0 + 0x345;
	munmap((void *)((uintptr_t)m + c1 * PG), 0x10000);
	check("ビューの途中の 64KB を外した後", m, 13, 0, NP, c1, c1 + 16);
	munmap((void *)((uintptr_t)m + c2 * PG), 0x58000);
	check("ビューの途中から外へ外した後", m, 13, 0, c2, c1, c1 + 16);
	check("ビューの途中から外へ外した後 (2)", m, 13, c2 + 0x58, NP, 0, 0);
	munmap((void *)((uintptr_t)m + c3 * PG), PG);
	check("1 ページ外した後", m, 13, c2 + 0x58, NP, c3, c3 + 1);
	fill(m, 14, 0x100, 0x180); /* 割った後の書き込み */
	check("割った後に書いた", m, 14, 0x100, 0x180, 0, 0);

	/*
	 * 8c. fork の後、親の 2 本のスレッドが同じ大きいビューの別の塊に書く (親の写しは読むだけ。64KB に戻す道で、読むだけの
	 * ページを一時でも書ける保護で置けば、子と分け合うページに書いてしまう)。子は待ってから、元の模様のままかを見る
	 */
	volatile uint64_t *q = anon();
	fill(q, 15, 0, NP);
	uint64_t q0 = ((((uintptr_t)q + 0xffff) & ~0xffffull) - (uintptr_t)q) / PG;
	pid = fork();
	if (pid == 0) {
		usleep(300000);
		int n = check("子 (親の 2 本が書いた後)", q, 15, 0, NP, 0, 0);
		_exit(n ? 1 : 0);
	}
	struct half w1 = {q, 16, q0 + 0x120, q0 + 0x128}, w2 = {q, 16, q0 + 0x150, q0 + 0x158};
	pthread_t t3, t4;
	pthread_create(&t3, NULL, writer, &w1);
	pthread_create(&t4, NULL, writer, &w2);
	pthread_join(t3, NULL);
	pthread_join(t4, NULL);
	check("親の 2 本が書いた (1)", q, 16, q0 + 0x120, q0 + 0x128, 0, 0);
	check("親の 2 本が書いた (2)", q, 16, q0 + 0x150, q0 + 0x158, 0, 0);
	check("親の 2 本が書いた (隣)", q, 15, q0 + 0x100, q0 + 0x150, q0 + 0x120, q0 + 0x128);
	check("親の 2 本が書いた (隣 2)", q, 15, q0 + 0x158, q0 + 0x180, 0, 0);
	st = 0;
	waitpid(pid, &st, 0);
	if (!WIFEXITED(st) || WEXITSTATUS(st) != 0) {
		printf("bvtest: 子が NG (親の 2 本の後、%#x)\n", st);
		bad++;
	}

	/* 9. 落ちる道 (a): 続けて書いて PROT_NONE の 64KB の境で SIGSEGV、ハンドラから戻って先を書く */
	signal(SIGSEGV, on_segv);
	signal(SIGBUS, on_segv);
	uint64_t gp = 0;
	volatile uint64_t *e = guarded(&gp);
	if (sigsetjmp(jb, 1) == 0)
		fill(e, 10, 0, NP); /* gp で落ちる */
	if (segv_n != 1) {
		printf("bvtest: PROT_NONE で落ちなかった (%d)\n", segv_n);
		bad++;
	}
	fill(e, 10, gp + 1, NP);
	check("落ちた後の前", e, 10, 0, gp, 0, 0);
	check("落ちた後の先", e, 10, gp + 1, NP, 0, 0);
	signal(SIGSEGV, SIG_DFL);
	signal(SIGBUS, SIG_DFL);

	/* 10. 落ちる道 (b): fork した子が同じ形で落ちて終わる (スレッドが消える時の後始末) */
	pid = fork();
	if (pid == 0) {
		uint64_t g2 = 0;
		volatile uint64_t *f = guarded(&g2);
		fill(f, 11, 0, NP); /* 落ちる */
		_exit(0);
	}
	st = 0;
	waitpid(pid, &st, 0);
	if (!WIFSIGNALED(st)) {
		printf("bvtest: 子が落ちなかった (%#x)\n", st);
		bad++;
	}

	/* 11. その後でまた 4MB を書いて読む (古い並びや止まった同期が残っていれば、ここでずれる) */
	volatile uint64_t *h = anon();
	fill(h, 12, 0, NP);
	check("落ちた後の 4MB", h, 12, 0, NP, 0, 0);

	printf(bad ? "bvtest: NG (%d)\n" : "bvtest: OK\n", bad);
	return bad ? 1 : 0;
}
