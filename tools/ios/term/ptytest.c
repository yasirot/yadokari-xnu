/*
 * SPDX-License-Identifier: MIT
 *
 * YdkTerm の、画面の要らない部分 (shell.c と term.c) を、iOS の小さな環境 (exp/ios/sigprobe.ps1。target.img は使わない) で試す:
 *   ptytest busybox applets.txt 作業フォルダ
 * シェルを起こし、下の行を打ち込んで、端末の画面と履歴を文字で出す。終わりに su のパスを足すと、mobile に下りて、su で root になる所を試す
 */
#include "shell.h"
#include "term.h"

int printf(const char *fmt, ...);
int usleep(unsigned us);
int setuid(unsigned uid);
int setgid(unsigned gid);
size_t strlen(const char *s);
char *strstr(const char *a, const char *b);

static int fd = -1;

static void
reply(void *ctx, const char *b, size_t n)
{
	(void)ctx;
	(void)shell_write(fd, b, n);
}

static struct term *t;
static bool ended;

static void
pump(int ms)
{
	char b[4096];
	for (int i = 0; i < ms / 20 && !ended; i++) {
		long r;
		while ((r = shell_read(fd, b, sizeof(b))) > 0) {
			term_feed(t, b, (size_t)r);
		}
		ended = r == 0;
		usleep(20000);
	}
}

static bool
show(const char *want)
{
	bool hit = false;
	for (int r = -term_history(t); r < term_rows(t); r++) {
		int n;
		char line[512];
		size_t k = 0;
		const struct term_cell *c = term_line(t, r, &n);
		for (int i = 0; i < n && k < sizeof(line) - 1; i++) {
			line[k++] = c[i].ch == 0 ? ' ' : c[i].ch < 0x80 ? (char)c[i].ch : '?';
		}
		while (k > 0 && line[k - 1] == ' ') {
			k--;
		}
		line[k] = 0;
		if (want == NULL && k > 0) {
			printf("ptytest| %s\n", line);
		}
		hit = hit || (want != NULL && strstr(line, want) != NULL);
	}
	return hit;
}

int
main(int argc, char **argv)
{
	int pid = 0, bad = 0;
	const bool su = argc == 5;
	if ((su && (setgid(501) != 0 || setuid(501) != 0)) || (argc != 4 && !su) || shell_prepare(argv[1], argv[2], argv[3]) != 0 ||
	    (su && shell_add(argv[3], "su", argv[4]) != 0) || (fd = shell_start(argv[3], "/", su ? "mobile" : "root", 24, 60, &pid)) < 0) {
		printf("ptytest: 起こせない: %s\n", shell_error());
		return 1;
	}
	t = term_new(24, 60, reply, NULL);
	/* 打つ文字、待つ長さ、画面に出るはずのもの。打った文字そのものには当たらない形にする */
	struct step {
		const char *in;
		int ms;
		const char *want;
	};
	static const struct step plain[] = {
		{ "", 1500, "~#" }, /* 小さな環境では root。行の終わりの空白は落ちる */
		{ "echo A$((40+2))Z; tty\r", 1000, "A42Z" },
		{ "echo size $(stty size)\r", 1500, "size 24 60" },
		{ "sleep 30; echo rc=$?\r", 1000, NULL },
		{ "\003", 1500, NULL },
		{ "echo after$((1+1))\r", 1000, "after2" },
		{ "ls -d /bi* | wc -l | sed s/^/n=/\r", 2000, "n=" },
		{ "ls / | head -3; uname -a; id\r", 2500, "Darwin" },
		{ "/ios/ptytest; echo child=$?\r", 6000, "child=1" }, /* シェルから arm64 のプログラム */
	};
	static const struct step root[] = {
		{ "echo m$(id -u)m; touch /private/var/root/no 2>/dev/null || echo de""nied\r", 2000, "m501m" },
		{ "", 100, "denied" },
		{ "su\r", 3000, NULL },
		{ "echo r$(id -u)r $USER $HOME; tty\r", 1500, "r0r root /var/root" },
		{ "touch /private/var/root/yes && echo wro""te\r", 1000, "wrote" },
		{ "sleep 30; echo rc=$?\r", 1000, NULL },
		{ "\003", 1500, NULL },
		{ "echo after$((1+1))\r", 1000, "after2" },
		{ NULL, 1000, NULL }, /* 端末の大きさを変える */
		{ "echo s$(stty size)s\r", 1500, "s20 50s" },
		{ "exit 7\r", 1500, NULL },
		{ "echo back$?-$(id -u)\r", 1500, "back7-501" },
		{ "stty -a | grep -c -w icanon | sed s/^/canon=/\r", 1500, "canon=1" },
	};
	const struct step *step = su ? root : plain;
	for (size_t i = 0; i < (su ? sizeof(root) / sizeof(root[0]) : sizeof(plain) / sizeof(plain[0])); i++) {
		if (step[i].in == NULL) {
			shell_resize(fd, 20, 50);
			term_resize(t, 20, 50);
		} else {
			(void)shell_write(fd, step[i].in, strlen(step[i].in));
		}
		pump(step[i].ms);
		if (step[i].want != NULL && !show(step[i].want)) {
			printf("ptytest: BAD 段 %d に \"%s\" が無い\n", (int)i, step[i].want);
			bad++;
		}
	}
	shell_resize(fd, 10, 40);
	term_resize(t, 10, 40);
	(void)shell_write(fd, "echo now $(stty size)\r", 22);
	pump(1500);
	if (!show("now 10 40")) {
		printf("ptytest: BAD 大きさの変更が届かない\n");
		bad++;
	}
	(void)shell_write(fd, "exit\r", 5);
	pump(2000);
	show(NULL);
	printf("ptytest: 終わりが分かる %s、違い %d 件\n", ended ? "はい" : "いいえ", bad);
	shell_end(fd, pid);
	return bad != 0 || !ended;
}
