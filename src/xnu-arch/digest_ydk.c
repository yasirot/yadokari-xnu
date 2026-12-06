/*
 * SPDX-License-Identifier: MIT
 *
 * yadokari-xnu の arch 層: MD5 と SHA-1 の要約 (corecrypto の ccdigest_info の形)。カーネルの暗号の関数の表
 * (crypto_ydk.c) の ccmd5_di と ccsha1_di に入れる。本物の Mac では corecrypto の kext が持つもので、XNU には
 * 実装が無い。HFS+ の kext がボリュームの番号を作るのに MD5 を使い (MD5Init)、コード署名の古いページの要約は SHA-1。
 *
 * 計算は RFC 1321 (MD5) と FIPS 180-4 (SHA-1) のとおり。状態の形 (state_size) は corecrypto と同じ (MD5 は 32 ビット
 * 4 語、SHA-1 は 5 語)。libkern の MD5 / SHA1 の包み (corecrypto_md5.c など) が状態を写すので、形を合わせる
 */
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <corecrypto/ccdigest.h>

/* ccdigest_final_64be (osfmk/corecrypto。ビッグエンディアンの長さと出力。SHA-1 / SHA-2 の形) */
extern void ccdigest_final_64be(const struct ccdigest_info *di, ccdigest_ctx_t ctx, unsigned char *digest);

static inline uint32_t
rol32(uint32_t x, int n)
{
	return (x << n) | (x >> (32 - n));
}

/* --- MD5 --- */
static const uint32_t md5_init[4] = { 0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476 };
static const uint32_t md5_k[64] = {
	0xd76aa478, 0xe8c7b756, 0x242070db, 0xc1bdceee, 0xf57c0faf, 0x4787c62a, 0xa8304613, 0xfd469501,
	0x698098d8, 0x8b44f7af, 0xffff5bb1, 0x895cd7be, 0x6b901122, 0xfd987193, 0xa679438e, 0x49b40821,
	0xf61e2562, 0xc040b340, 0x265e5a51, 0xe9b6c7aa, 0xd62f105d, 0x02441453, 0xd8a1e681, 0xe7d3fbc8,
	0x21e1cde6, 0xc33707d6, 0xf4d50d87, 0x455a14ed, 0xa9e3e905, 0xfcefa3f8, 0x676f02d9, 0x8d2a4c8a,
	0xfffa3942, 0x8771f681, 0x6d9d6122, 0xfde5380c, 0xa4beea44, 0x4bdecfa9, 0xf6bb4b60, 0xbebfbc70,
	0x289b7ec6, 0xeaa127fa, 0xd4ef3085, 0x04881d05, 0xd9d4d039, 0xe6db99e5, 0x1fa27cf8, 0xc4ac5665,
	0xf4292244, 0x432aff97, 0xab9423a7, 0xfc93a039, 0x655b59c3, 0x8f0ccc92, 0xffeff47d, 0x85845dd1,
	0x6fa87e4f, 0xfe2ce6e0, 0xa3014314, 0x4e0811a1, 0xf7537e82, 0xbd3af235, 0x2ad7d2bb, 0xeb86d391,
};
static const uint8_t md5_r[64] = {
	7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22,
	5, 9, 14, 20, 5, 9, 14, 20, 5, 9, 14, 20, 5, 9, 14, 20,
	4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23,
	6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21,
};

static void
md5_compress(ccdigest_state_t state, size_t nblocks, const void *data)
{
	uint32_t *s = ccdigest_u32(state);
	const uint8_t *p = data;
	while (nblocks--) {
		uint32_t m[16];
		for (int i = 0; i < 16; i++) {
			m[i] = (uint32_t)p[4 * i] | (uint32_t)p[4 * i + 1] << 8 | (uint32_t)p[4 * i + 2] << 16 |
			    (uint32_t)p[4 * i + 3] << 24;
		}
		uint32_t a = s[0], b = s[1], c = s[2], d = s[3];
		for (int i = 0; i < 64; i++) {
			uint32_t f;
			int g;
			if (i < 16) {
				f = (b & c) | (~b & d);
				g = i;
			} else if (i < 32) {
				f = (d & b) | (~d & c);
				g = (5 * i + 1) & 15;
			} else if (i < 48) {
				f = b ^ c ^ d;
				g = (3 * i + 5) & 15;
			} else {
				f = c ^ (b | ~d);
				g = (7 * i) & 15;
			}
			uint32_t t = d;
			d = c;
			c = b;
			b = b + rol32(a + f + md5_k[i] + m[g], md5_r[i]);
			a = t;
		}
		s[0] += a;
		s[1] += b;
		s[2] += c;
		s[3] += d;
		p += 64;
	}
}

/*
 * 終わり (RFC 1321 の 3.1〜3.2): 残りのデータの後ろに 0x80 を 1 バイト、長さが 64 で割って 56 余るまで 0、最後に
 * 全体のビットの数を 64 ビットのリトルエンディアンで置き、1 か 2 ブロックを圧縮する。出力も語ごとにリトルエンディアン。
 * 状態は手元の写しで進め、ctx は変えない
 */
static void
md5_final(const struct ccdigest_info *di, ccdigest_ctx_t ctx, unsigned char *digest)
{
	size_t n = ccdigest_num(di, ctx);
	if (n >= 64) {
		n = 0;  /* 壊れた ctx は残りを捨てる */
	}
	uint64_t bits = ccdigest_nbits(di, ctx) + (uint64_t)n * 8;
	size_t len = n < 56 ? 64 : 128;
	uint8_t pad[128];
	memset(pad, 0, sizeof(pad));
	memcpy(pad, ccdigest_data(di, ctx), n);
	pad[n] = 0x80;
	for (int i = 0; i < 8; i++) {
		pad[len - 8 + i] = (uint8_t)(bits >> (8 * i));
	}
	uint32_t st[4];
	memcpy(st, ccdigest_state_u32(di, ctx), sizeof(st));
	md5_compress((ccdigest_state_t)(void *)st, len / 64, pad);
	for (int i = 0; i < 16; i++) {
		digest[i] = (uint8_t)(st[i / 4] >> (8 * (i % 4)));
	}
}

const struct ccdigest_info ydk_md5_di = {
	.output_size = 16,
	.state_size = 16,
	.block_size = 64,
	.oid_size = 0,
	.oid = NULL,
	.initial_state = md5_init,
	.compress = md5_compress,
	.final = md5_final,
};

/* --- SHA-1 --- */
static const uint32_t sha1_init[5] = { 0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476, 0xc3d2e1f0 };

static void
sha1_compress(ccdigest_state_t state, size_t nblocks, const void *data)
{
	uint32_t *s = ccdigest_u32(state);
	const uint8_t *p = data;
	while (nblocks--) {
		uint32_t w[80];
		for (int i = 0; i < 16; i++) {
			w[i] = (uint32_t)p[4 * i] << 24 | (uint32_t)p[4 * i + 1] << 16 | (uint32_t)p[4 * i + 2] << 8 |
			    (uint32_t)p[4 * i + 3];
		}
		for (int i = 16; i < 80; i++) {
			w[i] = rol32(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
		}
		uint32_t a = s[0], b = s[1], c = s[2], d = s[3], e = s[4];
		for (int i = 0; i < 80; i++) {
			uint32_t f, k;
			if (i < 20) {
				f = (b & c) | (~b & d);
				k = 0x5a827999;
			} else if (i < 40) {
				f = b ^ c ^ d;
				k = 0x6ed9eba1;
			} else if (i < 60) {
				f = (b & c) | (b & d) | (c & d);
				k = 0x8f1bbcdc;
			} else {
				f = b ^ c ^ d;
				k = 0xca62c1d6;
			}
			uint32_t t = rol32(a, 5) + f + e + k + w[i];
			e = d;
			d = c;
			c = rol32(b, 30);
			b = a;
			a = t;
		}
		s[0] += a;
		s[1] += b;
		s[2] += c;
		s[3] += d;
		s[4] += e;
		p += 64;
	}
}

const struct ccdigest_info ydk_sha1_di = {
	.output_size = 20,
	.state_size = 20,
	.block_size = 64,
	.oid_size = 0,
	.oid = NULL,
	.initial_state = sha1_init,
	.compress = sha1_compress,
	.final = ccdigest_final_64be,
};

/*
 * 起動の時の自己試験 (規格の例の要約になるか)。違えば panic (要約を誤ると、HFS+ や署名の確かめが黙って狂う)。
 * "abc" は終わりが 1 ブロック、56 バイトの例は 2 ブロックになる道
 */
#include <kern/debug.h>
static const char msg56[] = "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq";
static int
check(const struct ccdigest_info *di, const char *msg, const char *hex)
{
	uint8_t out[20];
	ccdigest_di_decl(di, ctx);
	ccdigest_init(di, ctx);
	ccdigest_update(di, ctx, strlen(msg), msg);
	ccdigest_final(di, ctx, out);
	ccdigest_di_clear(di, ctx);
	for (unsigned i = 0; i < di->output_size; i++) {
		static const char hx[] = "0123456789abcdef";
		if (hx[out[i] >> 4] != hex[2 * i] || hx[out[i] & 15] != hex[2 * i + 1]) {
			return 0;
		}
	}
	return 1;
}

void ydk_digest_selftest(void);
void
ydk_digest_selftest(void)
{
	if (!check(&ydk_md5_di, "abc", "900150983cd24fb0d6963f7d28e17f72") ||
	    !check(&ydk_md5_di, msg56, "8215ef0796a20bcaaae116d3876c664a")) {
		panic("ydk: MD5 の自己試験に失敗");
	}
	if (!check(&ydk_sha1_di, "abc", "a9993e364706816aba3e25717850c26c9cd0d89d") ||
	    !check(&ydk_sha1_di, msg56, "84983e441c3bd26ebaae4aa1f95129e5e54670f1")) {
		panic("ydk: SHA-1 の自己試験に失敗");
	}
}
