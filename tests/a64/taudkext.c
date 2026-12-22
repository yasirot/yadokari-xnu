/*
 * オーディオの kext (src/kexts/ydkaudio) とホスト (src/ydkd-xnu/hostaudio.c) を、CoreAudio 無しで試す arm64 のプログラム。
 * coreaudiod の CoreAudio (HALS_IOA1Engine) と同じ口 (IOAudioEngineUserClient: 置き場の登録、開始、状態の共有メモリ、I/O のトラップ) を直に使う。
 * 口は権限 com.apple.private.audio.driver-host を求めるので、entsign.py で付ける (taudkext.ps1 がする)
 *   taudkext out <秒> <Hz> <大きさの 1/10000>   正弦波を 512 フレームずつ流す
 *   taudkext in <秒>                          マイクを読み、山と、とぎれ (1 kHz の音から外れた所の数。YDK_AUDIO_DEVICE=null の試しの音) を出す
 *   taudkext race <回数>                      止めた後、間を 0 から 400 ms まで振って始め直し、装置が止まったままにならないかを見る
 *                                             (IOAudioFamily が遅れて止める所と、次の始動の競合。YdkAudioEngine::performFlush)
 */
typedef unsigned long long u64;
typedef unsigned int u32;
extern int printf(const char *, ...);
extern int atoi(const char *);
extern int strcmp(const char *, const char *);
extern void *memset(void *, int, unsigned long);
extern double sin(double);
extern u64 mach_absolute_time(void);
extern int mach_wait_until(u64);
extern int usleep(u32);
extern u32 mach_task_self_;
extern void *IOServiceMatching(const char *);
extern int IOServiceGetMatchingServices(u32, void *, u32 *);
extern u32 IOIteratorNext(u32);
extern int IOServiceOpen(u32, u32, u32, u32 *);
extern int IOServiceClose(u32);
extern int IOConnectMapMemory64(u32, u32, u32, u64 *, u64 *, u32);
extern int IOConnectCallScalarMethod(u32, u32, const u64 *, u32, u64 *, u32 *);
extern int IOConnectTrap6(u32, u32, unsigned long, unsigned long, unsigned long, unsigned long, unsigned long, unsigned long);
extern const void *IORegistryEntryCreateCFProperty(u32, const void *, const void *, u32);
extern const void *CFStringCreateWithCString(const void *, const char *, u32);
extern unsigned char CFStringGetCString(const void *, char *, long, u32);

#define N 16384u
#define RATE 48000u
#define BLK 512u
#define OFFSET 480u /* kext の setSampleOffset */
#define UTF8 0x08000100u

struct status { u32 version; volatile u32 loops; volatile u64 last; volatile u32 erase; };
static struct { u32 abytes, aframes, total, nominal; float d[BLK * 2]; } __attribute__((aligned(4096))) io;

/* 輪の頭 (フレーム)。周の数と時刻は、合うまで読み直す */
static double head(const struct status *s)
{
	u32 l;
	u64 t;
	do {
		l = s->loops;
		t = s->last;
	} while (l != s->loops);
	return (double)l * N + (double)(long long)(mach_absolute_time() - t) * RATE / 1e9;
}

static u32 find(const char *want)
{
	for (int k = 0; k < 100; k++) {
		u32 it = 0, e;
		if (IOServiceGetMatchingServices(0, IOServiceMatching("IOAudioEngine"), &it) == 0)
			while ((e = IOIteratorNext(it)) != 0) {
				char b[64] = "";
				const void *p = IORegistryEntryCreateCFProperty(e, CFStringCreateWithCString(0, "IOAudioEngineDescription", UTF8), 0, 0);
				if (p)
					CFStringGetCString(p, b, sizeof b, UTF8);
				if (!strcmp(b, want))
					return e;
			}
		usleep(100000);
	}
	return 0;
}

static int race(u32 c, const struct status *s, int n)
{
	int stuck = 0, fail = 0;
	for (int i = 0; i < n; i++) {
		const u32 gap = (u32)(i * 37 % 400);
		int r = 0;
		usleep(120000);
		IOConnectCallScalarMethod(c, 4, 0, 0, 0, 0);
		usleep(gap * 1000);
		if ((r = IOConnectCallScalarMethod(c, 3, 0, 0, 0, 0)) != 0) {
			printf("taudkext: race: 始動が失敗 %#x (間 %u ms)\n", r, gap);
			fail++;
			continue;
		}
		for (int k = 0; k < 60; k++) { /* 遅れて止まるのは 1 周 (341 ms) の中 */
			usleep(10000);
			const u64 pos = ((u64)head(s) + OFFSET + BLK) / BLK * BLK;
			r = IOConnectTrap6(c, 0, pos % N, pos / N, 0, 1, 0, 1000000000u / RATE);
		}
		if (r) {
			stuck++;
			printf("taudkext: race: 止まったまま %#x (間 %u ms)\n", r, gap);
		}
	}
	IOConnectCallScalarMethod(c, 4, 0, 0, 0, 0);
	IOServiceClose(c);
	printf("taudkext: race: %d 回のうち、止まったまま %d、始動の失敗 %d\n", n, stuck, fail);
	return stuck || fail ? 2 : 0;
}

int main(int argc, char **argv)
{
	const int in = argc > 1 && !strcmp(argv[1], "in");
	const int secs = argc > 2 ? atoi(argv[2]) : 5, hz = argc > 3 ? atoi(argv[3]) : 1000;
	const double amp = (argc > 4 ? atoi(argv[4]) : 5000) / 10000.0;
	u32 c = 0;
	u64 a = 0, sz = 0;
	int r;
	u32 e = find(in ? "Windows Microphone" : "Windows Speakers");
	if (!e) {
		printf("taudkext: 装置が無い\n");
		return 1;
	}
	if ((r = IOServiceOpen(e, mach_task_self_, 0, &c)) != 0 || (r = IOConnectMapMemory64(c, 0, mach_task_self_, &a, &sz, 1)) != 0) {
		printf("taudkext: 開けない %#x\n", r);
		return 1;
	}
	const struct status *s = (const struct status *)a;
	memset(&io, 0, sizeof io);
	io.abytes = io.nominal = sizeof io.d;
	io.aframes = BLK;
	io.total = 16 + sizeof io.d;
	u64 reg[4] = {0, (u64)&io, 16 + sizeof io.d, 1};
	if ((r = IOConnectCallScalarMethod(c, 0, reg, 4, 0, 0)) != 0 || (r = IOConnectCallScalarMethod(c, 3, 0, 0, 0, 0)) != 0) {
		printf("taudkext: 登録か開始が失敗 %#x\n", r);
		return 1;
	}
	while (!s->last)
		usleep(500);
	if (argc > 1 && !strcmp(argv[1], "race"))
		return race(c, s, argc > 2 ? atoi(argv[2]) : 11);
	/* out: pos は書く所の頭、in: 読む所の頭 */
	u64 pos = in ? (u64)head(s) : ((u64)head(s) + OFFSET + BLK) / BLK * BLK;
	const u64 end = pos + (u64)secs * RATE;
	double worst = 1e9, sum = 0;
	float peak = 0;
	double x1 = 0, x2 = 0; /* 正弦波なら x = 2cos(w)·x1 - x2 */
	const double k2 = 2 * sin(1.5707963267948966 - 6.283185307179586 * 1000 / RATE);
	long skip = 2 * RATE / 10, off = 0;
	long n = 0, bad = 0, late = 0;
	int err = 0;
	for (; pos < end; pos += BLK) {
		/* out: 書く所の頭が OFFSET + BLK 先になったら起きる。in: 読む所の終わりが 1440 手前になったら */
		const double go = in ? (double)(pos + BLK + 1440) : (double)pos - OFFSET - BLK, h = head(s);
		if (go > h)
			mach_wait_until(mach_absolute_time() + (u64)((go - h) * 1e9 / RATE));
		if (!in)
			for (u32 i = 0; i < BLK; i++) {
				const double w = (double)((pos + i) * (u64)hz % RATE) / RATE;
				io.d[i * 2] = (float)(amp * sin(6.283185307179586 * w));
				io.d[i * 2 + 1] = -io.d[i * 2];
			}
		r = IOConnectTrap6(c, 0, pos % N, pos / N, in, 1, 0, 1000000000u / RATE);
		if (r) {
			bad++;
			err = r;
		}
		const double m = in ? 0 : (double)pos - head(s);
		if (m < worst)
			worst = m;
		if (m < 0)
			late++;
		sum += m;
		n++;
		if (in)
			for (u32 i = 0; i < BLK; i++) {
				const double x = io.d[i * 2], d = x - (k2 * x1 - x2);
				if (skip > 0)
					skip--;
				else if (d > 0.001 || d < -0.001)
					off++;
				if (io.d[i * 2] > peak)
					peak = io.d[i * 2];
				x2 = x1;
				x1 = x;
			}
	}
	usleep(100000);
	IOConnectCallScalarMethod(c, 4, 0, 0, 0, 0);
	const double loops = s->loops;
	IOServiceClose(c);
	printf("taudkext: %s %ld 回、失敗 %ld (%#x)、間に合わない %ld、余裕 平均 %.0f 最小 %.0f フレーム、周 %.0f、山 %.4f、正弦波から外れた所 %ld\n", in ? "in" : "out", n, bad, err,
	       late, sum / (double)n, worst, loops, (double)peak, off);
	return bad || late ? 2 : 0;
}
