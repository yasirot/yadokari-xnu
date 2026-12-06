// 本物の Mac で動かす: cc -o t sbx-cpath.c && ./t (macmini の /Volumes/ext_hdd/yadokari-xnu/sbx-cpath で 12-05 に動かした。
// 結果は internal/todo/decisions-2026-12-04.md の「サンドボックスの代役のコンテナの問い」)
// コンテナを持たないプロセスに、Sandbox.kext の call 4 (コンテナのパスを問う) が何を返すかを見る
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

extern int sandbox_container_path_for_pid(pid_t pid, char *buf, size_t len);
extern int __mac_syscall(const char *policy, int call, void *arg);

static void raw(pid_t pid, int flag)
{
	char buf[1024];
	memset(buf, '?', sizeof(buf));
	buf[sizeof(buf) - 1] = 0;
	uint64_t a[5] = {(uint64_t)pid, 0, (uint64_t)(uintptr_t)buf, sizeof(buf), (uint64_t)flag};
	errno = 0;
	int r = __mac_syscall("Sandbox", 4, a);
	printf("raw call 4 pid %d flag %d: r=%d errno=%d (%s) buf[0]=0x%02x\n", pid, flag, r, errno, strerror(errno),
	    (unsigned char)buf[0]);
}

int main(void)
{
	char buf[1024];
	memset(buf, '?', sizeof(buf));
	buf[sizeof(buf) - 1] = 0;
	errno = 0;
	int r = sandbox_container_path_for_pid(getpid(), buf, sizeof(buf));
	printf("lib self: r=%d errno=%d (%s) buf[0]=0x%02x\n", r, errno, strerror(errno), (unsigned char)buf[0]);
	errno = 0;
	r = sandbox_container_path_for_pid(1, buf, sizeof(buf));
	printf("lib launchd: r=%d errno=%d (%s)\n", r, errno, strerror(errno));
	raw(getpid(), 0);
	raw(1, 0);
	raw(99999, 0);
	raw(getppid(), 0);
	printf("getppid=%d uid=%d\n", getppid(), getuid());
	return 0;
}
