/*
 * SPDX-License-Identifier: MIT
 *
 * keeptest: 使い回した ydkproc に残した読むだけのビュー (起動の引数 ydk_keepro=1) から、古い中身や別のプロセスの中身が見えないか (12-16)。
 * 親は、読むだけの領域 (書いてから mprotect) と fork で読むだけになるページを持ち、回ごとに
 *   - 中身を書き換える (物理ページが COW で替わる)、同じ番地を外して別の中身で置き直す、外したままにする、保護を替える
 * のどれかをしてから fork する。子は全ページを読んで、今の回の値だけが見えることを確かめる。外した回は、子がその番地を
 * mmap(固定) して 0 で始まることを見る。ほかの親の子 (孫) も混ぜて、残したものの取り違えを起こりやすくする
 */
typedef unsigned long size_t;
typedef long off_t;
typedef unsigned long long uint64_t;
int snprintf(char *, size_t, const char *, ...);
size_t strlen(const char *);
long write(int, const void *, size_t);
void *mmap(void *, size_t, int, int, int, off_t);
int munmap(void *, size_t);
int mprotect(void *, size_t, int);
int fork(void);
int wait(int *);
void _exit(int) __attribute__((noreturn));
static char ln[256];
#define OUT(...) (snprintf(ln, sizeof ln, __VA_ARGS__), (void)write(1, ln, strlen(ln)))
#define NP 48
#define PG 4096ul
#define ANONFIX 0x1012

static void fill(volatile uint64_t *b, uint64_t tag)
{
	for (int i = 0; i < NP; i++)
		for (int k = 0; k < 512; k += 64)
			b[i * 512 + k] = tag * 1000 + (uint64_t)i;
}
static int look(volatile uint64_t *b, uint64_t tag)
{
	int bad = 0;
	for (int i = 0; i < NP; i++)
		for (int k = 0; k < 512; k += 64)
			bad += b[i * 512 + k] != tag * 1000 + (uint64_t)i;
	return bad;
}
/* 1 つの親の仕事。id ごとに違う値を同じ番地に置く */
static int run(uint64_t id, int rounds)
{
	volatile uint64_t *b = (void *)0x310000000000ull;
	int bad = 0;
	if (mmap((void *)b, NP * PG, 3, ANONFIX, -1, 0) != (void *)b)
		return 1000;
	uint64_t tag = id * 100000;
	fill(b, tag);
	mprotect((void *)b, NP * PG, 1);
	for (int r = 0; r < rounds; r++) {
		int act = (int)((r * 7 + (int)id) % 5), gone = 0;
		if (act == 1) { /* 書き換える */
			mprotect((void *)b, NP * PG, 3);
			fill(b, ++tag);
			mprotect((void *)b, NP * PG, 1);
		} else if (act == 2) { /* 外して別の中身で置き直す */
			munmap((void *)b, NP * PG);
			mmap((void *)b, NP * PG, 3, ANONFIX, -1, 0);
			fill(b, ++tag);
			mprotect((void *)b, NP * PG, 1);
		} else if (act == 3) { /* 外したまま fork する */
			munmap((void *)b, NP * PG);
			gone = 1;
		} else if (act == 4) { /* 書ける形のまま fork する (読むだけに下がる) */
			mprotect((void *)b, NP * PG, 3);
			fill(b, ++tag);
		}
		int st = 0, pid = fork();
		if (pid == 0) {
			int e = 0;
			if (gone) {
				if (mmap((void *)b, NP * PG, 3, ANONFIX, -1, 0) != (void *)b)
					_exit(2);
				for (int i = 0; i < NP * 512; i += 64)
					e |= b[i] != 0;
			} else {
				e = look(b, tag) != 0;
				if (!e && act == 4) { /* 子が書いても親に見えない */
					fill(b, tag + 7);
					e = look(b, tag + 7) != 0;
				}
			}
			_exit(e ? 1 : 0);
		}
		wait(&st);
		bad += st != 0;
		if (gone) {
			mmap((void *)b, NP * PG, 3, ANONFIX, -1, 0);
			for (int i = 0; i < NP * 512; i += 64)
				bad += b[i] != 0;
			fill(b, ++tag);
		} else {
			bad += look(b, tag) != 0;
		}
		mprotect((void *)b, NP * PG, 1);
	}
	munmap((void *)b, NP * PG);
	return bad;
}
int main(void)
{
	int bad = run(1, 120); /* 1 つの親が続けて fork する形 */
	OUT("keeptest: 親 1 つ: %s (違い %d)\n", bad ? "NG" : "OK", bad);
	/* 同じ番地に別の中身を持つ親を 6 つ並べて動かす (残したものが混ざりやすい) */
	int n = 0, sum = 0;
	for (int k = 0; k < 6; k++) {
		int pid = fork();
		if (pid == 0)
			_exit(run((uint64_t)k + 2, 80) != 0);
		n++;
	}
	while (n-- > 0) {
		int st = 0;
		wait(&st);
		sum += st != 0;
	}
	OUT("keeptest: 親 6 つ: %s (違いの出た親 %d)\n", sum ? "NG" : "OK", sum);
	return 0;
}
