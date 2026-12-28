/*
 * SPDX-License-Identifier: MIT
 *
 * ydkinstalld: ホストが置いた .ipa を、iOS (ydk_ios=1) の正規の道 (InstallCoordination → installd) で入れる、ゲスト側の常駐プログラム。
 * SDK なしで、clang -target arm64-apple-ios と ld64.lld だけで組む (tools/ios/build.ps1)。
 *
 * - 置き場: /cores/ydk-ipa/inbox (ホストの --a64 のフォルダの中。ゲストからは読むだけ)。3 秒おきに見る
 * - 入れ方は /usr/libexec/mobile_installation_proxy (Finder からアプリを入れる時の係) と同じ:
 *   +[IXAppInstallCoordinator installApplication:consumeSource:options:legacyProgressBlock:completion:]。権限も同じものを署名に付ける
 * - 済んだものの名前は Data の側に覚える (置き場は消せないため)。失敗したものも覚え、同じ名前では繰り返さない
 * - 結果は /dev/console に書く (ホストの console.log に「ydk_ipa:」で出る)
 *
 * 起こすのは launchd。iPhone では用の無い com.apple.peakpowermanagerd (Mac の一部の機種だけのもの) の実行ファイルの場所を、カーネル
 * (hostfs_ydk.c の ydk_ios_seed_ipa と user_ydk.c の ydk_a64_dsc_path) がここに読み替える。root で起きるので、mobile に下りてから仕事をする。
 * 下りる前に、自分を「su」の引数でもう 1 つ起こす。そちらは root のまま、YdkTerm の su の窓口になる (tools/ios/term/suserv.c)
 */
#include "../../ios/term/su.h"
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef void *id;
typedef void *SEL;
typedef const void *CFTypeRef;
typedef struct ydk_dir DIR;

struct dirent {
	uint64_t d_ino;
	uint64_t d_seekoff;
	uint16_t d_reclen;
	uint16_t d_namlen;
	uint8_t d_type;
	char d_name[1024];
};

int open(const char *path, int flags, ...);
int close(int fd);
long read(int fd, void *buf, size_t n);
long write(int fd, const void *buf, size_t n);
int unlink(const char *path);
int posix_spawn(int *pid, const char *path, const void *fa, const void *at, char *const argv[], char *const envp[]);
int mkdir(const char *path, uint16_t mode);
unsigned getuid(void);
int setuid(unsigned uid);
int setgid(unsigned gid);
int initgroups(const char *name, int gid);
int setenv(const char *name, const char *value, int over);
unsigned sleep(unsigned sec);
int vsnprintf(char *s, size_t n, const char *fmt, va_list ap);
int snprintf(char *s, size_t n, const char *fmt, ...);
size_t strlen(const char *s);
int strcmp(const char *a, const char *b);
char *strstr(const char *a, const char *b);
char *strerror(int e);
int *__error(void);
void *malloc(size_t n);
void free(void *p);
void *dlopen(const char *path, int mode);
char *dlerror(void);
DIR *opendir(const char *path);
struct dirent *readdir(DIR *d);
int closedir(DIR *d);

typedef void *dispatch_semaphore_t;
dispatch_semaphore_t dispatch_semaphore_create(long v);
long dispatch_semaphore_signal(dispatch_semaphore_t s);
long dispatch_semaphore_wait(dispatch_semaphore_t s, uint64_t t);
uint64_t dispatch_time(uint64_t when, int64_t delta);
void dispatch_release(void *o);
void *os_transaction_create(const char *name);

id objc_getClass(const char *name);
SEL sel_registerName(const char *name);
extern void objc_msgSend(void);
void *objc_autoreleasePoolPush(void);
void objc_autoreleasePoolPop(void *p);

extern const void *kCFBooleanTrue;
extern const char kCFTypeDictionaryKeyCallBacks, kCFTypeDictionaryValueCallBacks;
CFTypeRef CFDictionaryCreate(CFTypeRef a, const void **k, const void **v, long n, const void *kc, const void *vc);
CFTypeRef CFURLCreateFromFileSystemRepresentation(CFTypeRef a, const char *s, long n, bool dir);
CFTypeRef CFCopyDescription(CFTypeRef o);
bool CFStringGetCString(CFTypeRef s, char *buf, long n, unsigned enc);
void CFRelease(CFTypeRef o);
#define CFSTR(s) ((CFTypeRef)__builtin___CFStringMakeConstantString(s))

#define O_RDONLY  0x0000
#define O_WRONLY  0x0001
#define O_APPEND  0x0008
#define O_CREAT   0x0200
#define O_TRUNC   0x0400
#define O_NOCTTY  0x20000
#define O_CLOEXEC 0x1000000
#define MOBILE    501

#define INBOX   "/cores/ydk-ipa/inbox"
#define STAGING "/private/var/mobile/Media/PublicStaging"
#define STATE   "/private/var/mobile/Library/ydk-ipa"
#define DONE    STATE "/done"
#define SELF    SU_DIR "/ydkinstalld" /* hostfs_ydk.c の YDK_IPA_AGENT と同じ */
#define WAIT_SEC 900 /* 1 つのアプリを入れるのに待つ長さ */

static int con = -1;

static void
say(const char *fmt, ...)
{
	char b[1600];
	int h = snprintf(b, sizeof(b), "ydk_ipa: ");
	va_list ap;
	va_start(ap, fmt);
	int n = vsnprintf(b + h, sizeof(b) - (size_t)h - 1, fmt, ap);
	va_end(ap);
	n = n < 0 ? h : h + n;
	if (n > (int)sizeof(b) - 2) {
		n = (int)sizeof(b) - 2;
	}
	b[n++] = '\n';
	if (con >= 0) {
		(void)write(con, b, (size_t)n);
	}
}

/* 物の説明を、1 行 (改行は空白に) で書く。長いものは切り分ける */
static void
say_object(const char *what, CFTypeRef o)
{
	static char b[8192];
	CFTypeRef d = o != NULL ? CFCopyDescription(o) : NULL;
	if (d == NULL || !CFStringGetCString(d, b, sizeof(b), 0x08000100)) {
		say("%s: (説明なし)", what);
	} else {
		size_t n = strlen(b);
		for (size_t i = 0; i < n; i++) {
			if (b[i] == '\n' || b[i] == '\r') {
				b[i] = ' ';
			}
		}
		for (size_t i = 0; i < n; i += 1200) {
			char keep = 0;
			if (i + 1200 < n) {
				keep = b[i + 1200];
				b[i + 1200] = 0;
			}
			say("%s: %s", what, b + i);
			if (keep != 0) {
				b[i + 1200] = keep;
			}
		}
	}
	if (d != NULL) {
		CFRelease(d);
	}
}

/* 覚えの中に、この名前の行があるか */
static bool
is_done(const char *name)
{
	static char b[65536];
	int fd = open(DONE, O_RDONLY | O_CLOEXEC);
	if (fd < 0) {
		return false;
	}
	size_t n = 1;
	b[0] = '\n';
	for (;;) {
		long r = read(fd, b + n, sizeof(b) - 1 - n);
		if (r <= 0) {
			break;
		}
		n += (size_t)r;
	}
	close(fd);
	b[n] = 0;
	char want[1100];
	snprintf(want, sizeof(want), "\n%s\n", name);
	return strstr(b, want) != NULL;
}

static bool
mark_done(const char *name)
{
	int fd = open(DONE, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
	if (fd < 0) {
		say("覚えを書けない: %s", strerror(*__error()));
		return false;
	}
	char line[1100];
	int n = snprintf(line, sizeof(line), "%s\n", name);
	bool ok = write(fd, line, (size_t)n) == n;
	close(fd);
	return ok;
}

static bool
copy_file(const char *from, const char *to)
{
	const size_t cap = 1 << 20;
	char *b = malloc(cap);
	int in = open(from, O_RDONLY | O_CLOEXEC), out = -1;
	bool ok = false;
	if (b == NULL || in < 0) {
		say("%s を開けない: %s", from, strerror(*__error()));
		goto done;
	}
	out = open(to, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
	if (out < 0) {
		say("%s を作れない: %s", to, strerror(*__error()));
		goto done;
	}
	for (;;) {
		long r = read(in, b, cap);
		if (r == 0) {
			ok = true;
			break;
		}
		if (r < 0) {
			say("読めない: %s", strerror(*__error()));
			break;
		}
		long w = 0;
		while (w < r) {
			long k = write(out, b + w, (size_t)(r - w));
			if (k <= 0) {
				say("書けない: %s", strerror(*__error()));
				goto done;
			}
			w += k;
		}
	}
done:
	if (in >= 0) {
		close(in);
	}
	if (out >= 0) {
		close(out);
	}
	free(b);
	return ok;
}

static void
install(const char *name)
{
	id ix = objc_getClass("IXAppInstallCoordinator"), mio = objc_getClass("MIInstallOptions");
	if (ix == NULL || mio == NULL) {
		say("結果 失敗 %s (InstallCoordination の class が無い)", name);
		return;
	}
	char from[1400], to[1400];
	snprintf(from, sizeof(from), INBOX "/%s", name);
	snprintf(to, sizeof(to), STAGING "/%s", name);
	(void)mkdir("/private/var/mobile/Media", 0750);
	(void)mkdir(STAGING, 0755);
	say("始め %s", name);
	if (!copy_file(from, to)) {
		(void)unlink(to);
		say("結果 失敗 %s (写せない)", name);
		return;
	}
	void *pool = objc_autoreleasePoolPush();
	const void *k[1] = { CFSTR("AllowInstallLocalProvisioned") }, *v[1] = { kCFBooleanTrue };
	CFTypeRef dict = CFDictionaryCreate(NULL, k, v, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	CFTypeRef url = CFURLCreateFromFileSystemRepresentation(NULL, to, (long)strlen(to), false);
	id opt = ((id (*)(id, SEL))objc_msgSend)(mio, sel_registerName("alloc"));
	opt = ((id (*)(id, SEL, CFTypeRef))objc_msgSend)(opt, sel_registerName("initWithLegacyOptionsDictionary:"), dict);
	/* 待ち切れなかった時に、後から来た完了の知らせが使うので、semaphore は放さない */
	dispatch_semaphore_t sem = dispatch_semaphore_create(0);
	static volatile int state; /* 0: まだ、1: 入った、2: 失敗 */
	state = 0;
	void (^progress)(CFTypeRef) = ^(CFTypeRef d) {
		(void)d;
	};
	void (^completion)(CFTypeRef, CFTypeRef) = ^(CFTypeRef app, CFTypeRef err) {
		if (err != NULL) {
			say_object("誤り", err);
		} else {
			say_object("入った", app);
		}
		state = err != NULL ? 2 : 1;
		dispatch_semaphore_signal(sem);
	};
	((void (*)(id, SEL, CFTypeRef, bool, id, id, id))objc_msgSend)(ix,
	    sel_registerName("installApplication:consumeSource:options:legacyProgressBlock:completion:"), url, true, opt,
	    (id)progress, (id)completion);
	long late = dispatch_semaphore_wait(sem, dispatch_time(0, (int64_t)WAIT_SEC * 1000000000ll));
	say("結果 %s %s", late != 0 ? "時間切れ" : state == 1 ? "成功" : "失敗", name);
	(void)unlink(to); /* 入れる側が片付けていなければ */
	if (url != NULL) {
		CFRelease(url);
	}
	CFRelease(dict);
	objc_autoreleasePoolPop(pool);
}

/* 置き場から、まだ済んでいない .ipa を 1 つ選ぶ (名前の順) */
static bool
next_ipa(char *out, size_t cap)
{
	DIR *d = opendir(INBOX);
	bool got = false;
	if (d == NULL) {
		return false;
	}
	for (struct dirent *e; (e = readdir(d)) != NULL;) {
		size_t n = strlen(e->d_name);
		if (n < 5 || n >= cap || n > 250 || e->d_name[0] == '.' || strcmp(e->d_name + n - 4, ".ipa") != 0) {
			continue;
		}
		if ((!got || strcmp(e->d_name, out) < 0) && !is_done(e->d_name)) {
			snprintf(out, cap, "%s", e->d_name);
			got = true;
		}
	}
	closedir(d);
	return got;
}

int
main(int argc, char **argv)
{
	con = open("/dev/console", O_WRONLY | O_NOCTTY | O_CLOEXEC);
	if (argc == 2 && strcmp(argv[1], "su") == 0) {
		if (getuid() == 0) {
			su_serve(say);
		}
		return 1;
	}
	if (getuid() == 0) {
		int pid;
		char *const args[] = { (char *)"ydkinstalld", (char *)"su", NULL }, *const env[] = { NULL };
		int e = posix_spawn(&pid, SELF, NULL, NULL, args, env);
		if (e != 0) {
			say("su の窓口を起こせない: %s", strerror(e)); /* .ipa を入れる仕事は続ける */
		}
		if (initgroups("mobile", MOBILE) != 0 || setgid(MOBILE) != 0 || setuid(MOBILE) != 0) {
			say("mobile に下りられない: %s", strerror(*__error()));
			return 1;
		}
	}
	setenv("HOME", "/var/mobile", 1);
	setenv("CFFIXED_USER_HOME", "/var/mobile", 1);
	setenv("USER", "mobile", 1);
	setenv("LOGNAME", "mobile", 1);
	(void)os_transaction_create("ydk.ipa"); /* 暇な時に launchd に終わらされないように、持ち続ける */
	(void)mkdir(STATE, 0755);
	static const char *const libs[] = {
		"/System/Library/Frameworks/Foundation.framework/Foundation",
		"/System/Library/PrivateFrameworks/MobileInstallation.framework/MobileInstallation",
		"/System/Library/PrivateFrameworks/InstallCoordination.framework/InstallCoordination",
	};
	for (unsigned i = 0; i < sizeof(libs) / sizeof(libs[0]); i++) {
		if (dlopen(libs[i], 2) == NULL) {
			say("dlopen: %s", dlerror());
			return 1;
		}
	}
	say("待っている (" INBOX "、uid %u)", getuid());
	for (;;) {
		char name[256];
		if (next_ipa(name, sizeof(name))) {
			/* 先に覚える: 入れる途中で落ちても、起動のたびに繰り返さない。覚えられなければ何もしない */
			if (!mark_done(name)) {
				return 1;
			}
			install(name);
			continue;
		}
		sleep(3);
	}
}
