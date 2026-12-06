/* SPDX-License-Identifier: MIT */
/*
 * 本物の Mac で、Safari がページを開く時に WebContent のプロセスが使う CPU と、働き終わるまでの時間を測る (画面は見ない)。
 * ゲストの側の測り (exp/stage3/typing-run.ps1 の navT〜nav1。WebContent の CPU と主スレッドが働いている長さ) と並べるため。
 * 画面の「出そろうまで」の秒ではない (画面を写すには画面収録の許可が要る)。
 *
 *   cc -O2 -o pagecpu pagecpu.c
 *   ./pagecpu <URL> [回数 (既定 3)]
 *
 * - Safari が動いていたら何もしない (利用者の窓を閉じない)。1 回ごとに open -a Safari で起こして 8 秒待ち、
 *   open -a Safari <URL> の後 15 秒見て、SIGTERM で閉じる (前のタブを残さない。1 回目は冷たい回)
 * - 20 ms おきに、名前が com.apple.WebKit.WebContent / Networking / GPU と Safari のプロセスの CPU 時間 (proc_pid_rusage の
 *   user + system) を読み、URL を開いた時からの増えを足す。「働き終わる」は、WebContent の増えが直前の 0.5 秒で 50 ms を
 *   切った初めの時刻 (その 0.5 秒の頭)。同じ利用者のプロセスなので許可は要らない
 */
#include <libproc.h>
#include <mach/mach_time.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;

static double now_s(void)
{
	static mach_timebase_info_data_t tb;
	if (tb.denom == 0)
		mach_timebase_info(&tb);
	return (double)mach_absolute_time() * tb.numer / tb.denom / 1e9;
}

static double ticks_to_s(uint64_t t)
{
	static mach_timebase_info_data_t tb;
	if (tb.denom == 0)
		mach_timebase_info(&tb);
	return (double)t * tb.numer / tb.denom / 1e9;
}

enum { K_WEB, K_NET, K_GPU, K_SAFARI, K_N };
static const char *const knames[K_N] = {"com.apple.WebKit.WebContent", "com.apple.WebKit.Networking", "com.apple.WebKit.GPU", "Safari"};

/* 種類ごとの CPU 時間の合計 (秒)。user と system を分けて */
static void sample(double user[K_N], double sys[K_N], int count[K_N])
{
	static pid_t pids[8192];
	memset(user, 0, sizeof(double) * K_N);
	memset(sys, 0, sizeof(double) * K_N);
	memset(count, 0, sizeof(int) * K_N);
	int n = proc_listallpids(pids, sizeof pids);
	for (int i = 0; i < n; i++) {
		char name[64] = "";
		if (proc_name(pids[i], name, sizeof name) <= 0)
			continue;
		for (int k = 0; k < K_N; k++) {
			if (strcmp(name, knames[k]) != 0)
				continue;
			struct rusage_info_v2 ri;
			if (proc_pid_rusage(pids[i], RUSAGE_INFO_V2, (rusage_info_t *)&ri) == 0) {
				user[k] += ticks_to_s(ri.ri_user_time);
				sys[k] += ticks_to_s(ri.ri_system_time);
				count[k]++;
			}
		}
	}
}

static void run_open(const char *url)
{
	char *av[] = {"/usr/bin/open", "-a", "Safari", (char *)url, NULL};
	if (!url)
		av[3] = NULL;
	pid_t pid = 0;
	if (posix_spawn(&pid, av[0], NULL, NULL, av, environ) == 0) {
		int st;
		waitpid(pid, &st, 0);
	}
}

int main(int argc, char **argv)
{
	if (argc < 2) {
		fprintf(stderr, "使い方: pagecpu <URL> [回数]\n");
		return 2;
	}
	const char *url = argv[1];
	int n = argc > 2 ? atoi(argv[2]) : 3;
	if (system("/usr/bin/pgrep -x Safari >/dev/null 2>&1") == 0) {
		fprintf(stderr, "Safari がもう動いている。閉じてから測る (こちらからは閉じない)\n");
		return 3;
	}
	setvbuf(stdout, NULL, _IOLBF, 0);
	for (int r = 1; r <= n; r++) {
		/* 1 回ごとに Safari を起こし直す (前のタブを残さない。同じ Safari に重ねると WebContent が増えていった) */
		run_open(NULL);
		sleep(8);
		double u0[K_N], s0[K_N], u[K_N], s[K_N];
		int c[K_N];
		sample(u0, s0, c);
		int before = c[K_WEB];
		double t0 = now_s();
		run_open(url);
		enum { TICKS = 750 }; /* 15 秒 */
		static double web[TICKS], tt[TICKS];
		double at[5] = {1, 2, 3, 5, 10}, got[5] = {0};
		int nt = 0, ai = 0;
		while (nt < TICKS) {
			double t = now_s() - t0;
			if (t >= 15)
				break;
			sample(u, s, c);
			tt[nt] = t;
			web[nt] = (u[K_WEB] - u0[K_WEB]) + (s[K_WEB] - s0[K_WEB]);
			while (ai < 5 && t >= at[ai])
				got[ai++] = web[nt];
			nt++;
			usleep(20000);
		}
		/* 働き終わる: URL を開いて WebContent が 50 ms 使った後、直前の 0.5 秒の増えが 50 ms を切った初めの窓の頭 */
		double done = -1;
		for (int i = 0, j = 0; i < nt; i++) {
			while (tt[i] - tt[j] > 0.5)
				j++;
			if (web[i] >= 0.05 && tt[i] - tt[j] >= 0.45 && web[i] - web[j] < 0.05) {
				done = tt[j];
				break;
			}
		}
		printf("%d 回目: WebContent の CPU (user+sys) 1 秒 %.2f、2 秒 %.2f、3 秒 %.2f、5 秒 %.2f、10 秒 %.2f 秒。働き終わる %.2f 秒\n", r,
		       got[0], got[1], got[2], got[3], got[4], done);
		printf("   15 秒の増え (user / sys 秒): WebContent %.2f / %.2f (%d 個)、Networking %.2f / %.2f、GPU %.2f / %.2f、Safari %.2f / %.2f\n",
		       u[K_WEB] - u0[K_WEB], s[K_WEB] - s0[K_WEB], c[K_WEB], u[K_NET] - u0[K_NET], s[K_NET] - s0[K_NET],
		       u[K_GPU] - u0[K_GPU], s[K_GPU] - s0[K_GPU], u[K_SAFARI] - u0[K_SAFARI], s[K_SAFARI] - s0[K_SAFARI]);
		printf("   開く前の WebContent は %d 個\n", before);
		(void)system("/usr/bin/killall -TERM Safari >/dev/null 2>&1");
		for (int k = 0; k < 200 && system("/usr/bin/pgrep -x Safari >/dev/null 2>&1") == 0; k++)
			usleep(100000);
		sleep(4);
	}
	return 0;
}
