/*
 * arm64 のプログラムから、オーディオの一式のホストの時刻の換算が合っているか (ydkproc の tb_fix。Apple Silicon の 24 MHz の決め打ち)。
 * libSystem に動的に結ぶ arm64 のプログラム (build-dyn.sh が作る。SDK は要らない)。CoreAudio と AVFAudio は dlopen で開く。
 * この移植の arm64 の mach_absolute_time はナノ秒なので、換算は「そのまま」(1 秒 = 1e9) が正しい
 */
typedef unsigned long long u64;
extern int printf(const char *, ...);
extern void *dlopen(const char *, int);
extern void *dlsym(void *, const char *);
extern u64 mach_absolute_time(void);

#define CA "/System/Library/Frameworks/CoreAudio.framework/CoreAudio"
#define AVF "/System/Library/Frameworks/AVFAudio.framework/AVFAudio"
#define OBJC "/usr/lib/libobjc.A.dylib"

int main(void)
{
	void *ca = dlopen(CA, 1), *avf = dlopen(AVF, 1), *oc = dlopen(OBJC, 1);
	printf("dlopen CoreAudio %s、AVFAudio %s、libobjc %s\n", ca ? "ok" : "失敗", avf ? "ok" : "失敗", oc ? "ok" : "失敗");
	if (ca) {
		double (*freq)(void) = (double (*)(void))dlsym(ca, "AudioGetHostClockFrequency");
		u64 (*h2n)(u64) = (u64 (*)(u64))dlsym(ca, "AudioConvertHostTimeToNanos");
		u64 (*n2h)(u64) = (u64 (*)(u64))dlsym(ca, "AudioConvertNanosToHostTime");
		if (freq)
			printf("AudioGetHostClockFrequency %.0f (正しくは 1000000000)\n", freq());
		if (h2n)
			printf("AudioConvertHostTimeToNanos(3000000000) %llu (正しくは 3000000000)\n", h2n(3000000000ull));
		if (n2h)
			printf("AudioConvertNanosToHostTime(3000000000) %llu (正しくは 3000000000)\n", n2h(3000000000ull));
	}
	if (avf && oc) {
		void *(*getc)(const char *) = (void *(*)(const char *))dlsym(oc, "objc_getClass");
		void *(*sel)(const char *) = (void *(*)(const char *))dlsym(oc, "sel_registerName");
		void *send = dlsym(oc, "objc_msgSend");
		void *cls = getc ? getc("AVAudioTime") : 0;
		if (cls && sel && send) {
			double s = ((double (*)(void *, void *, u64))send)(cls, sel("secondsForHostTime:"), 3000000000ull);
			u64 h = ((u64 (*)(void *, void *, double))send)(cls, sel("hostTimeForSeconds:"), 3.0);
			printf("AVAudioTime secondsForHostTime:(3e9) %.6f (正しくは 3)、hostTimeForSeconds:(3) %llu (正しくは 3000000000)\n", s, h);
		} else {
			printf("AVAudioTime が無い\n");
		}
	}
	printf("taudio done\n");
	return 0;
}
