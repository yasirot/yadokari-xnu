/* SPDX-License-Identifier: MIT */
/*
 * 本物の Mac で、アプリを開く時間を測る: /usr/bin/open -a <アプリ> を起こしてから、そのアプリの窓が画面に載るまでの秒。
 * ゲストの側の測り (exp/stage3/quit-run.ps1 の「Return → 窓が出る」) と比べるため。
 *
 *   cc -O2 -o opentime opentime.c -framework CoreGraphics -framework CoreFoundation
 *   ./opentime [アプリ (既定 Safari)] [回数 (既定 6)]
 *
 * - 窓は CGWindowListCopyWindowInfo (画面に載っている窓の一覧) を 10 ms おきに見て、持ち主の名前がアプリで、層 0、
 *   400 x 300 以上のものが初めて出た時。画面収録の許可は要らない (窓の題は読まない)。画面にログインしている利用者の
 *   ssh から動く
 * - 1 回ごとに、窓が出て 3 秒後に SIGTERM (killall) で閉じ、プロセスが消えて 5 秒待つ。初めにアプリが動いていたら何もしない
 *   (利用者の窓を閉じない)
 * - 違い: ゲストの側は窓の絵を 0.2 秒おきに写して比べるので、0.2 秒まで遅く出る。こちらは窓が一覧に載った時で、中身が
 *   描かれる前でありうる。open を起こすのはこのプログラム (ターミナルの zsh が起こす分の数 ms は入らない)
 */
#include <CoreFoundation/CoreFoundation.h>
#include <CoreGraphics/CoreGraphics.h>
#include <mach/mach_time.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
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

/* アプリの窓の数: 1 つ目は大きい窓 (層 0、400 x 300 以上)、*any は持ち主がアプリの窓すべて。一覧が取れなければ -1 */
static int app_windows(const char *app, int *any)
{
	CFArrayRef a = CGWindowListCopyWindowInfo(kCGWindowListOptionOnScreenOnly | kCGWindowListExcludeDesktopElements, kCGNullWindowID);
	if (!a)
		return -1;
	int big = 0;
	*any = 0;
	CFStringRef want = CFStringCreateWithCString(NULL, app, kCFStringEncodingUTF8);
	for (CFIndex i = 0; i < CFArrayGetCount(a); i++) {
		CFDictionaryRef d = CFArrayGetValueAtIndex(a, i);
		CFStringRef owner = CFDictionaryGetValue(d, kCGWindowOwnerName);
		if (!owner || CFStringCompare(owner, want, 0) != kCFCompareEqualTo)
			continue;
		(*any)++;
		int layer = -1;
		CFNumberRef ln = CFDictionaryGetValue(d, kCGWindowLayer);
		if (ln)
			CFNumberGetValue(ln, kCFNumberIntType, &layer);
		CGRect r = CGRectZero;
		CFDictionaryRef b = CFDictionaryGetValue(d, kCGWindowBounds);
		if (b)
			CGRectMakeWithDictionaryRepresentation(b, &r);
		if (layer == 0 && r.size.width >= 400 && r.size.height >= 300)
			big++;
	}
	CFRelease(want);
	CFRelease(a);
	return big;
}

static int running(const char *app)
{
	char cmd[256];
	snprintf(cmd, sizeof cmd, "/usr/bin/pgrep -x '%s' >/dev/null 2>&1", app);
	return system(cmd) == 0;
}

int main(int argc, char **argv)
{
	const char *app = argc > 1 ? argv[1] : "Safari";
	int n = argc > 2 ? atoi(argv[2]) : 6;
	int any = 0;
	if (app_windows(app, &any) < 0) {
		fprintf(stderr, "窓の一覧が取れない (画面にログインしていない?)\n");
		return 2;
	}
	if (running(app)) {
		fprintf(stderr, "%s がもう動いている。閉じてから測る (こちらからは閉じない)\n", app);
		return 3;
	}
	setvbuf(stdout, NULL, _IOLBF, 0);
	for (int i = 1; i <= n; i++) {
		char *av[] = {"/usr/bin/open", "-a", (char *)app, NULL};
		pid_t pid = 0;
		double t0 = now_s();
		if (posix_spawn(&pid, av[0], NULL, NULL, av, environ) != 0) {
			perror("posix_spawn");
			return 1;
		}
		double t_open = -1, t_any = -1, t_win = -1;
		while (now_s() - t0 < 30) {
			int st;
			if (t_open < 0 && waitpid(pid, &st, WNOHANG) == pid)
				t_open = now_s() - t0;
			int big = app_windows(app, &any);
			double t = now_s() - t0;
			if (t_any < 0 && any > 0)
				t_any = t;
			if (big > 0) {
				t_win = t;
				break;
			}
			usleep(10000);
		}
		if (t_open < 0) {
			int st;
			waitpid(pid, &st, 0);
			t_open = now_s() - t0;
		}
		printf("%d 回目: open が終わる %.3f 秒、初めの窓 (どれでも) %.3f 秒、大きい窓 %.3f 秒\n", i, t_open, t_any, t_win);
		if (t_win < 0) {
			printf("30 秒で窓が出ない。止める\n");
			return 1;
		}
		sleep(3);
		char cmd[256];
		snprintf(cmd, sizeof cmd, "/usr/bin/killall -TERM '%s' >/dev/null 2>&1", app);
		(void)system(cmd);
		for (int k = 0; k < 200 && running(app); k++)
			usleep(100000);
		if (running(app)) {
			printf("%s が終わらない。止める\n", app);
			return 1;
		}
		sleep(5);
	}
	return 0;
}
