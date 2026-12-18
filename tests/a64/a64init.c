/*
 * SPDX-License-Identifier: MIT
 *
 * arm64 の pid 1 の試し (internal/design/arm64.md の段 6、launchd を ARM に)。小さな環境の RAM ディスクで /sbin/launchd の名前で置き
 * (tests/a64/mkinitcpio.py)、ydk_a64_ok=launchd で arm64 として起こす。本物の launchd の代わりに:
 *   - 端末 (/dev/console) を 0、1、2 に開く (pid 1 は何も開いていない)
 *   - 子を posix_spawn で起こす時、launchd と同じく arm64 を binpref で頼む (パッチ 0058 が、名指しでない子を x86_64 にする)
 *   - arm64 の子 (tstate) と、x86_64 の busybox の sh を子として起こし、終わるのを待ち、その終了の値で終わる (pid 1 が終わると、小さな環境はいつもどおり止まる)
 * tests/a64/build-dyn.sh が作る (A64_DYN=a64init)
 */
#include <stddef.h>
#include <stdint.h>
int printf(const char *fmt, ...);
int open(const char *path, int flags, ...);
int dup2(int a, int b);
int getpid(void);
int getppid(void);
int *__error(void);
typedef void *posix_spawnattr_t;
int posix_spawnattr_init(posix_spawnattr_t *a);
int posix_spawnattr_setbinpref_np(posix_spawnattr_t *a, size_t count, int *pref, size_t *ocount);
int posix_spawn(int *pid, const char *path, const void *fa, const posix_spawnattr_t *a, char *const argv[], char *const envp[]);
int waitpid(int pid, int *status, int options);

#define CPU_TYPE_ARM64 0x0100000c

static int spawn(const char *path, char *const argv[], char *const envp[])
{
	posix_spawnattr_t a;
	posix_spawnattr_init(&a);
	int pref[1] = {CPU_TYPE_ARM64};
	size_t n = 0;
	posix_spawnattr_setbinpref_np(&a, 1, pref, &n);
	int pid = 0;
	int r = posix_spawn(&pid, path, NULL, &a, argv, envp);
	printf("a64init: posix_spawn %s (binpref arm64) → %d pid %d\n", path, r, pid);
	if (r != 0)
		return -1;
	int st = 0;
	waitpid(pid, &st, 0);
	printf("a64init: %s が終わった (状態 %#x)\n", path, st);
	return st;
}

int main(int argc, char **argv, char **envp)
{
	(void)argc;
	int fd = open("/dev/console", 2 /* O_RDWR */);
	if (fd >= 0) {
		if (fd != 0)
			dup2(fd, 0);
		dup2(0, 1);
		dup2(0, 2);
	}
	printf("a64init: arm64 の pid %d (親 %d、%s) で起きた\n", getpid(), getppid(), argv[0]);
	char *e1[] = {"/bin/echo", "a64init: x86_64 の子 (binpref arm64 を読み替えた)", NULL};
	spawn("/bin/echo", e1, envp);
	char *e2[] = {"/apple/tstate", NULL};
	spawn("/apple/tstate", e2, envp);
	/*
	 * x86_64 の sh に決めた行を走らせる (端末から読む sh は、上の試しの間に来た入力を、端末の設定の時に捨ててしまう)。
	 * x86_64 の sh から arm64 の子 (ls) も起こす
	 */
	char *sh[] = {"sh", "-c", "echo a64init-sh $$; /apple/ls -la /System >/dev/null; echo rc-ls-$?; exit 3", NULL};
	int st = spawn("/bin/sh", sh, envp);
	return st < 0 ? 1 : (st >> 8) & 0xff;
}
