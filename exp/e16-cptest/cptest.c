/*
 * CreateProcess の 1 回の時間を測る (12-13)。macOS 全体を動かしている間、ydkd-xnu の ydkproc の起動が 1 回 約 49 ms
 * (小さな環境は 3〜6 ms) なので、ホスト全体が遅いのか、デバッガー付きの起動だけが遅いのかを分ける。
 *   cptest.exe <exe> [回数] [並列数]   止めた形 (CREATE_SUSPENDED) と、デバッガー付き (DEBUG_ONLY_THIS_PROCESS) で、起こして終わらせる
 * 組み方: x86_64-w64-mingw32-gcc -O2 -o build/cptest.exe exp/e16-cptest/cptest.c
 */
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>

static double now_ms(void)
{
	LARGE_INTEGER f, q;
	QueryPerformanceFrequency(&f);
	QueryPerformanceCounter(&q);
	return (double)q.QuadPart * 1000.0 / (double)f.QuadPart;
}

struct worker_arg {
	const char *exe;
	DWORD flags;
	int n;
	int is_dbg;
	double sum, mx;
	int err;
};

static DWORD WINAPI worker_fn(void *p)
{
	struct worker_arg *a = p;
	double sum = 0, mx = 0;
	for (int i = 0; i < a->n; i++) {
		STARTUPINFOA si = {sizeof si};
		PROCESS_INFORMATION pi;
		char cmd[MAX_PATH + 8];
		snprintf(cmd, sizeof cmd, "\"%s\"", a->exe);
		double t0 = now_ms();
		if (!CreateProcessA(a->exe, cmd, NULL, NULL, FALSE, a->flags, NULL, NULL, &si, &pi)) {
			fprintf(stderr, "CreateProcess 失敗 %lu\n", GetLastError());
			a->err = 1;
			return 1;
		}
		double dt = now_ms() - t0;
		sum += dt;
		if (dt > mx)
			mx = dt;
		if (a->is_dbg)
			DebugActiveProcessStop(pi.dwProcessId);
		TerminateProcess(pi.hProcess, 0);
		WaitForSingleObject(pi.hProcess, INFINITE);
		CloseHandle(pi.hThread);
		CloseHandle(pi.hProcess);
	}
	a->sum = sum;
	a->mx = mx;
	return 0;
}

int main(int argc, char **argv)
{
	if (argc < 2) {
		fprintf(stderr, "cptest <exe> [回数] [並列数]\n");
		return 2;
	}
	int n = argc > 2 ? atoi(argv[2]) : 30;
	int jobs = argc > 3 ? atoi(argv[3]) : 1;
	if (jobs < 1)
		jobs = 1;
	if (jobs > 64)
		jobs = 64;
	const DWORD modes[2] = {CREATE_SUSPENDED | DETACHED_PROCESS, DEBUG_ONLY_THIS_PROCESS | CREATE_SUSPENDED | DETACHED_PROCESS};
	const char *names[2] = {"止めた形", "デバッガー付き"};
	for (int m = 0; m < 2; m++) {
		struct worker_arg args[64];
		HANDLE th[64];
		double wall0 = now_ms();
		for (int j = 0; j < jobs; j++) {
			args[j] = (struct worker_arg){argv[1], modes[m], n, m == 1, 0, 0, 0};
			th[j] = CreateThread(NULL, 0, worker_fn, &args[j], 0, NULL);
		}
		WaitForMultipleObjects(jobs, th, TRUE, INFINITE);
		double wall = now_ms() - wall0;
		double sum = 0, mx = 0;
		for (int j = 0; j < jobs; j++) {
			CloseHandle(th[j]);
			if (args[j].err)
				return 1;
			sum += args[j].sum;
			if (args[j].mx > mx)
				mx = args[j].mx;
		}
		int total = n * jobs;
		printf("%s (並列 %d): 計 %d 回、1 回平均 %.2f ms、最大 %.2f ms、スループット %.2f ms/個\n",
		       names[m], jobs, total, sum / total, mx, wall / total);
	}
	return 0;
}
