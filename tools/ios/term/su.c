/*
 * SPDX-License-Identifier: MIT
 *
 * YdkTerm の中の su。root のシェルを、suserv.c の窓口に頼む (su.h)
 */
#include "shell.h"
#include "su.h"
#include <stdbool.h>
#include <stddef.h>

int close(int fd);
long read(int fd, void *b, size_t n);
long write(int fd, const void *b, size_t n);
int ioctl(int fd, unsigned long req, ...);
int isatty(int fd);
int printf(const char *fmt, ...);
int snprintf(char *s, size_t n, const char *fmt, ...);
char *strerror(int e);
int *__error(void);
struct termios {
	unsigned long i, o, c, l;
	uint8_t cc[20];
	unsigned long is, os;
};
int tcgetattr(int fd, struct termios *t);
int tcsetattr(int fd, int how, const struct termios *t);
void cfmakeraw(struct termios *t);
#define TIOCGWINSZ 0x40087468ul

static bool
size_of(uint16_t w[4])
{
	return ioctl(0, TIOCGWINSZ, w) == 0;
}

int
main(int argc, char **argv)
{
	(void)argv;
	uint16_t w[4] = { 24, 80, 0, 0 }, now[4];
	if (argc != 1) {
		printf("使い方: su (引数なし。exit で戻る)\n");
		return 2;
	}
	if (!isatty(0) || !size_of(w)) {
		printf("su: 端末の中で使う\n");
		return 1;
	}
	struct su_addr a = { sizeof(a), 1, SU_SOCK };
	int c = socket(1, 1, 0);
	if (c < 0 || connect(c, &a, sizeof(a)) != 0) {
		printf("su: 窓口につながらない: %s\n", strerror(*__error()));
		return 1;
	}
	struct su_ask ask = { SU_MAGIC, w[0], w[1] };
	struct su_answer r = { 0, -1, "" };
	struct su_cmsg cm = { 0, 0, 0, -1 };
	struct su_iov iov = { &r, sizeof(r) };
	struct su_msg m = { NULL, 0, &iov, 1, &cm, sizeof(cm), 0 };
	if (write(c, &ask, sizeof(ask)) != sizeof(ask) || recvmsg(c, &m, 0) != sizeof(r) || r.magic != SU_MAGIC) {
		printf("su: 窓口の答えがおかしい\n");
		return 1;
	}
	if (r.err != 0 || m.controllen < sizeof(cm) || cm.type != 1 || cm.fd < 0) {
		r.why[sizeof(r.why) - 1] = 0;
		printf("su: %s\n", r.why);
		return 1;
	}
	struct termios old, raw;
	bool saved = tcgetattr(0, &old) == 0;
	if (saved) {
		raw = old;
		cfmakeraw(&raw);
		(void)tcsetattr(0, 0, &raw);
	}
	int code = 1;
	static char b[16384];
	struct su_pollfd p[3] = { { 0, SU_POLLIN, 0 }, { cm.fd, SU_POLLIN, 0 }, { c, SU_POLLIN, 0 } };
	for (bool out = true;;) {
		int k = poll(p, 3, 300);
		if (k < 0 && *__error() != 4 /* EINTR */) {
			break;
		}
		if (size_of(now) && (now[0] != w[0] || now[1] != w[1])) {
			w[0] = now[0];
			w[1] = now[1];
			shell_resize(cm.fd, w[0], w[1]);
		}
		if (k <= 0) {
			continue;
		}
		if (out && p[1].revents != 0) {
			long n = shell_read(cm.fd, b, sizeof(b));
			if (n > 0) {
				(void)shell_write(1, b, (unsigned long)n);
				continue; /* 終わりの知らせより先に、残りの文字を全部出す */
			}
			if (n == 0) {
				out = false;
				p[1].fd = -1;
			}
		}
		if (p[0].revents != 0) {
			long n = read(0, b, sizeof(b));
			if (n <= 0) {
				break; /* 端末が閉じた。cm.fd が閉じて、root のシェルにも SIGHUP が届く */
			}
			(void)shell_write(cm.fd, b, (unsigned long)n);
		}
		if (p[2].revents != 0) {
			long n = read(c, &r, sizeof(r));
			code = n == sizeof(r) && r.magic == SU_MAGIC ? r.err : 1;
			break;
		}
	}
	if (saved) {
		(void)tcsetattr(0, 0, &old);
	}
	return code;
}
