/*
 * SPDX-License-Identifier: MIT
 *
 * yadokari-xnu の arch 層: AES (FIPS-197) と、corecrypto の形のモード (ECB、CBC)。
 *
 * 本物の Mac では corecrypto の kext が AES を持ち、crypto_functions の表 (crypto_ydk.c) の ccaes_* に入れる。XNU の
 * ソースには AES が無い (libkern/crypto/corecrypto_aes.c は表を呼ぶだけ)。起動では tcp_init が TCP Fast Open の
 * cookie の鍵を aes_encrypt_key128 で作るので、ここで足す。
 *
 * 速さは求めない (バイトごとの素直な実装)。S-box は GF(2^8) の逆元と affine 変換から最初に 1 回作る (表を手で
 * 書き写す誤りを避ける)。登録の前に FIPS-197 の付録 C の 3 つの例で確かめ、違えば panic する。
 * XTS は apfs.kext の書き込みの暗号化のために足した (IEEE 1619 の例で確かめる)。CTR、GCM はまだ無い (要ると名指しされたら足す)。
 */
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <corecrypto/ccmode.h>
#include <kern/debug.h>

struct ydk_aes_ctx {
	uint8_t rk[240]; /* 鍵の展開 (最大 15 段 x 16 バイト) */
	uint32_t nr;     /* 段の数 (10、12、14) */
};

static uint8_t sbox[256], inv_sbox[256];
static int sbox_ready;

static uint8_t
xtime(uint8_t x)
{
	return (uint8_t)((x << 1) ^ ((x & 0x80) ? 0x1b : 0));
}

static uint8_t
gmul(uint8_t a, uint8_t b)
{
	uint8_t p = 0;
	while (b) {
		if (b & 1) {
			p ^= a;
		}
		a = xtime(a);
		b >>= 1;
	}
	return p;
}

static void
make_sbox(void)
{
	if (sbox_ready) {
		return;
	}
	for (int i = 0; i < 256; i++) {
		/* 逆元 (0 は 0)。x^254 = x^-1 */
		uint8_t x = (uint8_t)i, inv = 0;
		if (x) {
			uint8_t r = 1, b = x;
			for (int e = 254; e; e >>= 1) {
				if (e & 1) {
					r = gmul(r, b);
				}
				b = gmul(b, b);
			}
			inv = r;
		}
		/* affine 変換 */
		uint8_t s = inv;
		for (int k = 1; k <= 4; k++) {
			s ^= (uint8_t)((inv << k) | (inv >> (8 - k)));
		}
		s ^= 0x63;
		sbox[i] = s;
		inv_sbox[s] = (uint8_t)i;
	}
	sbox_ready = 1;
}

static int
aes_expand(struct ydk_aes_ctx *c, size_t key_nbytes, const uint8_t *key)
{
	if (key_nbytes != 16 && key_nbytes != 24 && key_nbytes != 32) {
		return -1;
	}
	make_sbox();
	unsigned nk = (unsigned)key_nbytes / 4;
	c->nr = nk + 6;
	unsigned total = 4 * (c->nr + 1);
	memcpy(c->rk, key, key_nbytes);
	uint8_t rcon = 1;
	for (unsigned i = nk; i < total; i++) {
		uint8_t t[4];
		memcpy(t, &c->rk[4 * (i - 1)], 4);
		if (i % nk == 0) {
			uint8_t u = t[0];
			t[0] = (uint8_t)(sbox[t[1]] ^ rcon);
			t[1] = sbox[t[2]];
			t[2] = sbox[t[3]];
			t[3] = sbox[u];
			rcon = xtime(rcon);
		} else if (nk > 6 && i % nk == 4) {
			for (int k = 0; k < 4; k++) {
				t[k] = sbox[t[k]];
			}
		}
		for (int k = 0; k < 4; k++) {
			c->rk[4 * i + k] = (uint8_t)(c->rk[4 * (i - nk) + k] ^ t[k]);
		}
	}
	return 0;
}

static void
add_round_key(uint8_t s[16], const uint8_t *rk)
{
	for (int i = 0; i < 16; i++) {
		s[i] ^= rk[i];
	}
}

/* 状態は列ごと (s[4*c + r] が行 r、列 c) */
static void
aes_encrypt_block(const struct ydk_aes_ctx *c, const uint8_t in[16], uint8_t out[16])
{
	uint8_t s[16], t[16];
	memcpy(s, in, 16);
	add_round_key(s, c->rk);
	for (uint32_t round = 1; round <= c->nr; round++) {
		/* SubBytes と ShiftRows */
		for (int col = 0; col < 4; col++) {
			for (int row = 0; row < 4; row++) {
				t[4 * col + row] = sbox[s[4 * ((col + row) & 3) + row]];
			}
		}
		if (round != c->nr) {
			/* MixColumns */
			for (int col = 0; col < 4; col++) {
				uint8_t *a = &t[4 * col];
				uint8_t a0 = a[0], a1 = a[1], a2 = a[2], a3 = a[3], x = (uint8_t)(a0 ^ a1 ^ a2 ^ a3);
				s[4 * col + 0] = (uint8_t)(a0 ^ x ^ xtime((uint8_t)(a0 ^ a1)));
				s[4 * col + 1] = (uint8_t)(a1 ^ x ^ xtime((uint8_t)(a1 ^ a2)));
				s[4 * col + 2] = (uint8_t)(a2 ^ x ^ xtime((uint8_t)(a2 ^ a3)));
				s[4 * col + 3] = (uint8_t)(a3 ^ x ^ xtime((uint8_t)(a3 ^ a0)));
			}
		} else {
			memcpy(s, t, 16);
		}
		add_round_key(s, &c->rk[16 * round]);
	}
	memcpy(out, s, 16);
}

static void
aes_decrypt_block(const struct ydk_aes_ctx *c, const uint8_t in[16], uint8_t out[16])
{
	uint8_t s[16], t[16];
	memcpy(s, in, 16);
	add_round_key(s, &c->rk[16 * c->nr]);
	for (uint32_t round = c->nr; round >= 1; round--) {
		/* InvShiftRows と InvSubBytes */
		for (int col = 0; col < 4; col++) {
			for (int row = 0; row < 4; row++) {
				t[4 * ((col + row) & 3) + row] = inv_sbox[s[4 * col + row]];
			}
		}
		add_round_key(t, &c->rk[16 * (round - 1)]);
		if (round != 1) {
			/* InvMixColumns */
			for (int col = 0; col < 4; col++) {
				uint8_t *a = &t[4 * col];
				s[4 * col + 0] = (uint8_t)(gmul(a[0], 14) ^ gmul(a[1], 11) ^ gmul(a[2], 13) ^ gmul(a[3], 9));
				s[4 * col + 1] = (uint8_t)(gmul(a[0], 9) ^ gmul(a[1], 14) ^ gmul(a[2], 11) ^ gmul(a[3], 13));
				s[4 * col + 2] = (uint8_t)(gmul(a[0], 13) ^ gmul(a[1], 9) ^ gmul(a[2], 14) ^ gmul(a[3], 11));
				s[4 * col + 3] = (uint8_t)(gmul(a[0], 11) ^ gmul(a[1], 13) ^ gmul(a[2], 9) ^ gmul(a[3], 14));
			}
		} else {
			memcpy(s, t, 16);
		}
	}
	memcpy(out, s, 16);
}

/* --- corecrypto の形のモード --- */

static int
ecb_init(const struct ccmode_ecb *ecb, ccecb_ctx *ctx, size_t key_nbytes, const void *key)
{
	(void)ecb;
	return aes_expand((struct ydk_aes_ctx *)ctx, key_nbytes, key);
}

static int
ecb_encrypt(const ccecb_ctx *ctx, size_t nblocks, const void *in, void *out)
{
	const uint8_t *i = in;
	uint8_t *o = out;
	for (size_t n = 0; n < nblocks; n++) {
		aes_encrypt_block((const struct ydk_aes_ctx *)ctx, i + 16 * n, o + 16 * n);
	}
	return 0;
}

static int
ecb_decrypt(const ccecb_ctx *ctx, size_t nblocks, const void *in, void *out)
{
	const uint8_t *i = in;
	uint8_t *o = out;
	for (size_t n = 0; n < nblocks; n++) {
		aes_decrypt_block((const struct ydk_aes_ctx *)ctx, i + 16 * n, o + 16 * n);
	}
	return 0;
}

static int
cbc_init(const struct ccmode_cbc *cbc, cccbc_ctx *ctx, size_t key_len, const void *key)
{
	(void)cbc;
	return aes_expand((struct ydk_aes_ctx *)ctx, key_len, key);
}

static int
cbc_encrypt(const cccbc_ctx *ctx, cccbc_iv *iv, size_t nblocks, const void *in, void *out)
{
	uint8_t *v = (uint8_t *)iv;
	const uint8_t *i = in;
	uint8_t *o = out;
	for (size_t n = 0; n < nblocks; n++) {
		uint8_t b[16];
		for (int k = 0; k < 16; k++) {
			b[k] = (uint8_t)(i[16 * n + k] ^ v[k]);
		}
		aes_encrypt_block((const struct ydk_aes_ctx *)ctx, b, o + 16 * n);
		memcpy(v, o + 16 * n, 16);
	}
	return 0;
}

static int
cbc_decrypt(const cccbc_ctx *ctx, cccbc_iv *iv, size_t nblocks, const void *in, void *out)
{
	uint8_t *v = (uint8_t *)iv;
	const uint8_t *i = in;
	uint8_t *o = out;
	for (size_t n = 0; n < nblocks; n++) {
		uint8_t c[16], p[16];
		memcpy(c, i + 16 * n, 16); /* in と out が同じでもよいように */
		aes_decrypt_block((const struct ydk_aes_ctx *)ctx, c, p);
		for (int k = 0; k < 16; k++) {
			o[16 * n + k] = (uint8_t)(p[k] ^ v[k]);
		}
		memcpy(v, c, 16);
	}
	return 0;
}

/*
 * XTS (IEEE 1619): 文脈は鍵 2 つの展開、tweak は 16 バイトの T。T = E_K2(セクターの IV)、ブロックごとに
 * C = E_K1(P ^ T) ^ T (復号は D_K1)、その後 T に GF(2^128) の α を掛ける (左へ 1 ビット、あふれたら 0x87)。
 * apfs.kext が書き込みの暗号化で libkern の xts_start / xts_encrypt を使う (アカウントを作る途中のスクリーンショットの
 * 保存で「xts mode not registered」の panic になった。install-stage3.md の 7.5)
 */
struct ydk_xts_ctx {
	struct ydk_aes_ctx data, tweak;
};

static int
xts_init(const struct ccmode_xts *xts, ccxts_ctx *ctx, size_t key_nbytes, const void *data_key, const void *tweak_key)
{
	(void)xts;
	struct ydk_xts_ctx *c = (struct ydk_xts_ctx *)ctx;
	if (aes_expand(&c->data, key_nbytes, data_key) != 0 || aes_expand(&c->tweak, key_nbytes, tweak_key) != 0) {
		return -1;
	}
	return 0;
}

static void
xts_key_sched(const struct ccmode_xts *xts, ccxts_ctx *ctx, size_t key_nbytes, const void *data_key, const void *tweak_key)
{
	(void)xts_init(xts, ctx, key_nbytes, data_key, tweak_key);
}

static int
xts_set_tweak(const ccxts_ctx *ctx, ccxts_tweak *tweak, const void *iv)
{
	const struct ydk_xts_ctx *c = (const struct ydk_xts_ctx *)ctx;
	aes_encrypt_block(&c->tweak, iv, (uint8_t *)tweak);
	return 0;
}

static void
xts_mul_alpha(uint8_t t[16])
{
	uint8_t carry = 0;
	for (int i = 0; i < 16; i++) {
		uint8_t nc = (uint8_t)(t[i] >> 7);
		t[i] = (uint8_t)((t[i] << 1) | carry);
		carry = nc;
	}
	if (carry) {
		t[0] ^= 0x87;
	}
}

static void *
xts_crypt(const ccxts_ctx *ctx, ccxts_tweak *tweak, size_t nblocks, const void *in, void *out, int enc)
{
	const struct ydk_xts_ctx *c = (const struct ydk_xts_ctx *)ctx;
	uint8_t *t = (uint8_t *)tweak;
	const uint8_t *i = in;
	uint8_t *o = out;
	for (size_t n = 0; n < nblocks; n++) {
		uint8_t b[16], r[16];
		for (int k = 0; k < 16; k++) {
			b[k] = (uint8_t)(i[16 * n + k] ^ t[k]);
		}
		if (enc) {
			aes_encrypt_block(&c->data, b, r);
		} else {
			aes_decrypt_block(&c->data, b, r);
		}
		for (int k = 0; k < 16; k++) {
			o[16 * n + k] = (uint8_t)(r[k] ^ t[k]);
		}
		xts_mul_alpha(t);
	}
	return tweak;
}

static void *
xts_encrypt_blocks(const ccxts_ctx *ctx, ccxts_tweak *tweak, size_t nblocks, const void *in, void *out)
{
	return xts_crypt(ctx, tweak, nblocks, in, out, 1);
}

static void *
xts_decrypt_blocks(const ccxts_ctx *ctx, ccxts_tweak *tweak, size_t nblocks, const void *in, void *out)
{
	return xts_crypt(ctx, tweak, nblocks, in, out, 0);
}

const struct ccmode_xts ydk_aes_xts_encrypt = {
	.size = sizeof(struct ydk_xts_ctx), .tweak_size = 16, .block_size = 16, .init = xts_init,
	.key_sched = xts_key_sched, .set_tweak = xts_set_tweak, .xts = xts_encrypt_blocks,
};
const struct ccmode_xts ydk_aes_xts_decrypt = {
	.size = sizeof(struct ydk_xts_ctx), .tweak_size = 16, .block_size = 16, .init = xts_init,
	.key_sched = xts_key_sched, .set_tweak = xts_set_tweak, .xts = xts_decrypt_blocks,
};

const struct ccmode_ecb ydk_aes_ecb_encrypt = {
	.size = sizeof(struct ydk_aes_ctx), .block_size = 16, .init = ecb_init, .ecb = ecb_encrypt,
};
const struct ccmode_ecb ydk_aes_ecb_decrypt = {
	.size = sizeof(struct ydk_aes_ctx), .block_size = 16, .init = ecb_init, .ecb = ecb_decrypt,
};
const struct ccmode_cbc ydk_aes_cbc_encrypt = {
	.size = sizeof(struct ydk_aes_ctx), .block_size = 16, .init = cbc_init, .cbc = cbc_encrypt,
};
const struct ccmode_cbc ydk_aes_cbc_decrypt = {
	.size = sizeof(struct ydk_aes_ctx), .block_size = 16, .init = cbc_init, .cbc = cbc_decrypt,
};

/* FIPS-197 付録 C: 鍵 00 01 02 ...、平文 00 11 22 ... ff */
void ydk_aes_selftest(void);
void
ydk_aes_selftest(void)
{
	static const uint8_t expect[3][16] = {
		{ 0x69, 0xc4, 0xe0, 0xd8, 0x6a, 0x7b, 0x04, 0x30, 0xd8, 0xcd, 0xb7, 0x80, 0x70, 0xb4, 0xc5, 0x5a },
		{ 0xdd, 0xa9, 0x7c, 0xa4, 0x86, 0x4c, 0xdf, 0xe0, 0x6e, 0xaf, 0x70, 0xa0, 0xec, 0x0d, 0x71, 0x91 },
		{ 0x8e, 0xa2, 0xb7, 0xca, 0x51, 0x67, 0x45, 0xbf, 0xea, 0xfc, 0x49, 0x90, 0x4b, 0x49, 0x60, 0x89 },
	};
	uint8_t key[32], pt[16], ct[16], back[16];
	for (int i = 0; i < 32; i++) {
		key[i] = (uint8_t)i;
	}
	for (int i = 0; i < 16; i++) {
		pt[i] = (uint8_t)(i * 0x11);
	}
	for (int k = 0; k < 3; k++) {
		struct ydk_aes_ctx c;
		aes_expand(&c, 16 + 8 * (size_t)k, key);
		aes_encrypt_block(&c, pt, ct);
		aes_decrypt_block(&c, ct, back);
		if (memcmp(ct, expect[k], 16) != 0 || memcmp(back, pt, 16) != 0) {
			panic("ydk: AES-%d self-test failed", 128 + 64 * k);
		}
	}

	/* CBC の口 (tcp_init が aes_encrypt_cbc で使う): NIST SP 800-38A の F.2.1 / F.2.2 の最初のブロック */
	static const uint8_t k2[16] = { 0x2b, 0x7e, 0x15, 0x16, 0x28, 0xae, 0xd2, 0xa6, 0xab, 0xf7, 0x15, 0x88, 0x09, 0xcf, 0x4f, 0x3c };
	static const uint8_t p2[16] = { 0x6b, 0xc1, 0xbe, 0xe2, 0x2e, 0x40, 0x9f, 0x96, 0xe9, 0x3d, 0x7e, 0x11, 0x73, 0x93, 0x17, 0x2a };
	static const uint8_t c2[16] = { 0x76, 0x49, 0xab, 0xac, 0x81, 0x19, 0xb2, 0x46, 0xce, 0xe9, 0x8e, 0x9b, 0x12, 0xe9, 0x19, 0x7d };
	struct ydk_aes_ctx c;
	uint8_t iv[16];
	for (int i = 0; i < 16; i++) {
		iv[i] = (uint8_t)i;
	}
	ydk_aes_cbc_encrypt.init(&ydk_aes_cbc_encrypt, (cccbc_ctx *)&c, sizeof(k2), k2);
	ydk_aes_cbc_encrypt.cbc((const cccbc_ctx *)&c, (cccbc_iv *)iv, 1, p2, ct);
	if (memcmp(ct, c2, 16) != 0 || memcmp(iv, c2, 16) != 0) {
		panic("ydk: AES-128-CBC encrypt self-test failed");
	}
	for (int i = 0; i < 16; i++) {
		iv[i] = (uint8_t)i;
	}
	ydk_aes_cbc_decrypt.init(&ydk_aes_cbc_decrypt, (cccbc_ctx *)&c, sizeof(k2), k2);
	ydk_aes_cbc_decrypt.cbc((const cccbc_ctx *)&c, (cccbc_iv *)iv, 1, c2, back);
	if (memcmp(back, p2, 16) != 0) {
		panic("ydk: AES-128-CBC decrypt self-test failed");
	}

	/*
	 * XTS: IEEE 1619 の例 1 (Key1 = Key2 = 0、セクター 0、平文 0 の 32 バイト) と、往復 (書いた暗号文がディスクに残るので、
	 * 違えば起動の初めで止める)
	 */
	static const uint8_t x1[32] = {
		0x91, 0x7c, 0xf6, 0x9e, 0xbd, 0x68, 0xb2, 0xec, 0x9b, 0x9f, 0xe9, 0xa3, 0xea, 0xdd, 0xa6, 0x92,
		0xcd, 0x43, 0xd2, 0xf5, 0x95, 0x98, 0xed, 0x85, 0x8c, 0x02, 0xc2, 0x65, 0x2f, 0xbf, 0x92, 0x2e,
	};
	struct ydk_xts_ctx xc;
	uint8_t zk[16] = {0}, siv[16] = {0}, xp[32] = {0}, xct[32], xback[32], tw[16];
	ydk_aes_xts_encrypt.init(&ydk_aes_xts_encrypt, (ccxts_ctx *)&xc, 16, zk, zk);
	ydk_aes_xts_encrypt.set_tweak((const ccxts_ctx *)&xc, (ccxts_tweak *)tw, siv);
	ydk_aes_xts_encrypt.xts((const ccxts_ctx *)&xc, (ccxts_tweak *)tw, 2, xp, xct);
	if (memcmp(xct, x1, 32) != 0) {
		panic("ydk: AES-XTS self-test (IEEE 1619 vector 1) failed");
	}
	ydk_aes_xts_decrypt.init(&ydk_aes_xts_decrypt, (ccxts_ctx *)&xc, 16, zk, zk);
	ydk_aes_xts_decrypt.set_tweak((const ccxts_ctx *)&xc, (ccxts_tweak *)tw, siv);
	ydk_aes_xts_decrypt.xts((const ccxts_ctx *)&xc, (ccxts_tweak *)tw, 2, xct, xback);
	if (memcmp(xback, xp, 32) != 0) {
		panic("ydk: AES-XTS decrypt self-test failed");
	}
	/* 鍵 2 つが違い、セクターも 0 でない 256 ビットの鍵で往復 */
	uint8_t k1[32], k2x[32], d[64], e[64], f[64];
	for (int i = 0; i < 32; i++) {
		k1[i] = (uint8_t)(i * 7 + 1);
		k2x[i] = (uint8_t)(i * 13 + 5);
	}
	for (int i = 0; i < 64; i++) {
		d[i] = (uint8_t)(i * 31);
	}
	siv[0] = 0x2a;
	siv[1] = 0x01;
	ydk_aes_xts_encrypt.init(&ydk_aes_xts_encrypt, (ccxts_ctx *)&xc, 32, k1, k2x);
	ydk_aes_xts_encrypt.set_tweak((const ccxts_ctx *)&xc, (ccxts_tweak *)tw, siv);
	ydk_aes_xts_encrypt.xts((const ccxts_ctx *)&xc, (ccxts_tweak *)tw, 4, d, e);
	ydk_aes_xts_decrypt.init(&ydk_aes_xts_decrypt, (ccxts_ctx *)&xc, 32, k1, k2x);
	ydk_aes_xts_decrypt.set_tweak((const ccxts_ctx *)&xc, (ccxts_tweak *)tw, siv);
	ydk_aes_xts_decrypt.xts((const ccxts_ctx *)&xc, (ccxts_tweak *)tw, 4, e, f);
	if (memcmp(d, f, 64) != 0 || memcmp(d, e, 64) == 0) {
		panic("ydk: AES-XTS-256 round-trip self-test failed");
	}
	/*
	 * 上の暗号文の期待値。別の実装 (.NET の AES の ECB の上に組んだ XTS。IEEE 1619 の例 1、例 2 と一致することを
	 * 確かめた) で作った。データの鍵と tweak の鍵を取り違えると往復は通ってもここで止まる
	 */
	static const uint8_t e256[64] = {
		0x7d, 0x4e, 0x20, 0x58, 0x99, 0xcb, 0x05, 0x54, 0x5c, 0x56, 0x3b, 0x1d, 0xc0, 0x8c, 0x7a, 0x24,
		0xf0, 0x36, 0x61, 0xc0, 0x0a, 0x38, 0x46, 0x5e, 0x00, 0xb7, 0x65, 0x81, 0xa4, 0xef, 0x1b, 0xdb,
		0x07, 0xd6, 0xbc, 0xdd, 0x4e, 0xda, 0x6e, 0xce, 0x14, 0xf6, 0x80, 0x88, 0x75, 0x4f, 0x88, 0x8f,
		0xb8, 0xed, 0x55, 0x07, 0xee, 0x93, 0x4e, 0xd2, 0x37, 0x1e, 0xc5, 0xf0, 0xa6, 0x8e, 0x46, 0x64,
	};
	if (memcmp(e, e256, 64) != 0) {
		panic("ydk: AES-XTS-256 known-answer self-test failed");
	}
	/* IEEE 1619 の例 2: Key1 = 11..、Key2 = 22..、セクター 0x3333333333、平文 44.. の 32 バイト */
	static const uint8_t x2[32] = {
		0xc4, 0x54, 0x18, 0x5e, 0x6a, 0x16, 0x93, 0x6e, 0x39, 0x33, 0x40, 0x38, 0xac, 0xef, 0x83, 0x8b,
		0xfb, 0x18, 0x6f, 0xff, 0x74, 0x80, 0xad, 0xc4, 0x28, 0x93, 0x82, 0xec, 0xd6, 0xd3, 0x94, 0xf0,
	};
	uint8_t k11[16], k22[16], s3[16] = {0x33, 0x33, 0x33, 0x33, 0x33}, p44[32];
	memset(k11, 0x11, sizeof(k11));
	memset(k22, 0x22, sizeof(k22));
	memset(p44, 0x44, sizeof(p44));
	ydk_aes_xts_encrypt.init(&ydk_aes_xts_encrypt, (ccxts_ctx *)&xc, 16, k11, k22);
	ydk_aes_xts_encrypt.set_tweak((const ccxts_ctx *)&xc, (ccxts_tweak *)tw, s3);
	ydk_aes_xts_encrypt.xts((const ccxts_ctx *)&xc, (ccxts_tweak *)tw, 2, p44, xct);
	if (memcmp(xct, x2, 32) != 0) {
		panic("ydk: AES-XTS self-test (IEEE 1619 vector 2) failed");
	}
}

/*
 * 仮想 IOAESAccelerator (aesaccel_ydk.cpp) 向けの純 C の AES 呼び口。
 * mode: 0=ECB, 1=CBC, 2=CTR。enc: 1=暗号化, 0=復号 (CTR は対称)。
 * len は 16 の倍数。in == out のインプレース処理に対応し、CBC/CTR では iv[16] を更新する。
 */
int ydk_aes_crypt_raw(int mode, int enc, const uint8_t *key, size_t key_nbytes, uint8_t iv[16],
    const uint8_t *in, uint8_t *out, size_t len);
int
ydk_aes_crypt_raw(int mode, int enc, const uint8_t *key, size_t key_nbytes, uint8_t iv[16],
    const uint8_t *in, uint8_t *out, size_t len)
{
	if (key == NULL || in == NULL || out == NULL || (len & 15) != 0) {
		return -1;
	}
	struct ydk_aes_ctx c;
	if (aes_expand(&c, key_nbytes, key) != 0) {
		return -1;
	}
	size_t nblocks = len / 16;
	if (mode == 0) { /* ECB */
		for (size_t n = 0; n < nblocks; n++) {
			uint8_t blk[16];
			memcpy(blk, in + 16 * n, 16);
			if (enc) {
				aes_encrypt_block(&c, blk, out + 16 * n);
			} else {
				aes_decrypt_block(&c, blk, out + 16 * n);
			}
		}
	} else if (mode == 1) { /* CBC */
		uint8_t v[16] = { 0 };
		if (iv != NULL) {
			memcpy(v, iv, 16);
		}
		if (enc) {
			cbc_encrypt((const cccbc_ctx *)&c, (cccbc_iv *)v, nblocks, in, out);
		} else {
			cbc_decrypt((const cccbc_ctx *)&c, (cccbc_iv *)v, nblocks, in, out);
		}
		if (iv != NULL) {
			memcpy(iv, v, 16);
		}
	} else if (mode == 2) { /* CTR (128-bit big-endian counter) */
		uint8_t ctr[16] = { 0 };
		if (iv != NULL) {
			memcpy(ctr, iv, 16);
		}
		for (size_t n = 0; n < nblocks; n++) {
			uint8_t ks[16];
			aes_encrypt_block(&c, ctr, ks);
			for (int k = 0; k < 16; k++) {
				out[16 * n + k] = (uint8_t)(in[16 * n + k] ^ ks[k]);
			}
			for (int b = 15; b >= 0; b--) {
				if (++ctr[b] != 0) {
					break;
				}
			}
		}
		if (iv != NULL) {
			memcpy(iv, ctr, 16);
		}
	} else {
		memset(&c, 0, sizeof(c));
		return -1;
	}
	memset(&c, 0, sizeof(c));
	return 0;
}
