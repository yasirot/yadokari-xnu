/*
 * SPDX-License-Identifier: MIT
 *
 * iOS のアプリの中から、端末 (pty) の上でシェルを起こす。シェルは、このリポジトリの x86_64 の busybox (tools/userland)。カーネルが
 * x86_64 なので、arm64 のアプリの子として、訳さずにそのまま動く (本物の iPhone では動かない)
 */
#include "shell.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

int open(const char *path, int flags, ...);
int close(int fd);
long read(int fd, void *b, size_t n);
long write(int fd, const void *b, size_t n);
int ioctl(int fd, unsigned long req, ...);
int fcntl(int fd, int cmd, ...);
int mkdir(const char *path, uint16_t mode);
int unlink(const char *path);
int rename(const char *a, const char *b);
int symlink(const char *to, const char *path);
int chmod(const char *path, uint16_t mode);
int posix_openpt(int flags);
int grantpt(int fd);
int unlockpt(int fd);
char *ptsname(int fd);
int kill(int pid, int sig);
int waitpid(int pid, int *st, int opt);
int usleep(unsigned us);
int snprintf(char *s, size_t n, const char *fmt, ...);
size_t strlen(const char *s);
int memcmp(const void *a, const void *b, size_t n);
char *strerror(int e);
int *__error(void);
void *malloc(size_t n);
void free(void *p);
typedef void *spawn_t; /* posix_spawnattr_t と posix_spawn_file_actions_t (Darwin ではどちらもポインター) */
int posix_spawn(int *pid, const char *path, const spawn_t *fa, const spawn_t *at, char *const argv[], char *const envp[]);
int posix_spawnattr_init(spawn_t *a);
int posix_spawnattr_destroy(spawn_t *a);
int posix_spawnattr_setflags(spawn_t *a, short f);
int posix_spawnattr_setsigdefault(spawn_t *a, const uint32_t *s);
int posix_spawnattr_setsigmask(spawn_t *a, const uint32_t *s);
int posix_spawn_file_actions_init(spawn_t *a);
int posix_spawn_file_actions_destroy(spawn_t *a);
int posix_spawn_file_actions_addopen(spawn_t *a, int fd, const char *path, int flags, uint16_t mode);
int posix_spawn_file_actions_adddup2(spawn_t *a, int from, int to);

#define O_RDONLY   0x0000
#define O_WRONLY   0x0001
#define O_RDWR     0x0002
#define O_CREAT    0x0200
#define O_TRUNC    0x0400
#define O_NOCTTY   0x20000
#define O_CLOEXEC  0x1000000
#define TIOCSWINSZ 0x80087467ul
#define SPAWN_FLAGS (0x0004 | 0x0008 | 0x0400 | 0x4000) /* SETSIGDEF、SETSIGMASK、SETSID、CLOEXEC_DEFAULT */
#define EINTR      4
#define EAGAIN     35

struct winsize {
	uint16_t row, col, x, y;
};

static char errbuf[512];

static int
fail(const char *what)
{
	snprintf(errbuf, sizeof(errbuf), "%s: %s", what, strerror(*__error()));
	return -1;
}

const char *
shell_error(void)
{
	return errbuf;
}

/* ファイルを丸ごと読む (終わりに 0 を足す)。呼んだ側が free する */
static char *
slurp(const char *path, size_t *len)
{
	const size_t cap = 4 << 20;
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0) {
		return NULL;
	}
	char *b = malloc(cap + 1);
	size_t n = 0;
	for (long r; b != NULL && n < cap && (r = read(fd, b + n, cap - n)) > 0;) {
		n += (size_t)r;
	}
	close(fd);
	if (b != NULL) {
		b[n] = 0;
	}
	*len = n;
	return b;
}

/* 実行ファイルを from から exe に写す */
static int
copy_exe(const char *from, const char *exe)
{
	char tmp[1300];
	size_t n = 0, m = 0;
	snprintf(tmp, sizeof(tmp), "%s.new", exe);
	char *want = slurp(from, &n), *have = slurp(exe, &m);
	if (want == NULL || n == 0) {
		free(want);
		free(have);
		return fail(from);
	}
	/* アプリの束の中のものは、入れる時に実行の印が落ちるかもしれないので、こちらに写して使う。中身が同じなら触らない */
	if (have == NULL || n != m || memcmp(want, have, n) != 0) {
		(void)unlink(tmp);
		int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0755);
		bool ok = fd >= 0 && write(fd, want, n) == (long)n;
		if (fd >= 0) {
			close(fd);
		}
		if (!ok || chmod(tmp, 0755) != 0 || rename(tmp, exe) != 0) {
			free(want);
			free(have);
			return fail(tmp);
		}
	}
	free(want);
	free(have);
	return 0;
}

int
shell_add(const char *dir, const char *name, const char *from)
{
	char exe[1200];
	snprintf(exe, sizeof(exe), "%s/bin/%s", dir, name);
	return copy_exe(from, exe);
}

int
shell_prepare(const char *busybox, const char *applets, const char *dir)
{
	char exe[1024], bin[1024], link[1200];
	size_t n = 0;
	snprintf(exe, sizeof(exe), "%s/busybox", dir);
	snprintf(bin, sizeof(bin), "%s/bin", dir);
	(void)mkdir(dir, 0755);
	(void)mkdir(bin, 0755);
	if (copy_exe(busybox, exe) != 0) {
		return -1;
	}
	char *list = slurp(applets, &n);
	if (list == NULL) {
		return fail(applets);
	}
	for (char *p = list; *p != 0;) {
		char *e = p;
		while (*e != 0 && *e != '\n' && *e != '\r') {
			e++;
		}
		char end = *e;
		*e = 0;
		if (*p != 0) {
			snprintf(link, sizeof(link), "%s/%s", bin, p);
			(void)symlink("../busybox", link); /* もうあれば、そのまま */
		}
		p = end != 0 ? e + 1 : e;
	}
	free(list);
	return 0;
}

int
shell_start(const char *dir, const char *home, const char *user, int rows, int cols, int *pid)
{
	int fd = posix_openpt(O_RDWR | O_NOCTTY | O_CLOEXEC);
	if (fd < 0) {
		return fail("posix_openpt");
	}
	const char *name;
	if (grantpt(fd) != 0 || unlockpt(fd) != 0 || (name = ptsname(fd)) == NULL) {
		(void)fail("grantpt");
		close(fd);
		return -1;
	}
	char tty[128], exe[1024], path[1200], env_home[1100], env_dir[1100], env_user[64], env_log[64];
	snprintf(tty, sizeof(tty), "%s", name);
	snprintf(exe, sizeof(exe), "%s/busybox", dir);
	snprintf(path, sizeof(path), "PATH=%s/bin:/usr/local/bin:/usr/bin:/bin:/usr/sbin:/sbin", dir);
	snprintf(env_home, sizeof(env_home), "HOME=%s", home);
	snprintf(env_dir, sizeof(env_dir), "SHELL=%s/bin/ash", dir);
	snprintf(env_user, sizeof(env_user), "USER=%s", user);
	snprintf(env_log, sizeof(env_log), "LOGNAME=%s", user);
	/*
	 * XNU の posix_spawn の SETSID は、ファイルを開いた後に効くので、そこで開いた端末は制御端末にならない (Ctrl+C が効かない)。
	 * セッションの頭になった ash に、自分で端末を一度開かせる (O_NOCTTY なしで開くと、XNU が制御端末にする。「<>」は O_CREAT が付いて断られる)。初めから端末につないで
	 * おくのは、うまくいかない時の理由を画面に出すためと、開き直すまでに親の読みが「終わり」にならないため
	 */
	static const char boot[] = "cd \"$HOME\" 2>/dev/null; : <\"$1\"; exec \"$0\" ash -l";
	char *const argv[] = { (char *)"busybox", (char *)"ash", (char *)"-c", (char *)boot, exe, tty, NULL };
	char *const envp[] = { path, env_home, env_dir, (char *)"TERM=xterm-256color", (char *)"LANG=en_US.UTF-8", env_user,
		env_log, (char *)"PS1=\\w \\$ ", (char *)"TMPDIR=/tmp", NULL };
	spawn_t at, fa;
	const uint32_t all = 0xffffffff, none = 0;
	posix_spawnattr_init(&at);
	posix_spawnattr_setflags(&at, SPAWN_FLAGS);
	posix_spawnattr_setsigdefault(&at, &all);
	posix_spawnattr_setsigmask(&at, &none);
	posix_spawn_file_actions_init(&fa);
	posix_spawn_file_actions_addopen(&fa, 0, tty, O_RDWR | O_NOCTTY, 0);
	posix_spawn_file_actions_adddup2(&fa, 0, 1);
	posix_spawn_file_actions_adddup2(&fa, 0, 2);
	int slave = open(tty, O_RDWR | O_NOCTTY | O_CLOEXEC);
	shell_resize(slave >= 0 ? slave : fd, rows, cols);
	int err = posix_spawn(pid, exe, &fa, &at, argv, envp);
	posix_spawnattr_destroy(&at);
	posix_spawn_file_actions_destroy(&fa);
	if (slave >= 0) {
		close(slave);
	}
	if (err != 0) {
		close(fd);
		*__error() = err;
		return fail("posix_spawn");
	}
	(void)fcntl(fd, 4 /* F_SETFL */, 4 /* O_NONBLOCK */); /* 大きな貼り付けで、読む側と書く側が待ち合って固まらないように */
	return fd;
}

long
shell_read(int fd, void *b, unsigned long n)
{
	long r = read(fd, b, n);
	return r < 0 ? (*__error() == EAGAIN || *__error() == EINTR ? -1 : 0) : r;
}

void
shell_resize(int fd, int rows, int cols)
{
	struct winsize w = { (uint16_t)rows, (uint16_t)cols, 0, 0 };
	(void)ioctl(fd, TIOCSWINSZ, &w);
}

int
shell_write(int fd, const char *b, unsigned long n)
{
	for (int tries = 0; n > 0;) {
		long w = write(fd, b, n);
		if (w > 0) {
			b += w;
			n -= (unsigned long)w;
			tries = 0;
		} else if (w < 0 && (*__error() == EINTR || *__error() == EAGAIN) && tries++ < 100) {
			usleep(1000);
		} else {
			return -1;
		}
	}
	return 0;
}

void
shell_end(int fd, int pid)
{
	int st;
	close(fd);
	(void)kill(pid, 1); /* SIGHUP */
	for (int i = 0; i < 20 && waitpid(pid, &st, 1 /* WNOHANG */) == 0; i++) {
		usleep(10000);
	}
}
