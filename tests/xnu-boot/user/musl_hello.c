/* X2 の試験: musl (Darwin の x86_64 向け) で作った C のプログラムを init として動かす */
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/utsname.h>
#include <unistd.h>

int main(int argc, char **argv)
{
	/* init には標準の入出力が無い。/dev/console を 0、1、2 にする */
	if (fcntl(0, F_GETFD) < 0) {
		open("/dev/console", O_RDWR);
		dup(0);
		dup(0);
	}
	struct utsname u;
	uname(&u);
	char *p = malloc(64);
	snprintf(p, 64, "%s", "malloc ok");
	printf("hello from musl on xnu: argc=%d argv0=%s %s %s pid=%d\n", argc, argv[0], u.sysname, p, getpid());
	free(p);
	return 5;
}
