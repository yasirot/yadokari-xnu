/*
 * SPDX-License-Identifier: MIT
 *
 * ydkclip (ARM64 クロスビルド版): SDK なしで clang -target arm64-apple-macos13 + ld64.lld だけで
 * 組めるゲスト側クリップボード共有エージェント (LaunchAgent)。
 * AppKit / NSPasteboard と ObjC ランタイムは dlopen + objc_msgSend で引く。
 * 動作仕様は ydkclip.m と同一 (kern.ydk_clip_seq / kern.ydk_clip_text / kern.ydk_run)。
 */
#include <stddef.h>
#include <stdint.h>

typedef void *id;
typedef void *SEL;
typedef void *pthread_t;
typedef void *posix_spawn_file_actions_t;
typedef int pid_t;
typedef unsigned short mode_t;

extern void *__stderrp;
extern int *__error(void);
extern char ***_NSGetEnviron(void);

int fprintf(void *f, const char *fmt, ...);
int fflush(void *f);
void *malloc(size_t n);
void free(void *p);
size_t strlen(const char *s);
int strcmp(const char *a, const char *b);
void *memcpy(void *dst, const void *src, size_t n);
char *strerror(int err);
int usleep(unsigned usec);
int sysctlbyname(const char *name, void *oldp, size_t *oldlenp, void *newp, size_t newlen);
int posix_spawn_file_actions_init(posix_spawn_file_actions_t *fa);
int posix_spawn_file_actions_destroy(posix_spawn_file_actions_t *fa);
int posix_spawn_file_actions_addopen(posix_spawn_file_actions_t *fa, int fd, const char *path, int oflag, mode_t mode);
int posix_spawn_file_actions_adddup2(posix_spawn_file_actions_t *fa, int fd, int newfd);
int posix_spawn(pid_t *pid, const char *path, const posix_spawn_file_actions_t *fa, const void *attr, char *const argv[], char *const envp[]);
pid_t waitpid(pid_t pid, int *status, int options);
int pthread_create(pthread_t *t, const void *attr, void *(*fn)(void *), void *arg);
int pthread_detach(pthread_t t);
void *dlopen(const char *path, int mode);
void *dlsym(void *h, const char *name);
char *dlerror(void);

#define YDK_O_RDONLY 0x0000
#define YDK_O_WRONLY 0x0001
#define YDK_O_APPEND 0x0008
#define YDK_O_CREAT  0x0200
#define YDK_WNOHANG  1
#define YDK_ENOMEM   12
#define YDK_RTLD_NOW    2
#define YDK_RTLD_GLOBAL 8

#define RUN_MAX  1024
#define CLIP_MAX (1024 * 1024)

static void *g_msg;
static SEL (*g_sel)(const char *);
static id (*g_cls)(const char *);
static void *(*g_pool_push)(void);
static void (*g_pool_pop)(void *);
#define M(ret, ...) ((ret(*)(id, SEL, ##__VA_ARGS__))g_msg)

static char *dup_str(const char *s)
{
	if (!s)
		return NULL;
	size_t n = strlen(s);
	char *p = (char *)malloc(n + 1);
	if (!p)
		return NULL;
	memcpy(p, s, n + 1);
	return p;
}

static int run_poll(char *b, size_t cap)
{
	size_t l = cap;
	if (sysctlbyname("kern.ydk_run", b, &l, NULL, 0) != 0)
		return -1;
	b[cap - 1] = 0;
	return b[0] != 0;
}

static void run_one(const char *cmd)
{
	posix_spawn_file_actions_t fa = NULL;
	posix_spawn_file_actions_init(&fa);
	posix_spawn_file_actions_addopen(&fa, 0, "/dev/null", YDK_O_RDONLY, 0);
	posix_spawn_file_actions_addopen(&fa, 1, "/tmp/ydkrun.log", YDK_O_WRONLY | YDK_O_CREAT | YDK_O_APPEND, 0644);
	posix_spawn_file_actions_adddup2(&fa, 1, 2);
	char *argv[] = {"/bin/sh", "-c", (char *)cmd, NULL};
	pid_t pid = -1;
	char **envp = *_NSGetEnviron();
	int e = posix_spawn(&pid, "/bin/sh", &fa, NULL, argv, envp);
	posix_spawn_file_actions_destroy(&fa);
	if (e)
		fprintf(__stderrp, "ydkclip: 外からのコマンドを起こせない (%s)\n", strerror(e));
	else
		fprintf(__stderrp, "ydkclip: 外からのコマンドを起こした (pid %d)\n", pid);
	fflush(__stderrp);
}

static void *run_thread(void *arg)
{
	(void)arg;
	char b[RUN_MAX + 64];
	for (;;) {
		int r = run_poll(b, sizeof b);
		if (r < 0) {
			fprintf(__stderrp, "ydkclip: 外からの口が閉じた (%s)\n", strerror(*__error()));
			fflush(__stderrp);
			return NULL;
		}
		if (r > 0)
			run_one(b);
		while (waitpid(-1, NULL, YDK_WNOHANG) > 0) {
		}
		usleep(100 * 1000);
	}
}

static int64_t host_seq(void)
{
	int64_t s = -1;
	size_t l = sizeof s;
	if (sysctlbyname("kern.ydk_clip_seq", &s, &l, NULL, 0) != 0)
		return -1;
	return s;
}

static char *host_text(void)
{
	for (int i = 0; i < 3; i++) {
		size_t l = 0;
		if (sysctlbyname("kern.ydk_clip_text", NULL, &l, NULL, 0) != 0)
			return NULL;
		if (l > CLIP_MAX)
			return NULL;
		l += 64;
		char *b = (char *)malloc(l + 1);
		if (!b)
			return NULL;
		size_t got = l;
		if (sysctlbyname("kern.ydk_clip_text", b, &got, NULL, 0) == 0) {
			b[got < l ? got : l] = 0;
			return b;
		}
		int err = *__error();
		free(b);
		if (err != YDK_ENOMEM)
			return NULL;
	}
	return NULL;
}

static void host_set(const char *u)
{
	if (!u)
		return;
	size_t n = strlen(u);
	if (n == 0 || n > CLIP_MAX)
		return;
	if (sysctlbyname("kern.ydk_clip_text", NULL, NULL, (void *)u, n) != 0) {
		fprintf(__stderrp, "ydkclip: ホストに置けない (%s)\n", strerror(*__error()));
		fflush(__stderrp);
	}
}

int main(void)
{
	if (host_seq() < 0) {
		fprintf(__stderrp, "ydkclip: ホストのクリップボードの口 (kern.ydk_clip_seq) が無いので終わる\n");
		fflush(__stderrp);
		return 0;
	}
	void *libobjc = dlopen("/usr/lib/libobjc.A.dylib", YDK_RTLD_NOW | YDK_RTLD_GLOBAL);
	void *appkit = dlopen("/System/Library/Frameworks/AppKit.framework/AppKit", YDK_RTLD_NOW | YDK_RTLD_GLOBAL);
	if (!libobjc || !appkit) {
		fprintf(__stderrp, "ydkclip: AppKit/objc を開けない (%s)\n", dlerror() ? dlerror() : "?");
		fflush(__stderrp);
		return 1;
	}
	g_msg = dlsym(libobjc, "objc_msgSend");
	g_sel = (SEL (*)(const char *))dlsym(libobjc, "sel_registerName");
	g_cls = (id (*)(const char *))dlsym(libobjc, "objc_getClass");
	g_pool_push = (void *(*)(void))dlsym(libobjc, "objc_autoreleasePoolPush");
	g_pool_pop = (void (*)(void *))dlsym(libobjc, "objc_autoreleasePoolPop");
	if (!g_msg || !g_sel || !g_cls || !g_pool_push || !g_pool_pop) {
		fprintf(__stderrp, "ydkclip: objc 関数が見つからない\n");
		fflush(__stderrp);
		return 1;
	}

	void *outer = g_pool_push();
	SEL s_gen_pb = g_sel("generalPasteboard");
	SEL s_cc = g_sel("changeCount");
	SEL s_types = g_sel("types");
	SEL s_contains = g_sel("containsObject:");
	SEL s_clear = g_sel("clearContents");
	SEL s_set_str = g_sel("setString:forType:");
	SEL s_str_for = g_sel("stringForType:");
	SEL s_from_utf8 = g_sel("stringWithUTF8String:");
	SEL s_utf8 = g_sel("UTF8String");
	id c_pb = g_cls("NSPasteboard");
	id c_str = g_cls("NSString");
	id *p_type = (id *)dlsym(appkit, "NSPasteboardTypeString");
	id type_str = (p_type && *p_type) ? *p_type : M(id, const char *)(c_str, s_from_utf8, "public.utf8-plain-text");
	id pb = M(id)(c_pb, s_gen_pb);
	if (!pb || !type_str) {
		fprintf(__stderrp, "ydkclip: NSPasteboard を取れない\n");
		fflush(__stderrp);
		g_pool_pop(outer);
		return 1;
	}

	int64_t seen_seq = host_seq();
	long seen_cc = M(long)(pb, s_cc);
	char *last = NULL;

	/* 起動時: ゲストのペーストボードに文字が無ければホストの今の文字を置く */
	id types = M(id)(pb, s_types);
	unsigned char has_str = types ? M(unsigned char, id)(types, s_contains, type_str) : 0;
	if (!has_str) {
		char *t = host_text();
		if (t && t[0]) {
			id nst = M(id, const char *)(c_str, s_from_utf8, t);
			if (nst) {
				M(long)(pb, s_clear);
				M(unsigned char, id, id)(pb, s_set_str, nst, type_str);
				seen_cc = M(long)(pb, s_cc);
				last = t;
				t = NULL;
			}
		}
		free(t);
	}

	fprintf(__stderrp, "ydkclip: 始めた (arm64、ホストの番号 %lld)\n", (long long)seen_seq);
	fflush(__stderrp);

	{
		char b[RUN_MAX + 64];
		int r = run_poll(b, sizeof b);
		if (r >= 0) {
			if (r > 0)
				run_one(b);
			pthread_t t = NULL;
			if (pthread_create(&t, NULL, run_thread, NULL) == 0) {
				pthread_detach(t);
				fprintf(__stderrp, "ydkclip: 外からのコマンドを受ける\n");
				fflush(__stderrp);
			}
		}
	}

	for (;;) {
		void *pool = g_pool_push();
		long cc = M(long)(pb, s_cc);
		if (cc != seen_cc) {
			seen_cc = cc;
			id ns = M(id, id)(pb, s_str_for, type_str);
			const char *u = ns ? M(const char *)(ns, s_utf8) : NULL;
			if (u && u[0] && (!last || strcmp(u, last) != 0)) {
				host_set(u);
				free(last);
				last = dup_str(u);
			}
		}
		int64_t hs = host_seq();
		if (hs >= 0 && hs != seen_seq) {
			seen_seq = hs;
			char *t = host_text();
			if (t && (!last || strcmp(t, last) != 0)) {
				id nst = M(id, const char *)(c_str, s_from_utf8, t);
				if (nst) {
					M(long)(pb, s_clear);
					M(unsigned char, id, id)(pb, s_set_str, nst, type_str);
					seen_cc = M(long)(pb, s_cc);
					free(last);
					last = t;
					t = NULL;
				}
			}
			free(t);
		}
		g_pool_pop(pool);
		usleep(300 * 1000);
	}
	g_pool_pop(outer);
	return 0;
}
