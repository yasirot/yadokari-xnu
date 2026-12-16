/*
 * SPDX-License-Identifier: MIT
 *
 * fedist: fork + exec を 1 回ずつ測り、分布と遅い回の番号を出す (12-16)。ubench の fork_exec_wait は平均だけなので、少数の遅い回
 * (確かめの回、ydkproc の作り置き切れなど) が見えない。引数 exit なら fork + _exit。build-jointest.sh と同じく SDK なしで作る
 */
typedef unsigned long size_t;
typedef unsigned long long uint64_t;
struct timeval {
	long tv_sec;
	int tv_usec;
};
int snprintf(char *, size_t, const char *, ...);
size_t strlen(const char *);
int strcmp(const char *, const char *);
long write(int, const void *, size_t);
int gettimeofday(struct timeval *, void *);
int fork(void);
int wait(int *);
int execve(const char *, char *const *, char *const *);
void _exit(int) __attribute__((noreturn));

static char ln[512];
#define OUT(...) (snprintf(ln, sizeof ln, __VA_ARGS__), (void)write(1, ln, strlen(ln)))
#define N 300
static int v[N], s[N];

static long now(void)
{
	struct timeval t;
	gettimeofday(&t, 0);
	return t.tv_sec * 1000000 + t.tv_usec;
}

int main(int argc, char **argv, char **envp)
{
	if (argc > 1 && !strcmp(argv[1], "--child"))
		return 0;
	int only = argc > 1 && !strcmp(argv[1], "exit");
	char *av[] = {argv[0], "--child", 0};
	long sum = 0;
	for (int i = 0; i < N; i++) {
		long t0 = now();
		int pid = fork(), st;
		if (pid == 0) {
			if (only)
				_exit(0);
			execve("/apple/ubench", av, envp);
			_exit(9);
		}
		wait(&st);
		v[i] = s[i] = (int)(now() - t0);
		sum += v[i];
	}
	for (int i = 1; i < N; i++) /* 挿入で並べる */
		for (int j = i; j > 0 && s[j - 1] > s[j]; j--) {
			int t = s[j];
			s[j] = s[j - 1];
			s[j - 1] = t;
		}
	OUT("fedist: %s 平均 %ld  p10 %d  p50 %d  p90 %d  p99 %d  最大 %d us\n", only ? "fork_exit" : "fork_exec", sum / N, s[N / 10], s[N / 2], s[N * 9 / 10], s[N * 99 / 100],
	    s[N - 1]);
	for (int i = 0, k = 0; i < N && k < 24; i++)
		if (v[i] > s[N / 2] * 13 / 10) {
			OUT("fedist:   遅い回 %d: %d us\n", i, v[i]);
			k++;
		}
	return 0;
}
