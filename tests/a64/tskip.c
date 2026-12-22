/*
 * 音を流している途中でプロセスを短く止め (SIGSTOP → 100 ms → SIGCONT)、再開の後に位置が飛ばないかを見る。24 MHz の決め打ちが
 * 立て直しの所に残っていると、止めた時間の 41.7 倍飛ぶ (12-22 の 7)。coreaudiod の動いている macOS で走らせる
 *   tskip hal [ms] : HAL の IOProc に来る時刻 (サンプルとホスト)    tskip aq [ms] [n] : AudioQueue の再生の位置。n 回目 (100 ms ごと) に止める
 *   ms は止める長さ (0 なら止めない。混んだ時を見る)。最後に、いちばん飛んだ所を 1 行で出す
 * A64_DYN=tskip bash tests/a64/build-dyn.sh (x86_64 は A64_DYN_ARCH=x86_64 を足す。出力は build/a64/x86_64)
 */
typedef unsigned long long u64;
typedef unsigned int u32;
extern int printf(const char *, ...), atoi(const char *);
extern void *dlopen(const char *, int);
extern void *dlsym(void *, const char *);
extern u64 mach_absolute_time(void);
extern int usleep(u32), fork(void), getppid(void), kill(int, int), waitpid(int, int *, int);
extern void _exit(int), *memset(void *, int, unsigned long);

struct ats { double sample; u64 host; double rate; u64 word; unsigned char smpte[24]; u32 flags, res; };
struct aqbuf { u32 cap; void *const data; u32 size; void *user; u32 pcap; void *const pd; u32 pn; };
struct addr { u32 sel, scope, elem; };
#define N 4096
static double smp[N];
static u64 hst[N];
static volatile int n;

static int ioproc(u32 d, const struct ats *now, const void *in, const struct ats *it, void *out, const struct ats *ot, void *u)
{
	if (n < N) {
		smp[n] = ot->sample;
		hst[n] = ot->host;
		n++;
	}
	return 0;
}

static int (*enq)(void *, struct aqbuf *, u32, const void *);
static void aqcb(void *u, void *q, struct aqbuf *b)
{
	b->size = b->cap;
	enq(q, b, 0, 0);
}

static void stall(int us)
{
	int st, p = fork();
	if (p == 0) {
		kill(getppid(), 17);
		usleep(us);
		kill(getppid(), 19);
		_exit(0);
	}
	waitpid(p, &st, 0);
}

int main(int argc, char **argv)
{
	int aq = argc > 1 && argv[1][0] == 'a', i, r;
	const int ms = argc > 2 ? atoi(argv[2]) : 100, at_n = argc > 3 ? atoi(argv[3]) : 10;
	double jump = 0, prev = 0, prevt = 0;
	void *ca = dlopen("/System/Library/Frameworks/CoreAudio.framework/CoreAudio", 1);
	void *at = dlopen("/System/Library/Frameworks/AudioToolbox.framework/AudioToolbox", 1);
	if (!ca || !at)
		return 9;
	if (!aq) {
		int (*get)(u32, const struct addr *, u32, const void *, u32 *, void *) = (void *)dlsym(ca, "AudioObjectGetPropertyData");
		int (*mk)(u32, void *, void *, void **) = (void *)dlsym(ca, "AudioDeviceCreateIOProcID");
		int (*go)(u32, void *) = (void *)dlsym(ca, "AudioDeviceStart"), (*stop)(u32, void *) = (void *)dlsym(ca, "AudioDeviceStop");
		struct addr a = {0x644f7574 /* dOut */, 0x676c6f62 /* glob */, 0};
		u32 dev = 0, sz = 4;
		void *id = 0;
		r = get(1, &a, 0, 0, &sz, &dev);
		printf("hal: 装置 %u (%d)\n", dev, r);
		r = mk(dev, (void *)ioproc, 0, &id);
		r = r ? r : go(dev, id);
		printf("hal: start %d\n", r);
		usleep(1000000);
		if (ms)
			stall(ms * 1000);
		usleep(1000000);
		stop(dev, id);
		printf("hal: %d 周\n", n);
		for (i = 1; i < n; i++) {
			double ds = (smp[i] - smp[i - 1]) / 48.0, dh = (double)(hst[i] - hst[i - 1]) / 1e6;
			if (ds < 9 || ds > 12 || dh < 9 || dh > 12)
				printf("hal: 周 %d: サンプル +%.1f ms、ホスト +%.1f ms\n", i, ds, dh);
		}
		return 0;
	}
	struct { double rate; u32 fmt, flags, bpp, fpp, bpf, ch, bits, res; } f = {48000, 0x6c70636d, 9, 8, 1, 8, 2, 32, 0};
	int (*nw)(void *, void *, void *, void *, void *, u32, void **) = (void *)dlsym(at, "AudioQueueNewOutput");
	int (*al)(void *, u32, struct aqbuf **) = (void *)dlsym(at, "AudioQueueAllocateBuffer");
	int (*st)(void *, void *) = (void *)dlsym(at, "AudioQueueStart");
	int (*ct)(void *, void *, struct ats *, unsigned char *) = (void *)dlsym(at, "AudioQueueGetCurrentTime");
	enq = (void *)dlsym(at, "AudioQueueEnqueueBuffer");
	void *q = 0;
	r = nw(&f, (void *)aqcb, 0, 0, 0, 0, &q);
	for (i = 0; i < 3 && !r; i++) {
		struct aqbuf *b;
		if (!(r = al(q, 192000, &b))) {
			memset(b->data, 0, b->cap);
			aqcb(0, q, b);
		}
	}
	r = r ? r : st(q, 0);
	printf("aq: start %d\n", r);
	u64 t0 = mach_absolute_time();
	for (i = 0; i < 24; i++) {
		struct ats t;
		memset(&t, 0, sizeof t);
		r = ct(q, 0, &t, 0);
		const double now = (double)(mach_absolute_time() - t0) / 1e6, pos = t.sample / 48.0;
		printf("aq: %.0f ms: 位置 %.1f ms (%d)\n", now, pos, r);
		if (!r && prev > 0 && pos - prev - (now - prevt) > jump)
			jump = pos - prev - (now - prevt);
		if (!r) {
			prev = pos;
			prevt = now;
		}
		if (i == at_n && ms)
			stall(ms * 1000);
		usleep(100000);
	}
	printf("aq: 時計より余計に飛んだ所の最大 %.0f ms\n", jump);
	return 0;
}
