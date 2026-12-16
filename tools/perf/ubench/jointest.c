/*
 * SPDX-License-Identifier: MIT
 *
 * jointest: ubench の pthread_create_join では見えない 2 つを確かめる (12-16)。cpuload と同じく SDK なしで作る (build-jointest.sh)。
 *   join   新しいスレッドが T µs 計算してから終わる時の、終わり → pthread_join が戻るまでの遅れ (T = 0 / 50 / 200 / 1000)。終わりの
 *          知らせはカーネルが起こす (XNU の uthread_joiner_wake) ので、待ちを ydkproc の中で済ませる形 (YDK_ULOCK_LOCAL) で取りこぼすと
 *          見回りの間隔 (5 ms) だけ遅れる
 *   anchor 離れた 2MB の中で小さい領域を置いて返すのをくり返し (YDK_PT_ANCHOR=1 の錨が置かれる形)、その後 2MB を全部使う。
 *          新しい領域が 0 で始まり、書いた模様が残ることを確かめる。fork した子からも見る
 */
typedef unsigned long size_t;
typedef long off_t;
typedef unsigned long long uint64_t;
struct timeval {
	long tv_sec;
	int tv_usec;
};
typedef void *pthread_t;
int snprintf(char *, size_t, const char *, ...);
size_t strlen(const char *);
long write(int, const void *, size_t);
int gettimeofday(struct timeval *, void *);
int pthread_create(pthread_t *, const void *, void *(*)(void *), void *);
int pthread_join(pthread_t, void **);
void *mmap(void *, size_t, int, int, int, off_t);
int munmap(void *, size_t);
int fork(void);
int wait(int *);
void _exit(int) __attribute__((noreturn));
#define RW 3
#define ANON 0x1002       /* MAP_ANON | MAP_PRIVATE */
#define ANONFIX 0x1012    /* と MAP_FIXED */

static char ln[256];
#define OUT(...) (snprintf(ln, sizeof ln, __VA_ARGS__), (void)write(1, ln, strlen(ln)))

static double now(void)
{
	struct timeval t;
	gettimeofday(&t, 0);
	return (double)t.tv_sec * 1e6 + t.tv_usec;
}
static volatile double t_end;
static void *work(void *a)
{
	double t0 = now(), lim = (double)(long)a;
	while (now() - t0 < lim)
		;
	t_end = now();
	return a;
}
static void t_join(void)
{
	static const long T[] = {0, 50, 200, 1000};
	for (int k = 0; k < 4; k++) {
		double sum = 0, max = 0;
		int slow = 0, n = 400;
		for (int i = 0; i < n; i++) {
			pthread_t th;
			if (pthread_create(&th, 0, work, (void *)T[k])) {
				OUT("jointest: NG pthread_create\n");
				_exit(1);
			}
			pthread_join(th, 0);
			double d = now() - t_end;
			sum += d;
			if (d > max)
				max = d;
			slow += d > 1000;
		}
		OUT("jointest: join T=%ld us: 遅れ 平均 %.1f us、最大 %.0f us、1 ms 超え %d / %d\n", T[k], sum / n, max, slow, n);
	}
}
static int check(volatile unsigned char *p, size_t len, unsigned char v)
{
	int bad = 0;
	for (size_t o = 0; o < len; o += 512)
		bad += p[o] != v;
	return bad;
}
static void t_anchor(void)
{
	int bad = 0;
	for (int r = 0; r < 24; r++) {
		volatile unsigned char *b = (void *)(0x300000000000ull + (uint64_t)r * 0x40000000ull);
		/* 小さい領域を、場所を変えながら置いて返す (2MB が毎回空になる) */
		for (int i = 0; i < 60; i++) {
			volatile unsigned char *p = b + (uint64_t)((i * 7 + r) % 32) * 0x10000 + (uint64_t)(i % 5) * 0x1000;
			size_t len = (size_t)(1 + i % 9) * 0x1000;
			if (mmap((void *)p, len, RW, ANONFIX, -1, 0) != (void *)p) {
				OUT("jointest: NG mmap\n");
				_exit(1);
			}
			bad += check(p, len, 0);
			for (size_t o = 0; o < len; o += 512)
				p[o] = (unsigned char)(i + 1);
			bad += check(p, len, (unsigned char)(i + 1));
			munmap((void *)p, len);
		}
		/* 錨が置かれているはずの 2MB を全部使う */
		if (mmap((void *)b, 0x200000, RW, ANONFIX, -1, 0) != (void *)b) {
			OUT("jointest: NG mmap 2MB\n");
			_exit(1);
		}
		bad += check(b, 0x200000, 0);
		for (size_t o = 0; o < 0x200000; o += 512)
			b[o] = (unsigned char)(r + 0x40);
		bad += check(b, 0x200000, (unsigned char)(r + 0x40));
		if (r % 6 == 0) {
			int st = 0, pid = fork();
			if (pid == 0)
				_exit(check(b, 0x200000, (unsigned char)(r + 0x40)) != 0);
			wait(&st);
			bad += st != 0;
		}
		munmap((void *)b, 0x200000);
	}
	OUT("jointest: anchor %s (違い %d)\n", bad ? "NG" : "OK", bad);
}
int main(void)
{
	t_anchor();
	t_join();
	OUT("jointest: done\n");
	return 0;
}
