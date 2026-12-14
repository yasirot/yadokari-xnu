/*
 * SPDX-License-Identifier: MIT
 *
 * cpuload: 並べたプロセスで同じ操作を回し、ゲストの 1 操作あたりにホストの CPU をどれだけ使うかを測る (todo の simcpu、12-13)。
 * iPad の起動のような「たくさんのプロセスが同時にフォルトと短い syscall を出す」負荷を、macOS を起こさずに作る。
 * ubench と同じく Mac で作り (README.txt)、run-guest.ps1 の形 (busybox の RAM ディスク) で走らせる。本物の Mac でも同じ行で
 * 走らせ、子の user + sys (getrusage) を 1 操作あたりの CPU の比べる元にする。
 *
 *   cpuload <種類> <プロセスの数> <1 プロセスの回数> [ファイル]
 *   種類:
 *     anon     1 回 = 1 MB の無名メモリを mmap して 256 ページに書き、munmap (操作 = フォルト 256 回)
 *     file     1 回 = ファイルの頭 1 MB を MAP_PRIVATE で読むだけに写して 256 ページを読み、munmap (ページキャッシュに居るページの
 *              読みのフォルト 256 回)。ファイルは引数 (既定 /tmp/cpuload.dat を 4 MB 作る)
 *     cow      1 回 = file と同じ写しを PROT_READ|PROT_WRITE にして 256 ページに書く (私的な写しへの書きのフォルト 256 回)
 *     sys      1 回 = getppid を 1 回、間に約 0.3 µs の計算 (syscall の間が短い時の往復)
 *     gap      1 回 = getppid を 1 回、間に約 100 µs の計算 (syscall の間にユーザーのコードが長く走る形)
 *     pingpong 1 回 = 2 本のスレッドの間で条件変数を 1 往復 (ulock の待ちと起こし)
 *   出すもの: 「cpuload: 種類 プロセス数 操作の数 壁時計 ms 子の user ms 子の sys ms 1 操作の壁 µs 1 操作の CPU µs」
 */
#ifndef CPULOAD_NOSDK
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <unistd.h>
#else
/*
 * SDK の無い所 (Windows の MSYS2 の clang と ld64.lld。build-cpuload.sh) で作る時の宣言。値は macOS の x86_64 の SDK と同じ
 */
typedef unsigned long size_t;
typedef long ssize_t;
typedef long off_t;
typedef int pid_t;
typedef unsigned long long uint64_t;
struct timeval {
	long tv_sec;
	int tv_usec;
};
struct rusage {
	struct timeval ru_utime, ru_stime;
	long rest[14];
};
typedef struct {
	long sig;
	char opaque[56];
} pthread_mutex_t;
typedef struct {
	long sig;
	char opaque[40];
} pthread_cond_t;
typedef struct _opaque_pthread_t *pthread_t;
#define PTHREAD_MUTEX_INITIALIZER {0x32AAABA7, {0}}
#define PTHREAD_COND_INITIALIZER {0x3CB0B1BB, {0}}
#define NULL ((void *)0)
#define PROT_READ 1
#define PROT_WRITE 2
#define MAP_PRIVATE 0x2
#define MAP_ANON 0x1000
#define MAP_FAILED ((void *)-1)
#define O_RDONLY 0
#define O_RDWR 2
#define O_CREAT 0x200
#define O_TRUNC 0x400
#define RUSAGE_CHILDREN (-1)
#define WIFEXITED(s) (((s) & 0177) == 0)
#define WEXITSTATUS(s) (((s) >> 8) & 0xff)
int snprintf(char *, size_t, const char *, ...);
int strcmp(const char *, const char *);
size_t strlen(const char *);
void *memset(void *, int, size_t);
long atol(const char *);
int atoi(const char *);
int open(const char *, int, ...);
int close(int);
ssize_t write(int, const void *, size_t);
void *mmap(void *, size_t, int, int, int, off_t);
int munmap(void *, size_t);
pid_t fork(void);
pid_t wait(int *);
int getrusage(int, struct rusage *);
int gettimeofday(struct timeval *, void *);
pid_t getppid(void);
void _exit(int) __attribute__((noreturn));
int pthread_create(pthread_t *, const void *, void *(*)(void *), void *);
int pthread_join(pthread_t, void **);
int pthread_mutex_lock(pthread_mutex_t *);
int pthread_mutex_unlock(pthread_mutex_t *);
int pthread_cond_wait(pthread_cond_t *, pthread_mutex_t *);
int pthread_cond_signal(pthread_cond_t *);
#endif

/* stdio を使わずに 1 行出す (SDK なしの時も同じ道) */
#define say(...)                                                    \
	do {                                                            \
		char say_b[512];                                            \
		int say_n = snprintf(say_b, sizeof say_b, __VA_ARGS__);     \
		if (say_n > 0)                                              \
			(void)!write(1, say_b, (size_t)say_n);                  \
	} while (0)

#define MB (1024 * 1024)
#define PG 4096

static double now_us(void)
{
	struct timeval tv;
	gettimeofday(&tv, NULL);
	return tv.tv_sec * 1e6 + tv.tv_usec;
}

static volatile uint64_t sink;

static void spin_work(int n)
{
	uint64_t x = sink;
	for (int i = 0; i < n; i++)
		x = x * 6364136223846793005ull + 1442695040888963407ull;
	sink = x;
}

static void w_anon(long iters)
{
	for (long i = 0; i < iters; i++) {
		char *p = mmap(NULL, MB, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
		if (p == MAP_FAILED)
			_exit(2);
		for (int o = 0; o < MB; o += PG)
			p[o] = 1;
		munmap(p, MB);
	}
}

static void w_file(long iters, const char *path, int write)
{
	int fd = open(path, O_RDONLY);
	if (fd < 0)
		_exit(3);
	for (long i = 0; i < iters; i++) {
		char *p = mmap(NULL, MB, write ? PROT_READ | PROT_WRITE : PROT_READ, MAP_PRIVATE, fd, 0);
		if (p == MAP_FAILED)
			_exit(4);
		uint64_t s = 0;
		for (int o = 0; o < MB; o += PG) {
			if (write)
				p[o] = 1;
			else
				s += (unsigned char)p[o];
		}
		sink += s;
		munmap(p, MB);
	}
	close(fd);
}

static void w_sys(long iters)
{
	for (long i = 0; i < iters; i++) {
		getppid();
		spin_work(200);
	}
}

/* 1 回 = getppid を 1 回、間に約 100 µs の計算 (syscall の間にユーザーのコードが長く走る、ふつうのアプリの形) */
static void w_gap(long iters)
{
	for (long i = 0; i < iters; i++) {
		getppid();
		spin_work(66000);
	}
}

static pthread_mutex_t pm = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t pc = PTHREAD_COND_INITIALIZER;
static long turn, pp_iters;

static void *pp_other(void *arg)
{
	(void)arg;
	pthread_mutex_lock(&pm);
	for (long i = 0; i < pp_iters; i++) {
		while (turn != 1)
			pthread_cond_wait(&pc, &pm);
		turn = 0;
		pthread_cond_signal(&pc);
	}
	pthread_mutex_unlock(&pm);
	return NULL;
}

static void w_pingpong(long iters)
{
	pthread_t t;
	pp_iters = iters;
	pthread_create(&t, NULL, pp_other, NULL);
	pthread_mutex_lock(&pm);
	for (long i = 0; i < iters; i++) {
		turn = 1;
		pthread_cond_signal(&pc);
		while (turn != 0)
			pthread_cond_wait(&pc, &pm);
	}
	pthread_mutex_unlock(&pm);
	pthread_join(t, NULL);
}

int main(int argc, char **argv)
{
	if (argc < 4) {
		say("cpuload <anon|file|cow|sys|pingpong> <nproc> <iters> [file]\n");
		return 1;
	}
	const char *kind = argv[1];
	int np = atoi(argv[2]);
	long iters = atol(argv[3]);
	const char *path = argc > 4 ? argv[4] : "/tmp/cpuload.dat";
	long per = !strcmp(kind, "anon") || !strcmp(kind, "file") || !strcmp(kind, "cow") ? MB / PG : 1;
	if ((!strcmp(kind, "file") || !strcmp(kind, "cow")) && argc <= 4) {
		int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
		if (fd < 0) {
			say("cpuload: %s を作れない\n", path);
			return 1;
		}
		static char buf[MB];
		memset(buf, 0x5a, sizeof buf);
		for (int i = 0; i < 4; i++)
			if (write(fd, buf, sizeof buf) != (ssize_t)sizeof buf)
				return 1;
		close(fd);
		/* 1 回読んでページキャッシュに置く */
		w_file(1, path, 0);
	}
	/* 始めの印 (ホストの台本 exp/stage3/cpuload-run.ps1 がここから終わりの行までの CPU を測る) */
	say("cpuload-start: %s %d %ld\n", kind, np, iters);
	double t0 = now_us();
	for (int i = 0; i < np; i++) {
		pid_t p = fork();
		if (p == 0) {
			if (!strcmp(kind, "anon"))
				w_anon(iters);
			else if (!strcmp(kind, "file"))
				w_file(iters, path, 0);
			else if (!strcmp(kind, "cow"))
				w_file(iters, path, 1);
			else if (!strcmp(kind, "sys"))
				w_sys(iters);
			else if (!strcmp(kind, "gap"))
				w_gap(iters);
			else if (!strcmp(kind, "pingpong"))
				w_pingpong(iters);
			_exit(0);
		}
		if (p < 0) {
			say("cpuload: fork が失敗\n");
			return 1;
		}
	}
	int bad = 0, st;
	while (wait(&st) > 0)
		bad += !WIFEXITED(st) || WEXITSTATUS(st) != 0;
	double wall = now_us() - t0;
	struct rusage ru;
	getrusage(RUSAGE_CHILDREN, &ru);
	double u = ru.ru_utime.tv_sec * 1e3 + ru.ru_utime.tv_usec / 1e3, s = ru.ru_stime.tv_sec * 1e3 + ru.ru_stime.tv_usec / 1e3;
	double ops = (double)np * iters * per;
	say("cpuload: %s %d %.0f %.1f %.1f %.1f %.3f %.3f%s\n", kind, np, ops, wall / 1e3, u, s, wall / ops * np, (u + s) * 1e3 / ops,
	    bad ? " (子が失敗)" : "");
	return 0;
}
