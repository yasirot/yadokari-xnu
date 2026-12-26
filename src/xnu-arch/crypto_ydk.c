/*
 * SPDX-License-Identifier: MIT
 *
 * yadokari-xnu の arch 層: カーネルの暗号の関数の表 (libkern/libkern/crypto/register_crypto.h の crypto_functions)。
 *
 * 本物の Mac では corecrypto の kext (com.apple.kec.corecrypto) が起動の早い段で register_crypto_functions に表を
 * 渡す。ここには kext が無いので、arch 層が表を作って boot.c から登録する。中身は要ると名指しされたものから埋める
 * (空の欄を呼ぶと、ydkd-xnu が「dylib の外の例外 rip 0」と呼んだ所の鎖を出す)。
 *
 * - 乱数 (random_*): CPU の rdrand から作る。文脈 (ctx) は使わない (CPU ごとの状態を持たない)
 * - 要約 (ccdigest、cchmac) と SHA-256 / SHA-512: XNU 自身の osfmk/corecrypto にある実装 (ltc) を使う。MD5 と
 *   SHA-1 は XNU に無いので digest_ydk.c に置いた (HFS+ が MD5 を使う)。SHA-384 は要ると名指しされたら足す
 * - AES (ECB、CBC): aes_ydk.c (XNU に実装が無い)
 * - カーネルの乱数の生成器 (cckprng。osfmk/prng の read_random が使う。これも corecrypto の kext が
 *   register_and_init_prng で登録する): 同じく rdrand から作る。種と再播種は受け取って捨てる (rdrand は CPU の中の
 *   乱数の生成器で、ここで混ぜる必要が無い)
 */
#include <stdint.h>
#include <stddef.h>
#include <libkern/crypto/register_crypto.h>
#include <corecrypto/cckprng.h>
#include <corecrypto/ccdigest.h>
#include <corecrypto/cchmac.h>
#include <corecrypto/ccsha2.h>
#include <prng/random.h>

static uint64_t
rdrand64(void)
{
	uint64_t v;
	unsigned char ok;
	for (;;) {
		__asm__ volatile ("rdrand %0; setc %1" : "=r"(v), "=qm"(ok));
		if (ok) {
			return v;
		}
		__asm__ volatile ("pause");
	}
}

static void
ydk_random_generate(crypto_random_ctx_t ctx, void *random, size_t random_size)
{
	(void)ctx;
	uint8_t *p = random;
	while (random_size > 0) {
		uint64_t v = rdrand64();
		size_t n = random_size < sizeof(v) ? random_size : sizeof(v);
		for (size_t i = 0; i < n; i++) {
			p[i] = (uint8_t)(v >> (8 * i));
		}
		p += n;
		random_size -= n;
	}
}

/* [0, bound) の一様な乱数 (偏らないよう、余りの部分を捨ててやり直す) */
static void
ydk_random_uniform(crypto_random_ctx_t ctx, uint64_t bound, uint64_t *random)
{
	(void)ctx;
	if (bound == 0) {
		*random = 0;
		return;
	}
	uint64_t limit = UINT64_MAX - (UINT64_MAX % bound);
	uint64_t v;
	do {
		v = rdrand64();
	} while (v >= limit);
	*random = v % bound;
}

static size_t
ydk_random_kmem_ctx_size(void)
{
	return 16;
}

static void
ydk_random_kmem_init(crypto_random_ctx_t ctx)
{
	(void)ctx;
}

static void
ydk_digest_final(const struct ccdigest_info *di, ccdigest_ctx_t ctx, unsigned char *digest)
{
	di->final(di, ctx, digest);
}

static void
ydk_digest(const struct ccdigest_info *di, unsigned long len, const void *data, void *digest)
{
	ccdigest_di_decl(di, ctx);
	ccdigest_init(di, ctx);
	ccdigest_update(di, ctx, len, data);
	di->final(di, ctx, digest);
	ccdigest_di_clear(di, ctx);
}

/* corecrypto の乱数の生成器 (ccrng。cc_rand_generate が使う): rdrand */
static int
ydk_ccrng_generate(struct ccrng_state *rng, size_t outlen, void *out)
{
	(void)rng;
	ydk_random_generate(NULL, out, outlen);
	return 0;
}

static struct ccrng_state ydk_ccrng_state = { .generate = ydk_ccrng_generate };

static struct ccrng_state *
ydk_ccrng(int *error)
{
	if (error) {
		*error = 0;
	}
	return &ydk_ccrng_state;
}

static struct crypto_functions ydk_crypto = {
	.ccrng_fn = ydk_ccrng,
	.ccdigest_init_fn = ccdigest_init,
	.ccdigest_update_fn = ccdigest_update,
	.ccdigest_final_fn = ydk_digest_final,
	.ccdigest_fn = ydk_digest,
	.cchmac_init_fn = cchmac_init,
	.cchmac_update_fn = cchmac_update,
	.cchmac_final_fn = cchmac_final,
	.cchmac_fn = cchmac,
	.random_generate_fn = ydk_random_generate,
	.random_uniform_fn = ydk_random_uniform,
	.random_kmem_ctx_size_fn = ydk_random_kmem_ctx_size,
	.random_kmem_init_fn = ydk_random_kmem_init,
};

/* --- cckprng --- */
static void
ydk_kprng_init(struct cckprng_ctx *ctx, size_t seed_nbytes, const void *seed, size_t nonce_nbytes, const void *nonce,
    cckprng_getentropy getentropy, void *getentropy_arg)
{
	(void)ctx; (void)seed_nbytes; (void)seed; (void)nonce_nbytes; (void)nonce; (void)getentropy; (void)getentropy_arg;
}

static void
ydk_kprng_init_with_getentropy(struct cckprng_ctx *ctx, unsigned max_ngens, size_t seed_nbytes, const void *seed,
    size_t nonce_nbytes, const void *nonce, cckprng_getentropy getentropy, void *getentropy_arg)
{
	(void)max_ngens;
	ydk_kprng_init(ctx, seed_nbytes, seed, nonce_nbytes, nonce, getentropy, getentropy_arg);
}

static void
ydk_kprng_initgen(struct cckprng_ctx *ctx, unsigned gen_idx)
{
	(void)ctx;
	(void)gen_idx;
}

static void
ydk_kprng_reseed(struct cckprng_ctx *ctx, size_t nbytes, const void *seed)
{
	(void)ctx;
	(void)nbytes;
	(void)seed;
}

static void
ydk_kprng_refresh(struct cckprng_ctx *ctx)
{
	(void)ctx;
}

static void
ydk_kprng_generate(struct cckprng_ctx *ctx, unsigned gen_idx, size_t nbytes, void *out)
{
	(void)gen_idx;
	ydk_random_generate(ctx, out, nbytes);
}

static const struct cckprng_funcs ydk_kprng_funcs = {
	.init = ydk_kprng_init,
	.initgen = ydk_kprng_initgen,
	.reseed = ydk_kprng_reseed,
	.refresh = ydk_kprng_refresh,
	.generate = ydk_kprng_generate,
	.init_with_getentropy = ydk_kprng_init_with_getentropy,
};

static struct cckprng_ctx ydk_kprng_ctx;

/* digest_ydk.c */
extern const struct ccdigest_info ydk_md5_di, ydk_sha1_di;
extern void ydk_digest_selftest(void);

/* aes_ydk.c */
extern const struct ccmode_ecb ydk_aes_ecb_encrypt, ydk_aes_ecb_decrypt;
extern const struct ccmode_cbc ydk_aes_cbc_encrypt, ydk_aes_cbc_decrypt;
extern const struct ccmode_xts ydk_aes_xts_encrypt, ydk_aes_xts_decrypt;
extern void ydk_aes_selftest(void);

/* sha256_ni_ydk.c: CPU の SHA 命令が使えて自己試験が通れば SHA-NI、だめなら XNU の ltc */
extern const struct ccdigest_info *ydk_sha256_select(void);

void ydk_crypto_register(void);
void
ydk_crypto_register(void)
{
	ydk_crypto.ccsha256_di = ydk_sha256_select();
	ydk_crypto.ccsha512_di = ccsha512_di();
	/* MD5 と SHA-1 (digest_ydk.c。XNU に実装が無い) */
	ydk_crypto.ccmd5_di = &ydk_md5_di;
	ydk_crypto.ccsha1_di = &ydk_sha1_di;
	ydk_digest_selftest();
	ydk_aes_selftest();
	ydk_crypto.ccaes_ecb_encrypt = &ydk_aes_ecb_encrypt;
	ydk_crypto.ccaes_ecb_decrypt = &ydk_aes_ecb_decrypt;
	ydk_crypto.ccaes_cbc_encrypt = &ydk_aes_cbc_encrypt;
	ydk_crypto.ccaes_cbc_decrypt = &ydk_aes_cbc_decrypt;
	ydk_crypto.ccaes_xts_encrypt = &ydk_aes_xts_encrypt;
	ydk_crypto.ccaes_xts_decrypt = &ydk_aes_xts_decrypt;
	(void)register_crypto_functions(&ydk_crypto);
	register_and_init_prng(&ydk_kprng_ctx, &ydk_kprng_funcs);
}

/* 仮想 IOAESAccelerator など C++ 側から安全に呼べる SHA-256 補助 */
void ydk_sha256_buf(const void *data, size_t len, uint8_t out[32]);
void
ydk_sha256_buf(const void *data, size_t len, uint8_t out[32])
{
	const struct ccdigest_info *di = ydk_crypto.ccsha256_di != NULL ? ydk_crypto.ccsha256_di : ydk_sha256_select();
	ydk_digest(di, (unsigned long)len, data, out);
}
