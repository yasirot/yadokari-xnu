/*
 * SPDX-License-Identifier: MIT
 *
 * tforkcow: fork の後に、親と子の書き込みが混ざらないかを見る (2026-12-23)。fork で親のページを読むだけに戻す同期を、arch 層はまとめて流す
 * (user_ydk.c の fk_vas は 256 枚、arm64 が借りる fk_pool_vas は 1,024 枚。あふれたら 1 ページごと)。戻し損ねると、親が fork の直後に書いた
 * ものが子に見える。書いたページの数を、その上限の前後で変える
 *   A64_DYN=tforkcow bash tests/a64/build-dyn.sh
 */
typedef unsigned long size_t;
typedef unsigned long long uint64_t;
int snprintf(char *, size_t, const char *, ...);
size_t strlen(const char *);
long write(int, const void *, size_t);
void *mmap(void *, size_t, int, int, int, long long);
int munmap(void *, size_t);
int fork(void);
int waitpid(int, int *, int);
int usleep(unsigned);
void _exit(int) __attribute__((noreturn));

static char ln[256];
#define OUT(...) (snprintf(ln, sizeof ln, __VA_ARGS__), (void)write(1, ln, strlen(ln)))
#define PG 4096ul

static uint64_t pat(uint64_t who, uint64_t round, uint64_t i)
{
	return (who << 56) | (round << 32) | i;
}

/* 1 枚おきに置いて、隣のページとまとまらない形も作る (step 2) */
static long bad_pages(volatile char *b, long n, long step, uint64_t who, uint64_t round)
{
	long bad = 0;
	for (long i = 0; i < n; i++)
		bad += *(volatile uint64_t *)(b + i * step * PG) != pat(who, round, (uint64_t)i);
	return bad;
}

static void fill(volatile char *b, long n, long step, uint64_t who, uint64_t round)
{
	for (long i = 0; i < n; i++)
		*(volatile uint64_t *)(b + i * step * PG) = pat(who, round, (uint64_t)i);
}

int main(void)
{
	static const long sizes[] = {100, 200, 255, 256, 257, 300, 900, 1023, 1024, 1025, 1500, 3000};
	int fail = 0;
	for (unsigned k = 0; k < sizeof sizes / sizeof sizes[0]; k++)
		for (long step = 1; step <= 2; step++) {
			long n = sizes[k], cbad = 0, pbad = 0;
			volatile char *b = mmap(0, (size_t)(n * step) * PG, 3, 0x1002, -1, 0);
			if (b == (void *)-1l)
				_exit(9);
			fill(b, n, step, 1, 0);
			for (uint64_t r = 1; r <= 40; r++) {
				int pid = fork(), st = 0;
				if (pid < 0)
					_exit(8);
				if (pid == 0) {
					if (r & 1)
						usleep(1500); /* 親に先に書かせる */
					long x = bad_pages(b, n, step, 1, r - 1);
					fill(b, n, step, 2, r);
					x += bad_pages(b, n, step, 2, r);
					_exit(x > 0);
				}
				fill(b, n, step, 1, r); /* fork の直後に書く */
				if (waitpid(pid, &st, 0) != pid || st)
					cbad++;
				pbad += bad_pages(b, n, step, 1, r) > 0;
			}
			munmap((void *)b, (size_t)(n * step) * PG);
			if (cbad || pbad) {
				fail = 1;
				OUT("tforkcow: だめ %ld 枚 (間隔 %ld): 子で違った回 %ld、親で違った回 %ld\n", n, step, cbad, pbad);
			}
		}
	OUT("tforkcow: %s\n", fail ? "NG" : "OK");
	return fail;
}
