/* SPDX-License-Identifier: MIT */
#pragma once
#include <stdint.h>

/*
 * YdkTerm の su: 端末の中の su (su.c。mobile) が、root で待つ窓口 (suserv.c。ydkinstalld の一部) に頼み、root のシェルの端末 (pty) の
 * 親の側の fd をもらって、自分の端末との間を中継する。setuid の印は使わない
 */
#define SU_DIR   "/private/var/db/ydk"
#define SU_SOCK  SU_DIR "/su.sock"
#define SU_MAGIC 0x31757379u /* "ysu1" */

struct su_ask {
	uint32_t magic;
	uint16_t rows, cols;
};

/* 答え: err が 0 なら fd が 1 つ付く。シェルが終わったら、もう一度 su_answer が来る (err は終了コード) */
struct su_answer {
	uint32_t magic;
	int32_t err;
	char why[120];
};

struct su_iov {
	void *base;
	unsigned long len;
};
struct su_msg {
	void *name;
	uint32_t namelen;
	struct su_iov *iov;
	int iovlen;
	void *control;
	uint32_t controllen;
	int flags;
};
struct su_cmsg { /* CMSG_SPACE(sizeof(int)) と同じ形 */
	uint32_t len;
	int level, type, fd;
};
struct su_addr {
	uint8_t len, family;
	char path[104];
};
struct su_pollfd {
	int fd;
	short events, revents;
};
int socket(int d, int t, int p);
int connect(int fd, const void *a, uint32_t n);
long sendmsg(int fd, const struct su_msg *m, int flags);
long recvmsg(int fd, struct su_msg *m, int flags);
int poll(struct su_pollfd *p, unsigned n, int ms);
#define SU_POLLIN 1

void su_serve(void (*say)(const char *fmt, ...)); /* 戻らない (窓口を作れなければ戻る) */
