/*
 * host_info(HOST_BASIC_INFO) の CPU の種類 (パッチ 0068)。arm64 のプロセスには、sysctl の hw.cputype と同じ arm64 (0x100000c) と答える。
 * 違っていると、Xcode 27.3 の CoreSimulatorService が「使える arch が無い」と見て落ちる。A64_DYN_ARCH=x86_64 で作れば、x86_64 への答えが前のままかも見られる
 */
int printf(const char *, ...);
unsigned mach_host_self(void);
int host_info(unsigned, int, int *, unsigned *);
int sysctlbyname(const char *, void *, unsigned long *, void *, unsigned long);
int
main(void)
{
	int bad = 0, ty = 0, st = 0;
	unsigned long n = sizeof(int);
	sysctlbyname("hw.cputype", &ty, &n, 0, 0);
	n = sizeof(int);
	sysctlbyname("hw.cpusubtype", &st, &n, 0, 0);
	/* 5: 古い形の大きさ、12: 今の大きさ */
	for (unsigned want = 5; want <= 12; want += 7) {
		int v[16] = { 0 };
		unsigned c = want;
		int r = host_info(mach_host_self(), 1, v, &c);
		/* v: max_cpus, avail_cpus, memory_size, cpu_type, cpu_subtype, cpu_threadtype */
#if defined(__arm64__)
		int ok = r == 0 && c == want && v[3] == 0x100000c && v[4] == 2 && v[5] == 0 && (ty == v[3] && st == v[4]);
#else
		int ok = r == 0 && c == want && (v[3] & 0xffffff) == 7;
#endif
		bad += !ok;
		printf("thinfo: %s count %u -> %u rc %d cpu_type %#x subtype %d threadtype %d cpus %d/%d (sysctl %#x %d)\n", ok ? "ok" : "NG", want, c, r, v[3], v[4],
		    v[5], v[1], v[0], ty, st);
	}
	printf("thinfo: 外れ %d\n", bad);
	return bad;
}