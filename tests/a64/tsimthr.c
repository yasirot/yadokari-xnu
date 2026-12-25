/*
 * SPDX-License-Identifier: MIT
 *
 * iOS シミュレーターの形 (platform 7) のプログラムが、共有領域を外した後にスレッドを次々に起こす試験 (2026-12-25)。新しいスレッドが、もう無い Mac の
 * 共有キャッシュの頭を読みに行くと、フォルトのやり直しが終わらず止まる (launchd_sim で 6.7 コアを使い続けた)。fork の子でも同じことをする
 *   sim.ps1 が、環境に A64_DYN=tsimthr の build-dyn.sh の物があれば走らせる
 */
#include <pthread/pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>
static void *run(void *a)
{
	char b[64];
	long k = (long)a, s = 0;
	for (int i = 0; i < 200; i++) {
		snprintf(b, sizeof b, "%ld:%d", k, i);
		s += strtol(strchr(b, ':') + 1, NULL, 10);
		void *p = calloc(1, (size_t)(i + 1) * 16);
		s += p ? 0 : 1;
		free(p);
		if (i % 50 == 0)
			usleep(200);
	}
	return (void *)s;
}
static int round1(const char *who)
{
	int bad = 0;
	for (int r = 0; r < 4; r++) {
		pthread_t t[8];
		for (long i = 0; i < 8; i++)
			bad += pthread_create(&t[i], NULL, run, (void *)i) != 0;
		for (int i = 0; i < 8; i++) {
			void *v = NULL;
			pthread_join(t[i], &v);
			bad += (long)v != 19900;
		}
	}
	printf("tsimthr: %s 外れ %d\n", who, bad);
	fflush(stdout);
	return bad;
}
/*
 * 最初のスレッドを終わらせた後に、たくさんのスレッドを起こす (launchd_sim の形)。終わったスレッドの使い回し待ちが 16 本を超えていると、枠 1 の Windows の
 * スレッドは本当に終わり、後で作り直される
 */
static void *spin(void *a)
{
	usleep(20000);
	return run(a);
}
static void crowd(void)
{
	pthread_t t[40];
	for (long i = 0; i < 40; i++)
		pthread_create(&t[i], NULL, spin, (void *)i);
	for (int i = 0; i < 40; i++)
		pthread_join(t[i], NULL);
}
static int g_bad;
static void *driver(void *a)
{
	(void)a;
	usleep(100000); /* 最初のスレッドが終わるのを待つ */
	crowd();
	crowd();
	void *p = NULL;
	posix_memalign(&p, 4096, 8192); /* まだ走っていないコードも */
	char b[64], *e = NULL;
	snprintf(b, sizeof b, "%.6f %s", strtod("3.25", &e), getenv("PATH") ? "a" : "b");
	g_bad += strncmp(b, "3.250000", 8) != 0;
	g_bad += round1("最初のスレッドの後");
	exit(g_bad != 0);
}
int main(void)
{
	alarm(20);
	int bad = round1("親");
	pid_t p = fork();
	if (!p) {
		alarm(20);
		_exit(round1("子") != 0);
	}
	int st = -1;
	waitpid(p, &st, 0);
	g_bad = bad || st;
	crowd();
	pthread_t d;
	pthread_create(&d, NULL, driver, NULL);
	pthread_exit(NULL);
}
