/*
 * Sandbox.kext の働きの試験 (internal/design/arm64.md の「arm64 だけの kext」)。libsandbox で決まりを作って自分に掛け、断るべき操作が
 * EPERM になり、許す操作が通ることと、sandbox_check と extension を確かめる。かける前と後で open / stat の 1 回の時間も測る。
 * 本物の Sandbox.kext (x86_64 のもの、または arm64e のものを a64k で) を入れた小さな環境で走らせる。終わりに外れの数を rc で返す
 */
int printf(const char *, ...);
void *dlopen(const char *, int);
void *dlsym(void *, const char *);
char *dlerror(void);
int open(const char *, int, ...);
int close(int);
int access(const char *, int);
int fork(void);
int getpid(void);
int waitpid(int, int *, int);
void _exit(int);
int socket(int, int, int);
int bind(int, const void *, unsigned);
int unlink(const char *);
int sysctlbyname(const char *, void *, unsigned long *, void *, unsigned long);
unsigned long long mach_absolute_time(void);
int mach_timebase_info(unsigned *);
int *__error(void);
int sandbox_check(int, const char *, int, ...);
char *sandbox_extension_issue_file(const char *, const char *, unsigned);
long long sandbox_extension_consume(const char *);

struct prof { char *builtin; unsigned char *bytecode; unsigned long len; };
static int bad;
static void
want(const char *what, int got, int exp)
{
	if (got != exp)
		bad++;
	printf("tsbx: %s %s (%d%s)\n", got == exp ? "ok " : "NG ", what, got, got == exp ? "" : "。違う");
}
/* 0 なら通った、そうでなければ errno */
static int
topen(const char *p, int fl)
{
	int fd = open(p, fl, 0644);
	if (fd < 0)
		return *__error();
	close(fd);
	return 0;
}
static unsigned tb[2];
static unsigned
nsper(int kind)
{
	unsigned long long a = mach_absolute_time();
	for (int i = 0; i < 2000; i++) {
		if (kind == 0)
			(void)topen("/etc/passwd", 0);
		else
			(void)access("/etc/passwd", 0);
	}
	return (unsigned)((mach_absolute_time() - a) * tb[0] / tb[1] / 2000);
}

int
main(int argc, char **argv)
{
	(void)argc, (void)argv;
	mach_timebase_info(tb);
	want("掛ける前: /etc/motd を開ける", topen("/etc/motd", 0), 0);
	/* ydk_a64k_stat=1 なら、open だけと access だけの測りを 1 つずつカーネルに出させる */
	int sv;
	unsigned long sn = sizeof sv;
	sysctlbyname("kern.ydk_a64k_stat", &sv, &sn, 0, 0);
	unsigned o0 = nsper(0);
	sn = sizeof sv;
	sysctlbyname("kern.ydk_a64k_stat", &sv, &sn, 0, 0);
	unsigned a0 = nsper(1);
	sn = sizeof sv;
	sysctlbyname("kern.ydk_a64k_stat", &sv, &sn, 0, 0);
	want("掛ける前: sandbox_check は掛かっていないと答える", sandbox_check(getpid(), 0, 0), 0);
	char *ext = sandbox_extension_issue_file("com.apple.app-sandbox.read", "/etc/group", 0);
	want("extension を作れる", ext != 0, 1);

	void *h = dlopen("/usr/lib/libsandbox.1.dylib", 1);
	if (!h) {
		printf("tsbx: %s\n", dlerror());
		return 1;
	}
	void *(*mk)(void) = (void *(*)(void))dlsym(h, "sandbox_create_params");
	struct prof *(*cs)(const char *, void *, char **) = (struct prof *(*)(const char *, void *, char **))dlsym(h, "sandbox_compile_string");
	int (*ap)(struct prof *) = (int (*)(struct prof *))dlsym(h, "sandbox_apply");
	char *e = 0;
	struct prof *b = cs("(version 1)(allow default)"
	    "(deny file-read* (literal \"/etc/motd\"))"
	    "(deny file-read-data (literal \"/etc/group\"))"
	    "(allow file-read* (require-all (literal \"/etc/group\") (extension \"com.apple.app-sandbox.read\")))"
	    "(deny file-write* (subpath \"/etc\"))"
	    "(deny file-read* (regex #\"^/etc/pro.*e$\"))"
	    "(deny process-fork)"
	    "(deny network-bind)"
	    "(deny sysctl-read (sysctl-name \"kern.osversion\"))", mk(), &e);
	if (!b) {
		printf("tsbx: 決まりを作れない: %s\n", e ? e : "?");
		return 1;
	}
	printf("tsbx: 決まり %lu バイト、操作 %u 個\n", b->len, *(unsigned short *)(void *)(b->bytecode + 4));
	int r = ap(b);
	want("決まりを掛ける", r == 0 ? 0 : *__error(), 0);
	want("sandbox_check は掛かっていると答える", sandbox_check(getpid(), 0, 0), 1);
	want("literal: /etc/motd は断る", topen("/etc/motd", 0), 1);
	want("許す: /etc/passwd は開ける", topen("/etc/passwd", 0), 0);
	want("regex: /etc/profile は断る", topen("/etc/profile", 0), 1);
	want("subpath: /etc の下に作るのは断る", topen("/etc/tsbx", 0x0201), 1);
	want("許す: /tmp の下には作れる", topen("/tmp/tsbx", 0x0201), 0);
	unlink("/tmp/tsbx");
	want("extension の前: /etc/group は断る", topen("/etc/group", 0), 1);
	if (ext != 0)
		want("extension を受け取る", sandbox_extension_consume(ext) >= 0, 1);
	/* 本来の組み合わせ (26 のユーザーランドと 26 の x86_64 の kext) でも、この決まりの書き方と ramfs では開けない。数えずに見せるだけ */
	printf("tsbx: 参考 extension の後の /etc/group: %d (26 の本物どうしでも 1)\n", topen("/etc/group", 0));
	want("sandbox_check: file-read-data /etc/motd は断る", sandbox_check(getpid(), "file-read-data", 1, "/etc/motd"), 1);
	want("sandbox_check: file-read-data /etc/passwd は許す", sandbox_check(getpid(), "file-read-data", 1, "/etc/passwd"), 0);
	int p = fork();
	if (p == 0)
		_exit(0);
	want("fork は断る", p < 0 ? *__error() : 0, 1);
	if (p > 0)
		waitpid(p, 0, 0);
	int sk = socket(2, 1, 0);
	unsigned char sa[16] = {16, 2, 0, 0, 127, 0, 0, 1};
	want("network-bind は断る", bind(sk, sa, 16) < 0 ? *__error() : 0, 1);
	char buf[64];
	unsigned long n = sizeof buf;
	want("sysctl: kern.osversion は断る", sysctlbyname("kern.osversion", buf, &n, 0, 0) < 0 ? *__error() : 0, 1);
	n = sizeof buf;
	want("sysctl: kern.ostype は読める", sysctlbyname("kern.ostype", buf, &n, 0, 0) < 0 ? *__error() : 0, 0);
	unsigned o1 = nsper(0), a1 = nsper(1);
	printf("tsbx: 速さ open+close %u → %u ns、access %u → %u ns (掛ける前 → 後)\n", o0, o1, a0, a1);
	printf("tsbx: 外れ %d\n", bad);
	return bad != 0;
}