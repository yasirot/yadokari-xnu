/*
 * SPDX-License-Identifier: MIT
 *
 * tclock: 時刻を読む道の値段と正しさ (2026-12-24)。gettimeofday と mach_absolute_time は、arm64 の commpage の欄 (a64_ydk.c が書く) から
 * 答えが出る時と、svc に落ちる時がある。
 *   値段: 1 回の ns。5 回の最小
 *   正しさ: 4 本のスレッドで 3 秒 (毎秒の書き直しをまたぐ)、XNU に直に聞いた時刻 (tz を付けた svc 116。ydkproc は答えない) ではさんで、
 *           前後しないか。mach_absolute_time は svc -3 ではさむ
 *   A64_DYN=tclock bash tests/a64/build-dyn.sh。終了コードは 0 (よい) か 1
 */
typedef unsigned long size_t;
typedef unsigned long long u64;
typedef long long i64;
struct timeval { i64 sec; int usec, pad; };
struct timespec { i64 sec, nsec; };
int printf(const char *, ...);
int gettimeofday(struct timeval *, void *);
int clock_gettime(int, struct timespec *);
u64 clock_gettime_nsec_np(int);
u64 mach_absolute_time(void);
u64 mach_continuous_time(void);
int pthread_create(void **, const void *, void *(*)(void *), void *);
int pthread_join(void *, void **);

static u64 svc(i64 nr, u64 a, u64 b, u64 c, u64 d)
{
	register u64 x0 __asm__("x0") = a, x1 __asm__("x1") = b, x2 __asm__("x2") = c, x3 __asm__("x3") = d, x16 __asm__("x16") = (u64)nr;
	__asm__ volatile("svc #0x80" : "+r"(x0), "+r"(x1) : "r"(x2), "r"(x3), "r"(x16) : "memory", "cc");
	return x0;
}
static u64 abs_svc(void) { return svc(-3, 0, 0, 0, 0); }
static i64 usec(const struct timeval *t) { return t->sec * 1000000 + t->usec; }
static i64 xnu_usec(void) /* XNU に聞く */
{
	struct timeval t;
	int tz[2];
	svc(116, (u64)&t, (u64)tz, 0, 0);
	return usec(&t);
}

#define N 200000
#define COST(name, expr) do { \
	u64 best = ~0ull; \
	for (int r = 0; r < 5; r++) { \
		u64 t = abs_svc(); \
		for (int i = 0; i < N; i++) { expr; } \
		t = abs_svc() - t; \
		if (t < best) best = t; \
	} \
	printf("tclock: %-28s %6.1f ns\n", name, (double)best / N); \
} while (0)

static u64 bad_tv, bad_abs, runs;
static void *hammer(void *arg)
{
	(void)arg;
	u64 end = abs_svc() + 3000000000ull, n = 0, btv = 0, babs = 0;
	while (abs_svc() < end) {
		struct timeval t;
		i64 a = xnu_usec();
		gettimeofday(&t, 0);
		i64 b = usec(&t), c = xnu_usec();
		if (b < a || b > c) {
			if (!btv++)
				printf("tclock: gettimeofday が前後: XNU %lld、commpage %lld、XNU %lld\n", a, b, c);
		}
		u64 p = abs_svc(), q = mach_absolute_time(), s = abs_svc();
		if (q < p || q > s) {
			if (!babs++)
				printf("tclock: mach_absolute_time が前後: %llu %llu %llu\n", p, q, s);
		}
		n++;
	}
	__atomic_fetch_add(&bad_tv, btv, __ATOMIC_RELAXED);
	__atomic_fetch_add(&bad_abs, babs, __ATOMIC_RELAXED);
	__atomic_fetch_add(&runs, n, __ATOMIC_RELAXED);
	return 0;
}

int main(void)
{
	struct timeval tv;
	struct timespec ts;
	const volatile unsigned char *cp = (const volatile unsigned char *)0xFFFFFC000ull;
	printf("tclock: 時計の種類 %d、時刻の欄 %s\n", cp[0x90], *(const volatile u64 *)(cp + 0x120) ? "あり" : "空");
	COST("svc だけ (cthread self)", svc((i64)(int)0x80000000, 0, 0, 0, 3));
	COST("svc -3", abs_svc());
	COST("mrs CNTVCTSS_EL0", { u64 v; __asm__ volatile("mrs %0, S3_3_C14_C0_6" : "=r"(v)); });
	COST("mach_absolute_time", mach_absolute_time());
	COST("mach_continuous_time", mach_continuous_time());
	COST("gettimeofday", gettimeofday(&tv, 0));
	COST("clock_gettime(REALTIME)", clock_gettime(0, &ts));
	COST("clock_gettime_nsec(UPTIME)", clock_gettime_nsec_np(8));
	void *th[4];
	for (int i = 0; i < 4; i++)
		pthread_create(&th[i], 0, hammer, 0);
	for (int i = 0; i < 4; i++)
		pthread_join(th[i], 0);
	int ng = bad_tv || bad_abs;
	printf("tclock: %s: %llu 回のうち、前後 gettimeofday %llu、mach_absolute_time %llu\n", ng ? "だめ" : "ok", runs, bad_tv, bad_abs);
	return ng;
}
