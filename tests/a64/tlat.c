/*
 * 待ちの正確さと、CPU が混んでいる時の画面のスレッドの遅れ (2026-12-25。YDK_IDLE_HIRES と YDK_UTHREAD_QOS の効き目を見る)。
 *   tlat sleep          nanosleep の行き過ぎ (µs) の分布
 *   tlat load <本数> <秒> 空回りのスレッドを <本数> 本 (QOS_CLASS_DEFAULT) 走らせた上で、画面と同じ組 (USER_INTERACTIVE) の 2 本が
 *                       パイプで 1 バイトを往復させる時間と、5 ms ごとに起きる遅れの分布
 */
#include <pthread.h>
#include <pthread/qos.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <mach/mach_time.h>

static double now(void)
{
	return (double)clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1000;
}
static int cmp(const void *a, const void *b)
{
	double x = *(const double *)a, y = *(const double *)b;
	return x < y ? -1 : x > y;
}
static void show(const char *what, double *v, int n)
{
	double s = 0;
	for (int k = 0; k < n; k++)
		s += v[k];
	qsort(v, (size_t)n, sizeof *v, cmp);
	printf("tlat: %-22s n %4d 平均 %8.1f p50 %8.1f p90 %8.1f p99 %8.1f 最大 %8.1f µs\n", what, n, s / n, v[n / 2], v[n * 9 / 10], v[n * 99 / 100], v[n - 1]);
}
static volatile int stop;
static void *hog(void *arg)
{
	volatile unsigned long x = (unsigned long)arg;
	while (!stop)
		for (int k = 0; k < 100000; k++)
			x = x * 6364136223846793005ul + 1;
	return NULL;
}
static int pa[2], pb[2];
static void *echo(void *arg)
{
	char c;
	(void)arg;
	while (read(pa[0], &c, 1) == 1 && c)
		write(pb[1], &c, 1);
	return NULL;
}
static double t_end;
/* 画面の 1 コマに見立てた計算 (約 4 ms) を 16.7 ms ごとにして、終わるまでの時間を見る */
static void *work(void *arg)
{
	static double v[2000];
	volatile unsigned long x = 1;
	int n = 0;
	(void)arg;
	while (n < 2000 && now() < t_end) {
		double t = now();
		for (int k = 0; k < 2500000; k++)
			x = x * 6364136223846793005ul + 1;
		v[n++] = now() - t;
		usleep(12000);
	}
	show("1 コマの計算", v, n);
	return NULL;
}
static void *ui(void *arg)
{
	static double lat[20000], late[20000];
	int n = 0;
	(void)arg;
	double next = now() + 5000;
	while (n < 20000 && now() < t_end) {
		double d = next - now();
		if (d > 0) {
			struct timespec ts = {0, (long)(d * 1000)};
			nanosleep(&ts, NULL);
		}
		double t = now();
		late[n] = t - next;
		char c = 1;
		write(pa[1], &c, 1);
		read(pb[0], &c, 1);
		lat[n++] = now() - t;
		next = now() + 5000;
	}
	char z = 0;
	write(pa[1], &z, 1);
	show("起きる遅れ (5 ms ごと)", late, n);
	show("パイプの往復", lat, n);
	return NULL;
}
int main(int argc, char **argv)
{
	setvbuf(stdout, NULL, _IOLBF, 0);
	if (argc > 1 && !strcmp(argv[1], "load")) {
		int n = argc > 2 ? atoi(argv[2]) : 24;
		double sec = argc > 3 ? atof(argv[3]) : 3;
		pthread_t h, u, e;
		pthread_attr_t a;
		pipe(pa);
		pipe(pb);
		pthread_attr_init(&a);
		pthread_attr_set_qos_class_np(&a, QOS_CLASS_DEFAULT, 0);
		for (int k = 0; k < n; k++)
			pthread_create(&h, &a, hog, (void *)(long)k);
		pthread_attr_set_qos_class_np(&a, QOS_CLASS_USER_INTERACTIVE, 0);
		usleep(200000);
		t_end = now() + sec * 1e6;
		pthread_create(&e, &a, echo, NULL);
		pthread_create(&u, &a, ui, NULL);
		pthread_join(u, NULL);
		t_end = now() + sec * 1e6;
		pthread_create(&u, &a, work, NULL);
		pthread_join(u, NULL);
		stop = 1;
		return 0;
	}
	static const int us[] = {100, 300, 700, 1200, 4000, 8333};
	static double v[400];
	for (unsigned q = 0; q < sizeof us / sizeof *us; q++) {
		int n = us[q] > 2000 ? 120 : 400;
		for (int k = 0; k < n; k++) {
			struct timespec ts = {0, us[q] * 1000};
			double t = now();
			nanosleep(&ts, NULL);
			v[k] = now() - t - us[q];
		}
		char nm[32];
		snprintf(nm, sizeof nm, "nanosleep %d µs", us[q]);
		show(nm, v, n);
	}
	return 0;
}
