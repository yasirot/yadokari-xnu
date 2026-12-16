/*
 * arm64 のスレッドの状態の試験 (パッチ 0051): thread_get_state / thread_set_state と、例外のポートで受けて直す形。JavaScriptCore の GC と、
 * 言語の処理系のフォルトの処理がこの形を使う。libSystem に動的に結ぶ arm64 のプログラム (build-dyn.sh が作る。SDK は要らない)
 */
typedef unsigned int u32;
typedef unsigned long u64;
typedef int kern_return_t;
extern u32 mach_task_self_;
extern int printf(const char *, ...);
extern int pthread_create(void **, void *, void *(*)(void *), void *);
extern int pthread_join(void *, void **);
extern u32 pthread_mach_thread_np(void *);
extern int usleep(u32);
extern int pipe(int *);
extern long read(int, void *, u64);
extern long write(int, const void *, u64);
extern u32 mach_thread_self(void);
extern kern_return_t thread_suspend(u32), thread_resume(u32);
extern kern_return_t thread_get_state(u32, int, u32 *, u32 *), thread_set_state(u32, int, u32 *, u32);
extern kern_return_t mach_port_allocate(u32, u32, u32 *), mach_port_insert_right(u32, u32, u32, u32);
extern kern_return_t thread_set_exception_ports(u32, u32, u32, int, int);
extern kern_return_t mach_msg(void *, int, u32, u32, u32, u32, u32);
extern void *memset(void *, int, u64), *memcpy(void *, const void *, u64);

struct st { u64 x[29], fp, lr, sp, pc; u32 cpsr, flags; };
_Static_assert(sizeof(struct st) == 272, "ARM_THREAD_STATE64");
static int bad;
#define CHECK(c, ...) do { if (!(c)) { bad++; printf("tstate: NG %d 行: ", __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

static volatile u64 go, landed, landed_x0, landed_x22;
/* x19〜x24 と d8 に決まった値を入れて回る */
static void *spin(void *a)
{
	u64 sp;
	__asm__ volatile("mov %0, sp" : "=r"(sp));
	((u64 *)a)[0] = sp;
	__asm__ volatile("mov x19, #0x1119\n\tmov x20, #0x2220\n\tmov x21, #0x2221\n\tmov x22, #0x2222\n\tfmov d8, #3.5\n\tmov x9, #1\n\tstr x9, [%0]\n"
		"1:\tldr x9, [%0]\n\tadd x10, x10, #1\n\tcmp x9, #2\n\tb.ne 1b"
		: : "r"(&go) : "x9", "x10", "x19", "x20", "x21", "x22", "d8", "cc", "memory");
	return (void *)7;
}
static void __attribute__((noreturn, used)) land(u64 x0)
{
	register u64 x22 __asm__("x22");
	__asm__ volatile("" : "=r"(x22));
	landed_x22 = x22;
	landed_x0 = x0;
	landed = 1;
	for (;;)
		usleep(1000000);
}
static void *blocked(void *a)
{
	char c;
	go = 5;
	return (void *)read(*(int *)a, &c, 1);
}

/*
 * LDP / STP が 1 回の読み書きに見えるか (FEAT_LSE2。M1 以降): 書く方は (k, ~k) の組を置き続け、読む方は組が崩れていないかを見る。
 * Objective-C の呼び出しの表 (番地と名前の組) がこれを当てにしていて、2 回に分けると番地 0 へ飛ぶ (2026-12-17、フリーボード)
 */
static _Alignas(64) volatile u64 pair[2];
static _Alignas(64) volatile u32 pairw[2];
static volatile int pair_stop;
static void *pair_writer(void *a)
{
	(void)a;
	for (u64 k = 1; !pair_stop; k++) {
		__asm__ volatile("stp %0, %1, [%2]" : : "r"(k), "r"(~k), "r"(pair) : "memory");
		__asm__ volatile("stp %w0, %w1, [%2]" : : "r"(k), "r"(~k), "r"(pairw) : "memory");
	}
	return 0;
}
static void pair_test(void)
{
	void *t;
	u64 torn = 0, tornw = 0, seen = 0, last = 0;
	pair[0] = 0; pair[1] = ~0ul; pairw[0] = 0; pairw[1] = ~0u;
	pthread_create(&t, 0, pair_writer, 0);
	for (int i = 0; i < 20000000; i++) {
		u64 a, b, c, d;
		__asm__ volatile("ldp %0, %1, [%2]" : "=&r"(a), "=&r"(b) : "r"(pair) : "memory");
		__asm__ volatile("ldp %w0, %w1, [%2]" : "=&r"(c), "=&r"(d) : "r"(pairw) : "memory");
		torn += a != ~b;
		tornw += (u32)c != ~(u32)d;
		seen += a != last;
		last = a;
	}
	pair_stop = 1;
	pthread_join(t, 0);
	printf("tstate: 組の読み書き 2000 万回、値が変わった %lu、崩れた %lu と %lu\n", seen, torn, tornw);
	CHECK(!torn && !tornw && seen > 1000, "LDP / STP の組が崩れた %lu、%lu (変わった %lu)", torn, tornw, seen);
}

/* 例外のポート: EXCEPTION_STATE_IDENTITY (3) | MACH_EXCEPTION_CODES、flavor 6 */
#pragma pack(push, 4)
struct req { u32 bits, size, remote, local, voucher, id; u32 ndesc; u32 d[6]; unsigned char ndr[8]; int exc; u32 ncode; long code[2]; int flavor; u32 ncnt; u32 st[224]; char trail[128]; };
struct rep { u32 bits, size, remote, local, voucher, id; unsigned char ndr[8]; int ret; int flavor; u32 cnt; u32 st[68]; };
#pragma pack(pop)
static u32 eport;
static volatile int handled, hflavor, hcnt;
static volatile u64 hfar;
static void *server(void *a)
{
	(void)a;
	static struct req q;
	static struct rep r;
	for (;;) {
		memset(&q, 0, sizeof q);
		if (mach_msg(&q, 2, 0, sizeof q, eport, 0, 0))
			return 0;
		struct st s;
		memcpy(&s, q.st, sizeof s);
		hflavor = q.flavor; hcnt = (int)q.ncnt; hfar = (u64)q.code[1];
		s.pc += 4;        /* 落ちた命令を飛ばし、答えを入れる */
		s.x[0] = 0x600d;
		memset(&r, 0, sizeof r);
		r.bits = q.bits & 0xff; r.size = sizeof r; r.remote = q.remote; r.id = q.id + 100;
		memcpy(r.ndr, q.ndr, 8);
		r.flavor = q.flavor; r.cnt = 68;
		memcpy(r.st, &s, sizeof s);
		handled++;
		kern_return_t k = mach_msg(&r, 1, sizeof r, 0, 0, 0, 0);
		if (k)
			printf("tstate: 返事を送れない %#x\n", k);
	}
}
static u64 __attribute__((noinline)) poke(u64 at)
{
	register u64 x0 __asm__("x0") = at;
	__asm__ volatile("ldr x0, [x0]" : "+r"(x0) : : "memory");
	return x0;
}

int main(void)
{
	struct st s;
	u32 n, v[132];
	void *t;
	u64 tsp = 0;
	kern_return_t k;
	pthread_create(&t, 0, spin, &tsp);
	while (go != 1)
		usleep(100);
	u32 th = pthread_mach_thread_np(t);
	u64 last = 0, moved = 0;
	for (int i = 0; i < 2000; i++) {
		k = thread_suspend(th);
		n = 68;
		memset(&s, 0, sizeof s);
		kern_return_t g = thread_get_state(th, 6, (u32 *)&s, &n);
		CHECK(!k && !g && n == 68, "suspend %d get %d n %u", k, g, n);
		CHECK(s.x[19] == 0x1119 && s.x[20] == 0x2220 && s.x[21] == 0x2221 && s.x[22] == 0x2222, "x19 %#lx x20 %#lx x22 %#lx", s.x[19], s.x[20], s.x[22]);
		CHECK(s.sp <= tsp && tsp - s.sp < 4096, "sp %#lx (スレッドの中では %#lx)", s.sp, tsp);
		CHECK(s.pc - (u64)spin < 512, "pc %#lx spin %#lx", s.pc, (u64)spin);
		struct st s2;
		n = 68;
		thread_get_state(th, 6, (u32 *)&s2, &n);
		CHECK(s2.x[10] == s.x[10] && s2.pc == s.pc, "%d 回目: 止めた後に動いた (%#lx → %#lx)", i, s.x[10], s2.x[10]);
		moved += s.x[10] != last;
		last = s.x[10];
		if (bad > 5)
			return 1;
		thread_resume(th);
		if (i % 100 == 0)
			usleep(50);
		else
			for (volatile int z = 0; z < 3000; z++)
				;
	}
	CHECK(moved > 1000, "2000 回のうち %lu 回しか進んでいない", moved);
	thread_suspend(th);
	n = 132;
	k = thread_get_state(th, 17, v, &n);
	double d8;
	memcpy(&d8, v + 8 * 4, 8);
	CHECK(!k && n == 132 && d8 == 3.5, "NEON %d n %u d8 %f", k, n, d8);
	n = 4;
	k = thread_get_state(th, 7, v, &n);
	CHECK(!k && n == 4, "例外の状態 %d n %u", k, n);
	n = 70;
	k = thread_get_state(th, 1, v, &n);
	CHECK(!k && n == 70 && v[0] == 6 && v[1] == 68, "ARM_THREAD_STATE %d n %u", k, n);
	n = 10;
	k = thread_get_state(th, 6, v, &n);
	CHECK(k == 4, "小さい入れ物 %d", k);
	/* 走っている途中から land へ */
	n = 68;
	thread_get_state(th, 6, (u32 *)&s, &n);
	s.pc = (u64)land;
	s.x[0] = 0x1234567890;
	s.x[22] = 0xabc;
	k = thread_set_state(th, 6, (u32 *)&s, 68);
	CHECK(!k, "set %d", k);
	thread_resume(th);
	for (int i = 0; i < 2000 && !landed; i++)
		usleep(1000);
	CHECK(landed && landed_x0 == 0x1234567890 && landed_x22 == 0xabc, "land %lu x0 %#lx x22 %#lx", landed, landed_x0, landed_x22);

	/* syscall の中で待っているスレッド */
	int p[2];
	pipe(p);
	pthread_create(&t, 0, blocked, &p[0]);
	while (go != 5)
		usleep(100);
	usleep(20000);
	th = pthread_mach_thread_np(t);
	for (int i = 0; i < 200; i++) {
		thread_suspend(th);
		n = 68;
		k = thread_get_state(th, 6, (u32 *)&s, &n);
		CHECK(!k && s.x[16] == 3 && s.pc - (u64)read < 64, "read の中 %d x16 %lu pc %#lx", k, s.x[16], s.pc);
		thread_resume(th);
	}
	void *ret = 0;
	write(p[1], "x", 1);
	pthread_join(t, &ret);
	CHECK(ret == (void *)1, "read の答え %ld", (long)ret);

	pair_test();
	/* 例外のポート */
	mach_port_allocate(mach_task_self_, 1, &eport);
	mach_port_insert_right(mach_task_self_, eport, eport, 20);
	k = thread_set_exception_ports(mach_thread_self(), 1 << 1, eport, (int)(3u | 0x80000000u), 6);
	CHECK(!k, "例外のポートを付けられない %d", k);
	if (!k) {
		pthread_create(&t, 0, server, 0);
		for (int i = 0; i < 100; i++) {
			u64 r = poke(0x1000 + (u64)i * 8);
			CHECK(r == 0x600d && hflavor == 6 && hcnt == 68 && hfar == 0x1000 + (u64)i * 8, "答え %#lx flavor %d 数 %d 番地 %#lx", r, hflavor, hcnt, hfar);
			if (bad > 8)
				break;
		}
		CHECK(handled == 100, "受けた数 %d", handled);
	}
	printf("tstate: %s (違い %d)\n", bad ? "NG" : "OK", bad);
	return bad != 0;
}
