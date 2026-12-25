/*
 * SPDX-License-Identifier: MIT
 *
 * プログラムの CPU 時間 (arch 層の ut_fold、パッチ 0070) の試験。カーネルから見えるプログラムの時間が、計算した分だけ増え、待っている間は
 * 増えないこと、ほかのプロセスから途中の分も見え、戻らないこと、CPU の忙しさが合うこと
 *   tcputime     行の頭が ok か NG。NG の数が終了コード
 *   tcputime off 起動の引数 ydk_utime=0 の時 (計算してもユーザーの時間が 0 のまま)
 */
#include <libproc.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <pthread/pthread.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int bad;
static double tick_ms;
static double wall(void) { return (double)mach_absolute_time() * tick_ms; }
static double tv(struct timeval t) { return t.tv_sec * 1e3 + t.tv_usec / 1e3; }
static void self(double *u, double *s) { struct rusage r; getrusage(RUSAGE_SELF, &r); *u = tv(r.ru_utime); *s = tv(r.ru_stime); }
static void ck(int ok, const char *what, double a, double b, double c)
{
	bad += !ok;
	printf("%s %s: %.1f %.1f %.1f\n", ok ? "ok " : "NG ", what, a, b, c);
	fflush(stdout);
}
static void spin(double ms) { volatile unsigned x = 0; double t = wall() + ms; while (wall() < t) for (int i = 0; i < 20000; i++) x += i; }
static void *spin_thr(void *a) { spin(*(double *)a); return NULL; }
static double child_ms(pid_t p, double *sys)
{
	struct rusage_info_v2 r;
	memset(&r, 0, sizeof r);
	if (proc_pid_rusage(p, RUSAGE_INFO_V2, (rusage_info_t *)&r) != 0) return -1;
	*sys = (double)r.ri_system_time * tick_ms;
	return (double)r.ri_user_time * tick_ms;
}
static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cv = PTHREAD_COND_INITIALIZER;

int main(int argc, char **argv)
{
	int off = argc > 1 && !strcmp(argv[1], "off");
	mach_timebase_info_data_t tb;
	mach_timebase_info(&tb);
	tick_ms = (double)tb.numer / tb.denom / 1e6;
	double u0, s0, u1, s1, t0, w;

	self(&u0, &s0); t0 = wall(); spin(400); w = wall() - t0; self(&u1, &s1);
	if (off) {
		ck(u1 - u0 < 20, "切った時は 0 のまま", w, u1 - u0, s1 - s0);
		return bad;
	}
	ck(u1 - u0 > w * .9 && u1 - u0 < w * 1.05 && s1 - s0 < w * .1, "計算 (壁時計、ユーザー、カーネル ms)", w, u1 - u0, s1 - s0);

	self(&u0, &s0); t0 = wall(); while (wall() - t0 < 300) for (int i = 0; i < 1000; i++) getppid(); w = wall() - t0; self(&u1, &s1);
	ck(u1 - u0 + s1 - s0 > w * .4 && u1 - u0 + s1 - s0 < w * 1.1, "syscall の続く時の合計は壁時計を超えない", w, u1 - u0, s1 - s0);

	self(&u0, &s0); t0 = wall(); usleep(200000);
	struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts); ts.tv_nsec += 200000000; if (ts.tv_nsec >= 1000000000) { ts.tv_nsec -= 1000000000; ts.tv_sec++; }
	pthread_mutex_lock(&mu); pthread_cond_timedwait(&cv, &mu, &ts); pthread_mutex_unlock(&mu);
	w = wall() - t0; self(&u1, &s1);
	ck(w > 380 && u1 - u0 + s1 - s0 < 10, "待っている間は増えない", w, u1 - u0, s1 - s0);

	/* 時間の時計 */
	double a = (double)clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID), p0 = (double)clock_gettime_nsec_np(CLOCK_PROCESS_CPUTIME_ID);
	double ms = 150; pthread_t th[2];
	pthread_create(&th[0], NULL, spin_thr, &ms); pthread_create(&th[1], NULL, spin_thr, &ms); spin(150);
	pthread_join(th[0], NULL); pthread_join(th[1], NULL);
	a = ((double)clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID) - a) / 1e6; p0 = ((double)clock_gettime_nsec_np(CLOCK_PROCESS_CPUTIME_ID) - p0) / 1e6;
	ck(a > 135 && a < 175 && p0 > 400 && p0 < 500, "CLOCK_THREAD_CPUTIME_ID と CLOCK_PROCESS_CPUTIME_ID (3 本)", a, p0, 0);

	/* ほかのプロセスから: 2 本が計算を続けている途中も見え、戻らない */
	mach_msg_type_number_t n = HOST_CPU_LOAD_INFO_COUNT; host_cpu_load_info_data_t l0, l1;
	mach_port_t host = mach_host_self();
	host_statistics(host, HOST_CPU_LOAD_INFO, (host_info_t)&l0, &n);
	double lt = wall();
	pid_t p = fork();
	if (p == 0) { double cms = 900; pthread_t q; pthread_create(&q, NULL, spin_thr, &cms); spin(900); pthread_join(q, NULL); for (;;) pause(); }
	double prev = 0, back = 0, maxgap = 0, sys = 0, v = 0, c0 = 0, tp = wall(), ct = 0;
	for (int i = 0; wall() - lt < 750; i++) {
		usleep(1000); v = child_ms(p, &sys); double now = wall();
		if (ct == 0 && now - lt > 100) { c0 = v; ct = now; }
		if (v < prev && prev - v > back) back = prev - v;
		if (v - prev - 2 * (now - tp) > maxgap) maxgap = v - prev - 2 * (now - tp);
		prev = v; tp = now;
	}
	double rate = (v - c0) / (tp - ct);
	ck(rate > 1.85 && rate < 2.1, "ほかのプロセスの途中の分 (壁時計の何倍、合計 ms、カーネル ms)", rate, v, sys);
	ck(back == 0 && maxgap < 5, "戻らない、飛ばない (ms)", back, maxgap, 0);
	host_statistics(host, HOST_CPU_LOAD_INFO, (host_info_t)&l1, &n); lt = wall() - lt;
	double du = (double)(l1.cpu_ticks[CPU_STATE_USER] - l0.cpu_ticks[CPU_STATE_USER]) * 10, ds = (double)(l1.cpu_ticks[CPU_STATE_SYSTEM] - l0.cpu_ticks[CPU_STATE_SYSTEM]) * 10,
	       di = (double)(l1.cpu_ticks[CPU_STATE_IDLE] - l0.cpu_ticks[CPU_STATE_IDLE]) * 10, nc = (double)sysconf(_SC_NPROCESSORS_ONLN);
	ck(du > lt * 1.5 && du < lt * 2.6 && du + ds + di < lt * nc * 1.1 && du + ds + di > lt * nc * .7, "CPU の忙しさ (ユーザー、カーネル、休み ms)", du, ds, di);
	usleep(400000); v = child_ms(p, &sys); usleep(200000); double v2 = child_ms(p, &sys);
	ck(v > 1700 && v < 1950 && v2 - v < 5, "計算が終われば止まる (合計、その後の増え ms)", v, v2 - v, 0);
	kill(p, SIGKILL); int st; struct rusage cr; wait4(p, &st, 0, &cr);
	ck(tv(cr.ru_utime) > 1700 && tv(cr.ru_utime) < 1950, "wait4 の子の時間", tv(cr.ru_utime), tv(cr.ru_stime), 0);
	printf("tcputime: NG %d\n", bad);
	return bad;
}
