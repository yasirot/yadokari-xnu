/*
 * SPDX-License-Identifier: MIT
 *
 * YdkTerm の su の窓口。root で動く (ydkinstalld が、mobile に下りる前に、自分を「su」の引数で起こす)。
 * 受け付けるのは、親をたどると YdkTerm (installd だけが書ける置き場にあり、署名の名前が org.yadokari.term) に行き着くプロセスだけ。
 * ほかのアプリからは root になれない。シェルは、mobile が書き換えられる写しでなく、アプリの束から SU_DIR の下に写したものを使う
 *
 * システム終了の係も兼ねる: ホストの窓を閉じると、共有フォルダに合図のファイル (HALT_ASK) ができる (src/ydkd-xnu/hostinput.c)。
 * ゲストからは消せない。ホストが次の起動の始めに消す
 */
#include "shell.h"
#include "su.h"
#include <stdbool.h>
#include <stddef.h>

int close(int fd);
long read(int fd, void *b, size_t n);
long write(int fd, const void *b, size_t n);
int bind(int fd, const void *a, uint32_t n);
int listen(int fd, int n);
int accept(int fd, void *a, uint32_t *n);
int getsockopt(int fd, int level, int name, void *v, uint32_t *n);
int fcntl(int fd, int cmd, ...);
int mkdir(const char *path, uint16_t mode);
int chmod(const char *path, uint16_t mode);
int chown(const char *path, unsigned uid, unsigned gid);
int unlink(const char *path);
int waitpid(int pid, int *st, int opt);
void (*signal(int sig, void (*f)(int)))(int);
int snprintf(char *s, size_t n, const char *fmt, ...);
size_t strlen(const char *s);
int strcmp(const char *a, const char *b);
int strncmp(const char *a, const char *b, size_t n);
char *strerror(int e);
int *__error(void);
int proc_pidpath(int pid, void *b, uint32_t n);
int proc_pidinfo(int pid, int flavor, uint64_t arg, void *b, int n);
int csops(int pid, unsigned op, void *b, size_t n);
int access(const char *path, int mode);
long time(long *t);
int reboot(int howto);
int reboot3(uint64_t flags, ...); /* libxpc。launchd に頼む (権限 com.apple.private.xpc.launchd.reboot) */

#define MOBILE     501
#define APP_ROOT   "/private/var/containers/Bundle/Application/"
#define APP_TAIL   "/YdkTerm.app/YdkTerm"
#define APP_IDENT  "org.yadokari.term"
#define ROOT_SHELL SU_DIR "/su"
#define MAX_LIVE   8
#define HALT_ASK   "/cores/ydk-ipa/shutdown"
#define HALT_WAIT  60 /* launchd がサービスを終わらせるのを待つ秒 */
#define RB_HALT    8

static struct {
	int conn, pid;
} live[MAX_LIVE];

/* pid から親をたどって YdkTerm を探す。見つかれば、その .app のフォルダを dir に */
static bool
from_term(int pid, char *dir, size_t cap)
{
	for (int depth = 0; pid > 1 && depth < 32; depth++) {
		char path[4096], id[256] = "";
		int n = proc_pidpath(pid, path, sizeof(path) - 1);
		if (n > 0) {
			path[n] = 0;
			size_t len = strlen(path), tail = strlen(APP_TAIL), root = strlen(APP_ROOT);
			/* csops の 11 = CS_OPS_IDENTITY。頭の 8 バイトは種類と長さ */
			if (len > root + tail && strncmp(path, APP_ROOT, root) == 0 && strcmp(path + len - tail, APP_TAIL) == 0 &&
			    csops(pid, 11, id, sizeof(id) - 1) == 0 && strcmp(id + 8, APP_IDENT) == 0) {
				path[len - strlen("/YdkTerm")] = 0;
				return snprintf(dir, cap, "%s", path) < (int)cap;
			}
		}
		uint32_t info[34] = { 0 }; /* struct proc_bsdinfo (PROC_PIDTBSDINFO)。[4] が親の pid */
		if (proc_pidinfo(pid, 3, 0, info, sizeof(info)) != sizeof(info)) {
			return false;
		}
		pid = (int)info[4];
	}
	return false;
}

static void
answer(int c, int err, const char *why, int fd)
{
	struct su_answer r = { SU_MAGIC, err, "" };
	snprintf(r.why, sizeof(r.why), "%s", why);
	struct su_cmsg cm = { sizeof(cm), 0xffff, 1 /* SCM_RIGHTS */, fd };
	struct su_iov iov = { &r, sizeof(r) };
	struct su_msg m = { NULL, 0, &iov, 1, fd >= 0 ? &cm : NULL, fd >= 0 ? sizeof(cm) : 0, 0 };
	(void)sendmsg(c, &m, 0);
}

/* 受け付けたら true (c は live が持つ) */
static bool
serve_one(int c, void (*say)(const char *fmt, ...))
{
	int peer = 0, slot = 0, pid = 0;
	uint32_t n = sizeof(peer);
	struct su_ask ask;
	struct su_pollfd p = { c, SU_POLLIN, 0 };
	char app[4096], bb[4200], list[4200];
	(void)fcntl(c, 2 /* F_SETFD */, 1);
	if (poll(&p, 1, 1000) != 1 || read(c, &ask, sizeof(ask)) != sizeof(ask) || ask.magic != SU_MAGIC ||
	    getsockopt(c, 0 /* SOL_LOCAL */, 2 /* LOCAL_PEERPID */, &peer, &n) != 0) {
		return false;
	}
	if (!from_term(peer, app, sizeof(app))) {
		say("su: pid %d を断った (YdkTerm の中からではない)", peer);
		answer(c, 1, "YdkTerm の中からだけ使える", -1);
		return false;
	}
	while (slot < MAX_LIVE && live[slot].pid != 0) {
		slot++;
	}
	if (slot == MAX_LIVE) {
		answer(c, 1, "root のシェルが多すぎる", -1);
		return false;
	}
	snprintf(bb, sizeof(bb), "%s/busybox", app);
	snprintf(list, sizeof(list), "%s/applets.txt", app);
	(void)mkdir("/private/var/root", 0750);
	int fd = shell_prepare(bb, list, ROOT_SHELL) == 0
	    ? shell_start(ROOT_SHELL, "/var/root", "root", ask.rows, ask.cols, &pid) : -1;
	if (fd < 0) {
		say("su: 起こせない: %s", shell_error());
		answer(c, 1, shell_error(), -1);
		return false;
	}
	answer(c, 0, "", fd);
	close(fd); /* 端末の親の側は su だけが持つ。su が終わればシェルに SIGHUP が届く */
	say("su: pid %d に root のシェル (pid %d) を渡した", peer, pid);
	live[slot].conn = c;
	live[slot].pid = pid;
	return true;
}

/* 合図があれば、launchd にサービスを終わらせてから電源を切ってもらう。launchd が断るか進まない時は、カーネルに直に頼む */
static void
halt_if_asked(void (*say)(const char *fmt, ...))
{
	static long since; /* 頼んだ時刻 */
	static bool forced;
	if (since == 0) {
		if (access(HALT_ASK, 0) != 0) {
			return;
		}
		since = time(NULL);
		say("システム終了を始める");
		int e = reboot3(RB_HALT);
		if (e == 0) {
			return;
		}
		say("launchd に断られた: %s", strerror(e));
	} else if (forced || time(NULL) - since < HALT_WAIT) {
		return;
	}
	forced = true;
	say("カーネルに直に電源を切ってもらう");
	if (reboot(RB_HALT) != 0) { /* ファイルシステムの書き出しは、この中でカーネルがする */
		say("電源を切れない: %s", strerror(*__error()));
	}
}

void
su_serve(void (*say)(const char *fmt, ...))
{
	struct su_addr a = { sizeof(a), 1, SU_SOCK };
	(void)signal(13 /* SIGPIPE */, (void (*)(int))1);
	(void)mkdir(SU_DIR, 0755);
	(void)chmod(SU_DIR, 0755);
	(void)unlink(SU_SOCK);
	int s = socket(1, 1, 0);
	if (s < 0 || fcntl(s, 2, 1) != 0 || bind(s, &a, sizeof(a)) != 0 || chown(SU_SOCK, MOBILE, MOBILE) != 0 ||
	    chmod(SU_SOCK, 0600) != 0 || listen(s, 4) != 0) {
		say("su: 窓口を作れない: %s", strerror(*__error()));
		if (s >= 0) {
			close(s);
		}
		s = -1; /* システム終了の係は続ける (poll は負の fd を見ない) */
	} else {
		say("su: 窓口を開いた");
	}
	for (;;) {
		bool any = false;
		for (int i = 0; i < MAX_LIVE; i++) {
			int st = 0;
			if (live[i].pid != 0 && waitpid(live[i].pid, &st, 1 /* WNOHANG */) == live[i].pid) {
				answer(live[i].conn, (st & 0x7f) != 0 ? 128 + (st & 0x7f) : st >> 8 & 0xff, "", -1);
				close(live[i].conn);
				live[i].pid = 0;
			}
			any = any || live[i].pid != 0;
		}
		halt_if_asked(say);
		struct su_pollfd p = { s, SU_POLLIN, 0 };
		if (poll(&p, 1, any ? 100 : 1000) == 1) {
			int c = accept(s, NULL, NULL);
			if (c >= 0 && !serve_one(c, say)) {
				close(c);
			}
		}
	}
}
