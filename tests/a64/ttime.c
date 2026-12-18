/*
 * arm64 のプログラムから見た時計とタイマー (Raycast の 120 秒の期限が 0 ms で切れた件)。libSystem に動的に結ぶ arm64 のプログラム
 * (build-dyn.sh が作る。SDK は要らない)。時計の読み (mach_absolute_time、mach_continuous_time、timebase、clock_gettime) と、
 * libdispatch の待ち (セマフォの期限、dispatch_after) が、頼んだ長さだけ本当に待つかを gettimeofday で測る
 */
typedef unsigned int u32;
typedef unsigned long long u64;
typedef void *dispatch_semaphore_t, *dispatch_queue_t;
typedef u64 dispatch_time_t;
struct timeval { long tv_sec; int tv_usec; };
struct timespec { long tv_sec; long tv_nsec; };
struct tb { u32 numer, denom; };
extern int printf(const char *, ...);
extern int gettimeofday(struct timeval *, void *);
extern int nanosleep(const struct timespec *, struct timespec *);
extern int mach_timebase_info(struct tb *);
extern u64 mach_absolute_time(void), mach_continuous_time(void);
extern u64 clock_gettime_nsec_np(int);
extern dispatch_time_t dispatch_time(dispatch_time_t, long long);
extern dispatch_semaphore_t dispatch_semaphore_create(long);
extern long dispatch_semaphore_wait(dispatch_semaphore_t, dispatch_time_t), dispatch_semaphore_signal(dispatch_semaphore_t);
extern void dispatch_after_f(dispatch_time_t, dispatch_queue_t, void *, void (*)(void *));
extern dispatch_queue_t dispatch_get_global_queue(long, unsigned long);

#define CLOCK_MONOTONIC_RAW 4
#define CLOCK_MONOTONIC 6
#define CLOCK_UPTIME_RAW 8
#define NOW 0ull
#define MONOTONIC_NOW (1ull << 63)
#define WALL_NOW (~1ull)
#define MS 1000000ll

static double now_ms(void) { struct timeval tv; gettimeofday(&tv, 0); return tv.tv_sec * 1000.0 + tv.tv_usec / 1000.0; }

static void sem_case(const char *name, dispatch_time_t base) {
	dispatch_semaphore_t s = dispatch_semaphore_create(0);
	dispatch_time_t dl = dispatch_time(base, 500 * MS);
	double t0 = now_ms(); long r = dispatch_semaphore_wait(s, dl); double t1 = now_ms();
	printf("sem   %-10s 500 ms を頼んで %.0f ms (rc %ld、期限 %#llx)\n", name, t1 - t0, r, dl);
}

static double after_t1;
static void after_fire(void *ctx) { after_t1 = now_ms(); dispatch_semaphore_signal(ctx); }
static void after_q(const char *name, dispatch_time_t base, dispatch_queue_t q) {
	dispatch_semaphore_t s = dispatch_semaphore_create(0);
	double t0 = now_ms();
	dispatch_after_f(dispatch_time(base, 500 * MS), q, s, after_fire);
	long r = dispatch_semaphore_wait(s, dispatch_time(NOW, 5000 * MS));
	printf("after %-10s 500 ms を頼んで %.0f ms (rc %ld)\n", name, r ? -1.0 : after_t1 - t0, r);
}
static void after_case(const char *name, dispatch_time_t base) { after_q(name, base, dispatch_get_global_queue(0, 0)); }

int main(void) {
	struct tb tb; mach_timebase_info(&tb);
	u64 a0 = mach_absolute_time(), c0 = mach_continuous_time();
	u64 u0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW), m0 = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW), n0 = clock_gettime_nsec_np(CLOCK_MONOTONIC);
	double t0 = now_ms();
	struct timespec ts = { 0, 200 * MS }; nanosleep(&ts, 0);
	double t1 = now_ms();
	u64 a1 = mach_absolute_time(), c1 = mach_continuous_time();
	u64 u1 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW), m1 = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW), n1 = clock_gettime_nsec_np(CLOCK_MONOTONIC);
	double k = (double)tb.numer / tb.denom / 1e6;
	printf("timebase %u/%u\n", tb.numer, tb.denom);
	printf("nanosleep 200 ms: gettimeofday で %.0f ms\n", t1 - t0);
	printf("  mach_absolute_time   %llu → +%llu (ns にして %.0f ms)\n", a0, a1 - a0, (a1 - a0) * k);
	printf("  mach_continuous_time %llu → +%llu (ns にして %.0f ms)\n", c0, c1 - c0, (c1 - c0) * k);
	printf("  CLOCK_UPTIME_RAW     %llu → %.0f ms\n", u0, (u1 - u0) / 1e6);
	printf("  CLOCK_MONOTONIC_RAW  %llu → %.0f ms\n", m0, (m1 - m0) / 1e6);
	printf("  CLOCK_MONOTONIC      %llu → %.0f ms\n", n0, (n1 - n0) / 1e6);
	sem_case("now", NOW);
	sem_case("monotonic", MONOTONIC_NOW);
	sem_case("walltime", WALL_NOW);
	after_case("now", NOW);
	after_case("monotonic", MONOTONIC_NOW);
	after_case("walltime", WALL_NOW);
	// Swift の並行処理が使う協調のグローバルキュー (QOS_CLASS_DEFAULT、DISPATCH_QUEUE_COOPERATIVE = 4)
	dispatch_queue_t cq = dispatch_get_global_queue(0x15, 4);
	printf("協調のキュー %p\n", cq);
	if (cq) { after_q("coop-now", NOW, cq); after_q("coop-mono", MONOTONIC_NOW, cq); }
	printf("ttime done\n");
	return 0;
}
