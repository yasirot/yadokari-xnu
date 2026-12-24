/*
 * SPDX-License-Identifier: MIT
 *
 * push サーバーへのつなぎ直しの歯止め (src/ydkd-xnu/pushbrake.h) の試験。ホストで走らせる: 外へは何も送らない
 *   gcc -O2 -Wall -o tpushbrake.exe tests/a64/tpushbrake.c
 */
#include <stdio.h>
#include <string.h>
#include "../../src/ydkd-xnu/pushbrake.h"

static uint8_t f[60];
static const uint8_t *syn(int a, int b, int c, int d, int port, int flags)
{
	memset(f, 0, sizeof f);
	f[12] = 8;
	f[14] = 0x45;
	f[14 + 9] = 6;
	f[30] = (uint8_t)a, f[31] = (uint8_t)b, f[32] = (uint8_t)c, f[33] = (uint8_t)d;
	f[36] = (uint8_t)(port >> 8), f[37] = (uint8_t)port;
	f[34 + 13] = (uint8_t)flags;
	return f;
}
static int bad;
/* DNS の問い (A) のフレーム。長さを返す */
static uint8_t g[600];
static size_t dns(const char *name)
{
	memset(g, 0, sizeof g);
	memset(g, 0xaa, 6), memset(g + 6, 0xbb, 6);
	g[12] = 8, g[14] = 0x45, g[23] = 17;
	memcpy(g + 26, "\x0a\x00\x02\x0f\x0a\x00\x02\x03", 8);
	g[34] = 0xc0, g[35] = 1, g[37] = 53;
	uint8_t *q = g + 42, *at = q + 12;
	q[0] = 0x12, q[1] = 0x34, q[2] = 1, q[5] = 1;
	while (*name) {
		size_t l = strcspn(name, ".");
		*at++ = (uint8_t)l;
		memcpy(at, name, l);
		at += l, name += l + (name[l] == '.');
	}
	*at++ = 0;
	at[1] = 1, at[3] = 1;
	return (size_t)(at + 4 - g);
}
static int blocks(const char *name)
{
	struct pushbrake b = {0};
	size_t n = dns(name);
	return pb_dns_block(&b, g, n);
}
#define CHECK(x) do { if (!(x)) { printf("NG %d 行: %s\n", __LINE__, #x); bad++; } } while (0)

int main(void)
{
	/* 数える相手と、数えない相手 */
	CHECK(pb_is_push_syn(syn(17, 188, 168, 144, 5223, 2), 54));
	CHECK(pb_is_push_syn(syn(17, 188, 143, 162, 443, 2), 54));
	CHECK(pb_is_push_syn(syn(17, 57, 144, 1, 443, 2), 54));
	CHECK(!pb_is_push_syn(syn(17, 253, 69, 1, 443, 2), 54));   /* App Store などの CDN */
	CHECK(!pb_is_push_syn(syn(142, 250, 1, 1, 443, 2), 54));   /* Apple ではない */
	CHECK(!pb_is_push_syn(syn(17, 188, 168, 144, 5223, 0x10), 54)); /* つながった後の ACK は止めない */
	CHECK(!pb_is_push_syn(syn(17, 188, 168, 144, 5223, 2), 40));    /* 短い */
	/* 毎秒 5 個を 30 分: 初めの 20 個と、1 分に 1 個だけ */
	struct pushbrake b = {0};
	int out = 0, other = 0, n = 0;
	for (int64_t t = 1000; t < 1000 + 30 * 60000; t += 200, n++) {
		out += pb_allow(&b, syn(17, 188, 168, 144, 5223, 2), 54, t);
		other += pb_allow(&b, syn(17, 253, 69, 1, 443, 2), 54, t);
	}
	printf("push %d 個のうち外へ %d 個、ほか %d 個のうち外へ %d 個\n", n, out, n, other);
	CHECK(out >= 48 && out <= 50);
	CHECK(other == n);
	/* ふつうの使い方 (5 分に 2 個) は止めない */
	struct pushbrake c = {0};
	int ok = 1;
	for (int k = 0; k < 200; k++)
		ok &= pb_allow(&c, syn(17, 57, 144, 1, 5223, 2), 54, k * (int64_t)150000);
	CHECK(ok && !c.dropped);
	/* 名前: シミュレーターの使うものだけ */
	CHECK(blocks("7-courier.sandbox.push.apple.com") && blocks("7-Courier.SandBox.push.apple.com") && blocks("init.sandbox.push.apple.com"));
	CHECK(blocks("1.courier-sandbox-push-apple.com.akadns.net") && blocks("us-sandbox-courier-4.push-apple.com.akadns.net") && blocks("init-sb.push-apple.com.akadns.net"));
	CHECK(!blocks("7-courier.push.apple.com") && !blocks("init.push.apple.com") && !blocks("api.sandbox.push.apple.com"));
	CHECK(!blocks("apac-asia-courier-4.push-apple.com.akadns.net") && !blocks("1.courier-push-apple.com.akadns.net") && !blocks("www.apple.com"));
	/* 答えの形: 行き先が入れ替わり、番号はそのまま、NXDOMAIN */
	struct pushbrake e = {0};
	size_t n1 = dns("7-courier.sandbox.push.apple.com");
	CHECK(pb_dns_block(&e, g, n1) && g[0] == 0xbb && g[6] == 0xaa && g[29] == 3 && g[33] == 15 && g[35] == 53 && g[36] == 0xc0 && g[37] == 1);
	CHECK(g[42] == 0x12 && g[43] == 0x34 && g[44] == 0x81 && g[45] == 0x83);
	for (size_t k = 0; k < n1; k++) { /* 途中で切れたフレーム */
		dns("7-courier.sandbox.push.apple.com");
		pb_dns_block(&e, g, k);
	}
	/* DNS を通らずにつないだ: 名前の入ったフレームから後は、その番地だけ落とす */
	struct pushbrake h = {0};
	uint8_t c1[200];
	memcpy(c1, syn(17, 188, 168, 144, 5223, 0x18), 54);
	memset(c1 + 54, 0, sizeof c1 - 54);
	CHECK(!pb_sandbox(&h, syn(17, 188, 168, 144, 5223, 2), 54));
	memcpy(c1 + 100, "7-courier.sandbox.push.apple.com", 32);
	CHECK(pb_sandbox(&h, c1, sizeof c1) && h.nip == 1);
	CHECK(pb_sandbox(&h, syn(17, 188, 168, 144, 5223, 2), 54) && !pb_sandbox(&h, syn(17, 188, 168, 144, 5223, 0x11), 54));
	CHECK(!pb_sandbox(&h, syn(17, 57, 145, 1, 5223, 2), 54));
	memcpy(c1, syn(17, 57, 145, 1, 5223, 0x18), 54);
	memset(c1 + 54, 0, sizeof c1 - 54);
	memcpy(c1 + 100, "7-courier.push.apple.com", 24);
	CHECK(!pb_sandbox(&h, c1, sizeof c1) && h.nip == 1);
	printf(bad ? "NG %d\n" : "OK\n", bad);
	return bad != 0;
}