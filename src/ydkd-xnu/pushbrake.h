/*
 * SPDX-License-Identifier: MIT
 *
 * Apple の push サーバーへのつなぎ直しの歯止め (hostnet.c)。iOS シミュレーターの apsd は、Mac の側の SimIdentityService に届かないと、サーバーに
 * つないでは切るのを毎秒 1〜2 回、いつまでも繰り返す (2026-12-24。1 回の起動で数千回)。相手に迷惑なので、多すぎる分はホストの外へ出さない。
 *
 * 数えるのは push の番地への TCP の SYN (送り直しも含む)。初めの PB_BURST 個は通し、その後は PB_EVERY_MS に 1 個。落とした分には何も返さない:
 * RST を返すと apsd がすぐ次をつなぎに来る。返さなければ、つなぐ側が時間切れまで待つ
 *
 * シミュレーターが使うのは試験用 (sandbox) のサーバーだけで、つながっても通知は届かない。そこへは初めから 1 回も出さない:
 * - DNS の問い (UDP 53) には、外へ聞かずに NXDOMAIN を返す (pb_dns_block)。落とすだけだと、mDNSResponder が DNS サーバーの故障とみなす
 * - 8.8.8.8:853 (DNS over TLS) などで番地を知ってつないだ時は、ClientHello の名前 (SNI) で気づき、その番地を覚えて後の SYN も落とす (pb_sandbox)
 * Mac の本体の push (N-courier.push.apple.com) と、開発者が通知を送る api.sandbox.push.apple.com は止めない
 */
#pragma once
#include <stdint.h>
#include <stddef.h>
#include <string.h>

#define PB_BURST 20
#define PB_EVERY_MS 60000

struct pushbrake {
	int tokens, started;
	int64_t last_ms;
	uint64_t dropped;
	uint8_t ip[64][4]; /* sandbox のサーバーと分かった番地 */
	unsigned nip;
	uint64_t dns, sandbox; /* 答えた DNS の問い、落とした sandbox へのフレーム */
};

/* Ethernet のフレームが、push サーバーへの新しい TCP の接続 (SYN だけ) か */
static int pb_is_push_syn(const uint8_t *p, size_t len)
{
	if (len < 14 + 20 || p[12] != 0x08 || p[13] != 0x00)
		return 0;
	const uint8_t *ip = p + 14;
	const size_t ihl = (size_t)(ip[0] & 15) * 4;
	if (ip[0] >> 4 != 4 || ihl < 20 || ip[9] != 6 || 14 + ihl + 20 > len || ((ip[6] & 0x1f) | ip[7]))
		return 0;
	const uint8_t *t = ip + ihl, *d = ip + 16;
	if ((t[13] & 0x12) != 0x02 || d[0] != 17)
		return 0;
	const unsigned port = (unsigned)t[2] << 8 | t[3];
	if (port == 5223)
		return 1;
	if (port != 443 && port != 2197)
		return 0;
	/* Apple が push に使うと公表している範囲 (443 は、5223 が通らない時の代わり)。ほかの 443 (App Store など) は数えない */
	return d[1] == 249 || d[1] == 252 || (d[1] == 57 && d[2] >= 144 && d[2] <= 147) || (d[1] == 188 && ((d[2] >= 128 && d[2] <= 191) || d[2] == 20 || d[2] == 21));
}

/* 1: 外へ出してよい、0: 落とす */
static int pb_allow(struct pushbrake *b, const uint8_t *p, size_t len, int64_t now_ms)
{
	if (!pb_is_push_syn(p, len))
		return 1;
	if (!b->started) {
		b->started = 1;
		b->tokens = PB_BURST;
		b->last_ms = now_ms;
	}
	const int64_t n = (now_ms - b->last_ms) / PB_EVERY_MS;
	if (n > 0) {
		b->tokens = n >= PB_BURST - b->tokens ? PB_BURST : b->tokens + (int)n;
		b->last_ms += n * PB_EVERY_MS;
	}
	if (b->tokens > 0) {
		b->tokens--;
		return 1;
	}
	b->dropped++;
	return 0;
}

static int pb_ends(const char *s, size_t n, const char *e)
{
	const size_t k = strlen(e);
	return n >= k && !memcmp(s + n - k, e, k);
}

/* 小文字にした名前 (終わりの点なし) が、シミュレーターの apsd の使うサーバーか。CNAME の先 (akadns.net) も */
static int pb_sandbox_name(const char *s, size_t n)
{
	if (pb_ends(s, n, "-courier.sandbox.push.apple.com") || pb_ends(s, n, "init.sandbox.push.apple.com") ||
	    pb_ends(s, n, ".courier-sandbox-push-apple.com.akadns.net") || pb_ends(s, n, "init-sb.push-apple.com.akadns.net"))
		return 1;
	if (pb_ends(s, n, ".push-apple.com.akadns.net"))
		for (size_t i = 0; i + 16 <= n; i++)
			if (!memcmp(s + i, "sandbox-courier-", 16))
				return 1;
	return 0;
}

/* p が sandbox の名前の DNS の問いなら、そのまま NXDOMAIN の答えに書き換えて 1 (長さは同じ。ゲストへ返す) */
static int pb_dns_block(struct pushbrake *b, uint8_t *p, size_t len)
{
	if (len < 14 + 20 + 8 + 12 || p[12] != 0x08 || p[13] != 0x00 || p[14] >> 4 != 4)
		return 0;
	uint8_t *ip = p + 14, *u = ip + (size_t)(ip[0] & 15) * 4, *q = u + 8;
	const uint8_t *end = p + len;
	if (u < ip + 20 || ip[9] != 17 || ((ip[6] & 0x3f) | ip[7]) || q + 12 > end || u[2] != 0 || u[3] != 53 || (q[2] & 0xf8) || q[4] || q[5] != 1)
		return 0;
	char name[256];
	size_t n = 0;
	const uint8_t *at = q + 12;
	while (at < end && *at) {
		const size_t l = *at++;
		if (l > 63 || l > (size_t)(end - at) || n + l + 1 >= sizeof name)
			return 0;
		if (n)
			name[n++] = '.';
		for (size_t i = 0; i < l; i++, at++)
			name[n++] = (char)(*at >= 'A' && *at <= 'Z' ? *at + 32 : *at);
	}
	if (at >= end || !pb_sandbox_name(name, n))
		return 0;
	uint8_t t[6];
	memcpy(t, p, 6), memcpy(p, p + 6, 6), memcpy(p + 6, t, 6);
	memcpy(t, ip + 12, 4), memcpy(ip + 12, ip + 16, 4), memcpy(ip + 16, t, 4); /* 入れ替えるだけなので、見出しの検査値は変わらない */
	memcpy(t, u, 2), memcpy(u, u + 2, 2), memcpy(u + 2, t, 2);
	u[6] = u[7] = 0;                         /* UDP の検査値なし */
	q[2] = (uint8_t)(0x80 | (q[2] & 1));     /* QR、RD はそのまま */
	q[3] = 0x80 | 3;                         /* RA、NXDOMAIN */
	b->dns++;
	return 1;
}

/* 1: sandbox のサーバーへの TCP なので落とす。ClientHello に名前があれば、その番地を覚える */
static int pb_sandbox(struct pushbrake *b, const uint8_t *p, size_t len)
{
	if (len < 14 + 40 || p[12] != 0x08 || p[13] != 0x00 || p[14] >> 4 != 4 || p[14 + 9] != 6 || p[14 + 16] != 17)
		return 0;
	const uint8_t *d = p + 14 + 16;
	static const char key[] = "-courier.sandbox.push.apple.com";
	const size_t k = sizeof key - 1;
	int hit = 0;
	for (unsigned i = 0; i < b->nip && !hit; i++)
		hit = !memcmp(b->ip[i], d, 4);
	if (hit) {
		/* 覚える前につないだ分を片づけられるように、FIN と RST は通す */
		const uint8_t *t = p + 14 + (size_t)(p[14] & 15) * 4;
		if (t + 14 <= p + len && (t[13] & 0x05))
			return 0;
	}
	for (size_t i = 14 + 40; !hit && i + k <= len; i++)
		if (p[i] == '-' && !memcmp(p + i, key, k)) {
			hit = 1;
			if (b->nip < 64)
				memcpy(b->ip[b->nip++], d, 4);
		}
	b->sandbox += (uint64_t)hit;
	return hit;
}
