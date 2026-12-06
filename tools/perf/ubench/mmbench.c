/*
 * SPDX-License-Identifier: MIT
 *
 * mmap_anon の落ち着いた時の 1 回 (internal/design/perf-3.md の 31): ubench の mmap_anon_4MB は 50 回の平均で初めの数回の重さが
 * 混ざるので、触らない 4MB の無名の mmap + munmap を何万回も回し、1 回の時間を 1000 回ごとの組の中央値と最小で出す。
 * 比べに getppid (syscall の行き来だけ) も回す。
 *   mmbench [回数]      既定 200000
 * 作り (Mac で): clang -O2 -Wall -arch x86_64 -mmacosx-version-min=11.0 -o mmbench mmbench.c
 * ゲストでは run-guest.ps1 の -Bin に、この実行ファイルを ubench の名前で置いたディレクトリを渡す (-Only に回数)
 */
#include <mach/mach_time.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <unistd.h>

#define BATCH 1000

static double ns_per_tick;

static int cmp(const void *a, const void *b)
{
	double x = *(const double *)a, y = *(const double *)b;
	return x < y ? -1 : x > y;
}

static void report(const char *name, double *v, long nb)
{
	qsort(v, (size_t)nb, sizeof *v, cmp);
	printf("ubench: %-24s %8ld %10.3f  (最小 %.3f、90%% %.3f µs。1000 回ごとの組の中央値)\n", name, nb * BATCH, v[nb / 2], v[0],
	       v[nb * 9 / 10]);
}

int main(int argc, char **argv)
{
	long n = argc > 1 ? atol(argv[1]) : 200000;
	if (n < BATCH)
		n = BATCH;
	long nb = n / BATCH;
	mach_timebase_info_data_t tb;
	mach_timebase_info(&tb);
	ns_per_tick = (double)tb.numer / (double)tb.denom;
	setvbuf(stdout, NULL, _IONBF, 0);
	printf("ubench: start mmbench %ld\n", n);
	double *vm = calloc((size_t)nb, sizeof *vm), *vu = calloc((size_t)nb, sizeof *vu), *vg = calloc((size_t)nb, sizeof *vg);
	size_t len = 4ul << 20;
	for (long b = 0; b < nb; b++) {
		uint64_t tm = 0, tu = 0;
		for (int i = 0; i < BATCH; i++) {
			uint64_t t0 = mach_absolute_time();
			void *p = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
			uint64_t t1 = mach_absolute_time();
			if (p == MAP_FAILED) {
				perror("mmap");
				return 1;
			}
			munmap(p, len);
			uint64_t t2 = mach_absolute_time();
			tm += t1 - t0;
			tu += t2 - t1;
		}
		vm[b] = (double)tm * ns_per_tick / 1000.0 / BATCH;
		vu[b] = (double)tu * ns_per_tick / 1000.0 / BATCH;
		uint64_t t0 = mach_absolute_time();
		for (int i = 0; i < BATCH; i++)
			(void)getppid();
		vg[b] = (double)(mach_absolute_time() - t0) * ns_per_tick / 1000.0 / BATCH;
	}
	report("mmap_anon_4MB_steady", vm, nb);
	report("munmap_4MB_untouched", vu, nb);
	report("getppid_steady", vg, nb);
	/* ubench と同じ並び (mmap、全ページに書く、munmap) で、mmap を 1 回ずつ */
	enum { NT = 2000 };
	static double vt[NT];
	double sum = 0;
	for (int i = 0; i < NT; i++) {
		uint64_t t0 = mach_absolute_time();
		volatile char *p = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
		uint64_t t1 = mach_absolute_time();
		if (p == MAP_FAILED) {
			perror("mmap");
			return 1;
		}
		for (size_t o = 0; o < len; o += 4096)
			p[o] = 1;
		munmap((void *)p, len);
		vt[i] = (double)(t1 - t0) * ns_per_tick / 1000.0;
		sum += vt[i];
		if (i < 8)
			printf("ubench: 触った後の mmap %d 回目 %.3f µs\n", i, vt[i]);
	}
	qsort(vt, NT, sizeof vt[0], cmp);
	printf("ubench: %-24s %8d %10.3f  (平均 %.3f、最小 %.3f、90%% %.3f、99%% %.3f、最大 %.3f µs)\n", "mmap_after_touched", NT,
	       vt[NT / 2], sum / NT, vt[0], vt[NT * 9 / 10], vt[NT * 99 / 100], vt[NT - 1]);
	/*
	 * 同じ並びで、munmap と mmap の間に getppid を 1 回挟む: mmap が軽くなり getppid が重くなれば、重い munmap の後の最初の
	 * syscall の冷え。mmap が重いままなら mmap に固有
	 */
	static double vp[NT];
	sum = 0;
	double psum = 0;
	for (int i = 0; i < NT; i++) {
		uint64_t tg = mach_absolute_time();
		(void)getppid();
		uint64_t t0 = mach_absolute_time();
		volatile char *p = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
		uint64_t t1 = mach_absolute_time();
		if (p == MAP_FAILED) {
			perror("mmap");
			return 1;
		}
		for (size_t o = 0; o < len; o += 4096)
			p[o] = 1;
		munmap((void *)p, len);
		vt[i] = (double)(t1 - t0) * ns_per_tick / 1000.0;
		vp[i] = (double)(t0 - tg) * ns_per_tick / 1000.0;
		sum += vt[i];
		psum += vp[i];
	}
	qsort(vt, NT, sizeof vt[0], cmp);
	qsort(vp, NT, sizeof vp[0], cmp);
	printf("ubench: %-24s %8d %10.3f  (平均 %.3f、90%% %.3f µs)\n", "mmap_after_getppid", NT, vt[NT / 2], sum / NT, vt[NT * 9 / 10]);
	printf("ubench: %-24s %8d %10.3f  (平均 %.3f、90%% %.3f µs)\n", "getppid_after_touched", NT, vp[NT / 2], psum / NT,
	       vp[NT * 9 / 10]);
	/* 同じ並びで、munmap の後に 64KB の mmap + munmap を 1 回挟んで温めてから測る: 軽くなれば XNU の中の冷え */
	sum = 0;
	for (int i = 0; i < NT; i++) {
		void *w = mmap(NULL, 0x10000, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
		if (w != MAP_FAILED)
			munmap(w, 0x10000);
		uint64_t t0 = mach_absolute_time();
		volatile char *p = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
		uint64_t t1 = mach_absolute_time();
		if (p == MAP_FAILED) {
			perror("mmap");
			return 1;
		}
		for (size_t o = 0; o < len; o += 4096)
			p[o] = 1;
		munmap((void *)p, len);
		vt[i] = (double)(t1 - t0) * ns_per_tick / 1000.0;
		sum += vt[i];
	}
	qsort(vt, NT, sizeof vt[0], cmp);
	printf("ubench: %-24s %8d %10.3f  (平均 %.3f、90%% %.3f µs)\n", "mmap_after_warmup", NT, vt[NT / 2], sum / NT, vt[NT * 9 / 10]);
	printf("ubench: done\n");
	return 0;
}
