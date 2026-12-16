/*
 * arm64 のプロセスに見せる CPU の名乗りの試験 (src/xnu-arch/user_ydk.c の a64_sysctl)。build-dyn.sh が作る。
 * 名前で聞いた値、大きさだけを聞く形、入れ物が小さい時の答え、知らない名前、表に無い名前 (XNU が答える) を見る
 */
typedef unsigned long u64;
extern int printf(const char *, ...);
extern int sysctlbyname(const char *, void *, u64 *, void *, u64);
extern int strcmp(const char *, const char *);
extern int *__error(void);

static int bad;
static void num(const char *n, int want)
{
	int v = -1;
	u64 l = sizeof v;
	int r = sysctlbyname(n, &v, &l, 0, 0);
	if (r != 0 || v != want || l != 4) {
		printf("cpuid: NG %s = %d (期待 %d)、戻り値 %d、大きさ %lu\n", n, v, want, r, l);
		bad++;
	}
}
int main(void)
{
	char s[64] = "";
	u64 l = sizeof s;
	int r = sysctlbyname("machdep.cpu.brand_string", s, &l, 0, 0);
	printf("cpuid: %s (%d、%lu)\n", s, r, l);
	bad += r != 0 || strcmp(s, "Apple M1 (Virtual)") != 0 || l != 19;
	l = 0;
	bad += sysctlbyname("hw.machine", 0, &l, 0, 0) != 0 || l != 6; /* 大きさだけ */
	l = 3;
	bad += sysctlbyname("hw.machine", s, &l, 0, 0) != -1 || *__error() != 12 || l != 3; /* 小さい入れ物: ENOMEM */
	num("hw.optional.arm64", 1);
	num("hw.cputype", 0x0100000c);
	num("hw.cpusubtype", 2);
	num("hw.cpufamily", 0x1b588bb3);
	num("sysctl.proc_translated", 0);
	num("hw.optional.arm.FEAT_LSE2", 1);
	num("hw.optional.arm.FEAT_SME", 0);
	l = sizeof s;
	bad += sysctlbyname("hw.nosuch", s, &l, 0, 0) != -1 || *__error() != 2; /* ENOENT */
	int n = 0;
	l = sizeof n;
	bad += sysctlbyname("hw.ncpu", &n, &l, 0, 0) != 0 || n < 1; /* XNU の答え */
	printf("cpuid: %s\n", bad ? "NG" : "OK (違い 0)");
	return bad != 0;
}
