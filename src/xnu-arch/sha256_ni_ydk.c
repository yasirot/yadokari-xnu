/*
 * SPDX-License-Identifier: MIT
 *
 * yadokari-xnu の arch 層: SHA-256 を CPU の SHA 命令 (SHA-NI) で計算する (crypto_ydk.c の表の ccsha256_di)。
 *
 * コード署名の確かめ (vm_fault の cs_validate_page) は、exec したプログラムのページを読み込むたびに 4KB の SHA-256 を
 * 計算する。オープンソースの XNU には Intel の速い実装 (VNG の asm) が無く、汎用の C の実装 (ltc) を使っていた
 * (posix_spawn を繰り返すプロファイルで、忙しい時間の約 5% が ccsha256_ltc_compress)。本物の Mac の corecrypto は
 * CPU の命令を使う。CPU が SHA-NI を持ち、起動の時の自己試験で ltc と同じ答えが出る時だけ使う。
 *
 * カーネルのコードはふだん XMM レジスタを使わない (切り替えで保存しない) ので、計算の間は割り込みを止める。
 * XNU のビルドは標準の見出しを使えない (-nostdinc) ので、immintrin.h の代わりにコンパイラの組み込み関数で書く
 */
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <mach/boolean.h>
#include <pexpert/pexpert.h>
#include <corecrypto/ccdigest.h>
#include <corecrypto/ccsha2.h>

extern void kprintf(const char *fmt, ...) __printflike(1, 2);
extern boolean_t ml_set_interrupts_enabled(boolean_t enable);
extern const uint32_t ccsha256_K[64];
extern const uint32_t ccsha256_initial_state[8];
extern void ccsha256_ltc_compress(ccdigest_state_t state, size_t nblocks, const void *buf);

typedef int v4si __attribute__((vector_size(16)));
typedef unsigned int v4su __attribute__((vector_size(16)));
typedef char v16qi __attribute__((vector_size(16)));
typedef short v8hi __attribute__((vector_size(16)));
typedef long long v2di __attribute__((vector_size(16)));

#define SHA_TARGET __attribute__((target("sha,ssse3,sse4.1")))

static inline SHA_TARGET v4si
ldu(const void *p)
{
	v4si v;
	memcpy(&v, p, sizeof(v));
	return v;
}

static inline SHA_TARGET void
stu(void *p, v4si v)
{
	memcpy(p, &v, sizeof(v));
}

#define SHUF32(a, imm) ((v4si)__builtin_ia32_pshufd((v4si)(a), (imm)))
#define ALIGNR(a, b, n) ((v4si)__builtin_ia32_palignr128((v16qi)(a), (v16qi)(b), (n)))
#define BLEND16(a, b, m) ((v4si)__builtin_ia32_pblendw128((v8hi)(a), (v8hi)(b), (m)))
#define PSHUFB(a, m) ((v4si)__builtin_ia32_pshufb128((v16qi)(a), (v16qi)(m)))
#define ADD32(a, b) ((v4si)((v4su)(a) + (v4su)(b)))

static SHA_TARGET void
sha256_ni_blocks(uint32_t state[8], const uint8_t *data, size_t nblocks)
{
	/* 各 32 ビットの語を big endian から読む */
	const v2di bswap = {0x0405060700010203LL, 0x0c0d0e0f08090a0bLL};
	v4si tmp = ldu(&state[0]);  /* DCBA */
	v4si st1 = ldu(&state[4]);  /* HGFE */
	tmp = SHUF32(tmp, 0xB1);    /* CDAB */
	st1 = SHUF32(st1, 0x1B);    /* EFGH */
	v4si st0 = ALIGNR(tmp, st1, 8);      /* ABEF */
	st1 = BLEND16(st1, tmp, 0xF0);       /* CDGH */
	while (nblocks--) {
		v4si abef = st0, cdgh = st1;
		v4si w[16];
		for (int i = 0; i < 16; i++) {
			v4si m;
			if (i < 4) {
				m = PSHUFB(ldu(data + 16 * i), bswap);
			} else {
				v4si t = __builtin_ia32_sha256msg1(w[i - 4], w[i - 3]);
				t = ADD32(t, ALIGNR(w[i - 1], w[i - 2], 4));
				m = __builtin_ia32_sha256msg2(t, w[i - 1]);
			}
			w[i] = m;
			v4si k = ADD32(m, ldu(&ccsha256_K[4 * i]));
			st1 = __builtin_ia32_sha256rnds2(st1, st0, k);
			k = SHUF32(k, 0x0E);
			st0 = __builtin_ia32_sha256rnds2(st0, st1, k);
		}
		st0 = ADD32(st0, abef);
		st1 = ADD32(st1, cdgh);
		data += 64;
	}
	tmp = SHUF32(st0, 0x1B);          /* FEBA */
	st1 = SHUF32(st1, 0xB1);          /* DCHG */
	st0 = BLEND16(tmp, st1, 0xF0);    /* DCBA */
	st1 = ALIGNR(st1, tmp, 8);        /* HGFE */
	stu(&state[0], st0);
	stu(&state[4], st1);
}

/* 割り込みを止める区間は 64 ブロック (4KB、数 µs) ずつ。大きな要約でも長く止めない */
#define SHA_NI_SLICE 64

static void
ydk_sha256_ni_compress(ccdigest_state_t state, size_t nblocks, const void *in)
{
	const uint8_t *p = in;
	while (nblocks > 0) {
		size_t n = nblocks < SHA_NI_SLICE ? nblocks : SHA_NI_SLICE;
		boolean_t ie = ml_set_interrupts_enabled(FALSE);
		sha256_ni_blocks((uint32_t *)(void *)state, p, n);
		(void)ml_set_interrupts_enabled(ie);
		p += 64 * n;
		nblocks -= n;
	}
}

static struct ccdigest_info ydk_sha256_ni_di;

static int
cpu_has_sha_ni(void)
{
	uint32_t a, b, c, d;
	__asm__ volatile ("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(1), "c"(0));
	int ssse3 = (c >> 9) & 1, sse41 = (c >> 19) & 1;
	__asm__ volatile ("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(0), "c"(0));
	if (a < 7) {
		return 0;
	}
	__asm__ volatile ("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(7), "c"(0));
	return ssse3 && sse41 && ((b >> 29) & 1);
}

/*
 * crypto_ydk.c から (表を登録する前に 1 度): SHA-NI が使え、自己試験で ltc と同じ答えなら SHA-NI の di、だめなら
 * XNU の ccsha256_di (ltc)。起動の引数 ydk_sha_ni=0 で使わない
 */
const struct ccdigest_info *ydk_sha256_select(void);
const struct ccdigest_info *
ydk_sha256_select(void)
{
	const struct ccdigest_info *ltc = ccsha256_di();
	uint32_t on = 1;
	(void)PE_parse_boot_argn("ydk_sha_ni", &on, sizeof(on));
	if (!on || !cpu_has_sha_ni()) {
		kprintf("ydk: sha256: %s; using the portable implementation\n", on ? "no SHA-NI" : "ydk_sha_ni=0");
		return ltc;
	}
	/* 自己試験: 決まった中身 (5 ブロック) を両方で圧縮して比べる。途中の 1、3 ブロックの区切りでも比べる */
	static uint8_t buf[64 * 5];
	uint32_t x = 0x12345678;
	for (size_t i = 0; i < sizeof(buf); i++) {
		x = x * 1103515245u + 12345u;
		buf[i] = (uint8_t)(x >> 16);
	}
	uint32_t s1[8], s2[8];
	size_t parts[3] = {1, 3, 5};
	for (int k = 0; k < 3; k++) {
		memcpy(s1, ccsha256_initial_state, sizeof(s1));
		memcpy(s2, ccsha256_initial_state, sizeof(s2));
		ccsha256_ltc_compress((ccdigest_state_t)(void *)s1, parts[k], buf);
		ydk_sha256_ni_compress((ccdigest_state_t)(void *)s2, parts[k], buf);
		if (memcmp(s1, s2, sizeof(s1)) != 0) {
			kprintf("ydk: sha256: SHA-NI self-test failed (%zu blocks); using the portable implementation\n", parts[k]);
			return ltc;
		}
	}
	ydk_sha256_ni_di = *ltc;
	ydk_sha256_ni_di.compress = ydk_sha256_ni_compress;
	kprintf("ydk: sha256: using SHA-NI (self-test passed)\n");
	return &ydk_sha256_ni_di;
}
