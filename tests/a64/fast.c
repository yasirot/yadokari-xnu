/*
 * SPDX-License-Identifier: MIT
 *
 * インタプリタの速い道 (simd.c と interp.c の、x86 のベクターの命令でまとめて計算する所) の答え合わせ。同じ命令を、1 要素ずつの元のコード
 * (ref_a64_step。fast.sh が A64_SLOW で作るか、A64_REF の版から取り出す) でも走らせ、cpu の全部とメモリを比べる。
 *   fast.exe rand  <種> <万回> [マスク]    形ごとに、レジスタと境目の値を変えて。形 (Q、大きさ、番号など) ごとに、速い道を通った回数も数え、
 *                                         1 回も通らない形があれば失敗 (マスクで道を消した時は数えるだけ)
 *   fast.exe word  <種> <万回>             NEON とスカラー浮動小数点とベクターの読み書きの、でたらめな命令 (知らない命令の見分けも)
 *   fast.exe fault                         読み書きがページの境目をまたぐ所: 落ちるか、番地、cpu が変わらないこと
 *   fast.exe bench                         1 命令の時間 (前と後)
 */
#include "../../src/a64/a64.h"
#include <immintrin.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>

enum a64_stop ref_a64_step(struct a64_cpu *cpu);
extern unsigned a64_fast_mask, a64_fast_mask_i;
extern unsigned long long a64_fast_hits;

static uint64_t seed = 1;
static inline uint64_t rnd(void)
{
	seed ^= seed << 13;
	seed ^= seed >> 7;
	seed ^= seed << 17;
	return seed * 0x2545f4914f6cdd1dull;
}

/* 形: free の 1 のビットは変える (下の 5 ビットずつのレジスタの欄は regs で)。kind は値の寄せ方 */
enum { VI, VF, VH, VM, GP };
enum { RD = 1, RN = 2, RM = 4, RA = 8, RM4 = 16 };
struct form {
	const char *name;
	uint32_t base, free;
	int regs, kind, need; /* need: 1 = 有効な形は全部、速い道を 1 回は通る */
};
#define R3 (RD | RN | RM)
#define R2 (RD | RN)
#define QU 0x60000000u
#define SZ 0x00c00000u
static const struct form forms[] = {
	{"SHADD など (0〜2、4、5)", 0x0e200400, QU | SZ | 0x7800, R3, VI, 0},
	{"SHADD/UHADD", 0x0e200400, QU | SZ, R3, VI, 1},
	{"SRHADD/URHADD", 0x0e201400, QU | SZ, R3, VI, 1},
	{"SHSUB/UHSUB", 0x0e202400, QU | SZ, R3, VI, 1},
	{"SQADD/UQADD", 0x0e200c00, QU | SZ, R3, VI, 1},
	{"SQSUB/UQSUB", 0x0e202c00, QU | SZ, R3, VI, 1},
	{"SQADD/SQSUB スカラー", 0x5e200c00, 0x20c02000, R3, VI, 1},
	{"SSHL/SQSHL/SRSHL/SQRSHL", 0x0e204400, QU | SZ | 0x1800, R3, VI, 1},
	{"SSHL など スカラー", 0x5e204400, 0x20c01800, R3, VI, 1},
	{"MLA/MLS/MUL/PMUL .8B", 0x0e209400, QU | 0x0800, R3, VI, 1},
	{"SQDMULH/SQRDMULH", 0x0e20b400, QU | SZ, R3, VI, 1},
	{"SQDMULH スカラー", 0x5e20b400, 0x20c00000, R3, VI, 1},
	{"SQRDMLAH/SQRDMLSH", 0x2e008400, 0x40c00800, R3, VI, 1},
	{"SQRDMLAH スカラー", 0x7e008400, 0x00c00800, R3, VI, 1},
	{"SDOT/UDOT", 0x0e809400, QU, R3, VI, 1},
	{"SDOT/UDOT 要素", 0x0f80e000, QU | 0x00200800, R3, VI, 1},
	{"SQDMLAL/SQDMLSL/SQDMULL", 0x0e209000, 0x40c06000, R3, VI, 0},
	{"SQDMLAL", 0x0e209000, 0x40c00000, R3, VI, 1},
	{"SQDMLSL", 0x0e20b000, 0x40c00000, R3, VI, 1},
	{"SQDMULL", 0x0e20d000, 0x40c00000, R3, VI, 1},
	{"SQDMLAL スカラー", 0x5e209000, 0x00c02000, R3, VI, 1},
	{"SQDMULL スカラー", 0x5e20d000, 0x00c00000, R3, VI, 1},
	{"PMULL .8B", 0x0e20e000, 0x40000000, R3, VI, 1},
	{"SABAL/SABDL .2D", 0x0ea05000, QU | 0x2000, R3, VI, 1},
	{"SQDMULH/SQRDMULH 要素", 0x0f00c000, 0x40e01800, RD | RN | RM, VI, 1},
	{"SQDMULH 要素 スカラー", 0x5f00c000, 0x00e01800, R3, VI, 1},
	{"SQRDMLAH/SH 要素", 0x2f00d000, 0x40e02800, R3, VI, 1},
	{"SQRDMLAH/SH 要素 スカラー", 0x7f00d000, 0x00e02800, R3, VI, 1},
	{"SQDMLAL/SL 要素", 0x0f003000, 0x40e04800, R3, VI, 1},
	{"SQDMULL 要素", 0x0f00b000, 0x40e00800, R3, VI, 1},
	{"SQDMLAL/SL 要素 スカラー", 0x5f003000, 0x00e04800, R3, VI, 1},
	{"SQDMULL 要素 スカラー", 0x5f00b000, 0x00e00800, R3, VI, 1},
	{"SADDLP/UADDLP/ADALP", 0x0e202800, QU | SZ | 0x4000, R2, VI, 1},
	{"CLS/CLZ", 0x0e204800, QU | SZ, R2, VI, 1},
	{"RBIT", 0x2e605800, 0x40000000, R2, VI, 1},
	{"SQABS/SQNEG", 0x0e207800, QU | SZ, R2, VI, 1},
	{"SQABS/SQNEG スカラー", 0x5e207800, 0x20c00000, R2, VI, 1},
	{"ABS/NEG", 0x0e20b800, QU | SZ, R2, VI, 1},
	{"ABS/NEG スカラー", 0x5ee0b800, 0x20000000, R2, VI, 1},
	{"SQXTUN", 0x2e212800, 0x40c00000, R2, VI, 1},
	{"SQXTN/UQXTN", 0x0e214800, QU | SZ, R2, VI, 1},
	{"SQXTUN スカラー", 0x7e212800, 0x00c00000, R2, VI, 1},
	{"SQXTN/UQXTN スカラー", 0x5e214800, 0x20c00000, R2, VI, 1},
	{"SADDLV/UADDLV", 0x0e303800, QU | SZ, R2, VI, 1},
	{"SSHR/SSRA/SRSHR/SRSRA", 0x0f000400, QU | 0x007f3000, R2, VI, 1},
	{"SSHR など スカラー", 0x5f000400, 0x207f3000, R2, VI, 1},
	{"SRI", 0x2f004400, 0x407f0000, R2, VI, 1},
	{"SHL/SLI", 0x0f005400, QU | 0x007f0000, R2, VI, 1},
	{"SRI/SLI スカラー", 0x7f404400, 0x003f1000, R2, VI, 1},
	{"SQSHLU", 0x2f006400, 0x407f0000, R2, VI, 1},
	{"SQSHL/UQSHL 即値", 0x0f007400, QU | 0x007f0000, R2, VI, 1},
	{"SQSHLU スカラー", 0x7f006400, 0x007f0000, R2, VI, 1},
	{"SQSHL/UQSHL 即値 スカラー", 0x5f007400, 0x207f0000, R2, VI, 1},
	{"SQSHRUN/SQRSHRUN", 0x2f008400, 0x407f0800, R2, VI, 1},
	{"SQSHRN/UQSHRN と丸め", 0x0f009400, QU | 0x007f0800, R2, VI, 1},
	{"SQSHRUN など スカラー", 0x7f008400, 0x007f0800, R2, VI, 1},
	{"SQSHRN など スカラー", 0x5f009400, 0x207f0800, R2, VI, 1},
	{"TBX", 0x0e001000, 0x40006000, R3, VI, 1},
	{"SHA1C/P/M", 0x5e000000, 0x00003000, R3, VI, 0},
	{"SHA1C", 0x5e000000, 0, R3, VI, 1},
	{"SHA1P", 0x5e001000, 0, R3, VI, 1},
	{"SHA1M", 0x5e002000, 0, R3, VI, 1},
	{"SHA1SU0", 0x5e003000, 0, R3, VI, 1},
	{"SHA1H", 0x5e280800, 0, R2, VI, 1},
	{"SHA1SU1", 0x5e281800, 0, R2, VI, 1},
	{"SHA512H", 0xce608000, 0, R3, VI, 1},
	{"SHA512H2", 0xce608400, 0, R3, VI, 1},
	{"SHA512SU1", 0xce608800, 0, R3, VI, 1},
	{"RAX1", 0xce608c00, 0, R3, VI, 1},
	{"SHA512SU0", 0xcec08000, 0, R2, VI, 1},
	{"XAR", 0xce800000, 0x0000fc00, R3, VI, 1},
	/* 浮動小数点。free の 0x00800000 は a、0x00400000 は sz */
	{"FMAXNM/FMINNM と隣どうし", 0x0e20c400, QU | SZ, R3, VF, 1},
	{"FMLA/FMLS", 0x0e20cc00, 0x40c00000, R3, VF, 1},
	{"FADD/FSUB/FADDP/FABD", 0x0e20d400, QU | SZ, R3, VF, 1},
	{"FMUL/FMULX", 0x0e20dc00, QU | 0x00400000, R3, VF, 1},
	{"FCMEQ/GE/GT", 0x0e20e400, QU | SZ, R3, VF, 1},
	{"FACGE/FACGT", 0x2e20ec00, 0x40c00000, R3, VF, 1},
	{"FMAX/FMIN と隣どうし", 0x0e20f400, QU | SZ, R3, VF, 1},
	{"FRECPS/FRSQRTS/FDIV", 0x0e20fc00, QU | SZ, R3, VF, 1},
	{"FMULX/FCMxx/FACxx/FABD/FRECPS スカラー", 0x5e20c400, 0x20c03800, R3, VF, 1},
	{"FMULX/FMUL/FMLA/FMLS 要素", 0x0f801000, QU | 0x0060c800, R3, VF, 1},
	{"同じく スカラー", 0x5f801000, 0x2060c800, R3, VF, 1},
	{"FMLAL/FMLSL", 0x0e20ec00, 0x40800000, R3, VF, 1},
	{"FMLAL2/FMLSL2", 0x2e20cc00, 0x40800000, R3, VF, 1},
	{"FMLAL/FMLSL 要素", 0x0f800000, 0x40304800, RD | RN | RM4, VF, 1},
	{"FMLAL2/FMLSL2 要素", 0x2f808000, 0x40304800, RD | RN | RM4, VF, 1},
	{"FCMLA", 0x2e00c400, 0x40c01800, R3, VF, 1},
	{"FCADD", 0x2e00e400, 0x40c01000, R3, VF, 1},
	{"FCMLA 要素", 0x2f001000, 0x40e06800, R3, VF, 1},
	{"FRINT/FCVT など (0x18〜0x1b)", 0x0e218800, QU | SZ | 0x3000, R2, VF, 1},
	{"FCVTA/SCVTF/FRECPE", 0x0e21c800, QU | 0x00401000, R2, VF, 1},
	{"FRECPE/FRSQRTE", 0x0ea1d800, QU | 0x00400000, R2, VF, 1},
	{"FSQRT", 0x2ea1f800, 0x40400000, R2, VF, 1},
	{"FCM 0/FABS/FNEG", 0x0ea0c800, QU | 0x00403000, R2, VF, 1},
	{"FCVT など スカラー", 0x5e21a800, 0x20c01000, R2, VF, 1},
	{"FCVTA/SCVTF スカラー", 0x5e21c800, 0x20401000, R2, VF, 1},
	{"FRECPE/FRSQRTE スカラー", 0x5ea1d800, 0x20400000, R2, VF, 1},
	{"FCM 0 スカラー", 0x5ea0c800, 0x20403000, R2, VF, 1},
	{"SCVTF/UCVTF 固定", 0x0f00e400, QU | 0x007f0000, R2, VF, 1},
	{"FCVTZS/FCVTZU 固定", 0x0f00fc00, QU | 0x007f0000, R2, VF, 1},
	{"SCVTF/UCVTF 固定 スカラー", 0x5f00e400, 0x207f0000, R2, VF, 1},
	{"FCVTZS/FCVTZU 固定 スカラー", 0x5f00fc00, 0x207f0000, R2, VF, 1},
	{"FCVTL 半", 0x0e217800, 0x40000000, R2, VH, 1},
	{"FCVTN 半", 0x0e216800, 0x40000000, R2, VF, 1},
	{"FMAXV など", 0x2e30c800, 0x40803000, R2, VF, 1},
	{"FADDP スカラー", 0x7e30d800, 0x00400000, R2, VF, 1},
	{"FMAXP など スカラー", 0x7e30c800, 0x00c03000, R2, VF, 1},
	/* 半精度 */
	{"半 FMAXNM/FMLA/FADD/FMULX/..", 0x0e400400, QU | 0x00803800, R3, VH, 1},
	{"半 同 スカラー", 0x5e400400, 0x20803800, R3, VH, 1},
	{"半 FMLA/FMUL/FMULX 要素", 0x0f001000, QU | 0x0030c800, RD | RN | RM4, VH, 1},
	{"半 要素 スカラー", 0x5f001000, 0x2030c800, RD | RN | RM4, VH, 1},
	{"半 FRINT/FCVT", 0x0e798800, QU | 0x00803000, R2, VH, 1},
	{"半 FCVTA/SCVTF", 0x0e79c800, QU | 0x00001000, R2, VH, 1},
	{"半 FCM 0/FABS/FNEG", 0x0ef8c800, QU | 0x00003000, R2, VH, 1},
	{"半 FSQRT", 0x2ef9f800, 0x40000000, R2, VH, 1},
	{"半 FMAXV など", 0x0e30c800, 0x40803000, R2, VH, 1},
	{"半 FADDP/FMAXP スカラー", 0x5e30c800, 0x00803000, R2, VH, 1},
	/* スカラーの浮動小数点 */
	{"FMUL〜FMINNM", 0x1e200800, 0x00c07000, R3, VF, 1},
	{"半 FMADD", 0x1fc00000, 0x00208000, R3 | RA, VH, 1},
	{"FRINT/FSQRT/FCVT", 0x1e204000, 0x00df8000, R2, VF, 0},
	{"FRINTA", 0x1e264000, 0x00c00000, R2, VF, 1},
	{"半 FCVT h,s と s,h と d,h", 0x1ee24000, 0x00008000, R2, VH, 1},
	{"FCVT h,s", 0x1e23c000, 0, R2, VF, 1},
	{"FCVTxS/xU → 整数", 0x1e200000, 0x80d90000, R2, VF, 1},
	{"FCVTAS/FCVTAU", 0x1e240000, 0x80c10000, R2, VF, 1},
	{"FCVTZS/FCVTZU 固定 → 整数", 0x1e180000, 0x80c1fc00, R2, VF, 1},
	{"半 スカラー → 整数", 0x1ee00000, 0x80190000, R2, VH, 1},
	/* 整数のレジスタ */
	{"CRC32B/H/W と C", 0x1ac04000, 0x00001c00, R3, GP, 0},
	{"CRC32X", 0x9ac04c00, 0x00001000, R3, GP, 1},
	{"CRC32B", 0x1ac04000, 0x00001000, R3, GP, 1},
	{"CRC32H", 0x1ac04400, 0x00001000, R3, GP, 1},
	{"CRC32W", 0x1ac04800, 0x00001000, R3, GP, 1},
	/* メモリ。rn は番地、後で足す形の rm は小さい数 */
	{"LD4/ST4", 0x0c000000, 0x40400c00, RD, VM, 1},
	{"LD3/ST3", 0x0c004000, 0x40400c00, RD, VM, 1},
	{"LD2/ST2", 0x0c008000, 0x40400c00, RD, VM, 1},
	{"LD4/3/2 後で足す", 0x0c800000, 0x40400c00, RD | RM, VM, 1},
	{"LD3 後で足す", 0x0c804000, 0x40400c00, RD | RM, VM, 1},
	{"LD2 後で足す", 0x0c808000, 0x40400c00, RD | RM, VM, 1},
	{"LDn/STn レーン", 0x0d000000, 0x40607c00, RD, VM, 0},
	{"LDn/STn レーン .B", 0x0d000000, 0x40603c00, RD, VM, 1},
	{"LDn/STn レーン .H", 0x0d004000, 0x40603800, RD, VM, 1},
	{"LDn/STn レーン .S/.D", 0x0d008000, 0x40603400, RD, VM, 1},
	{"LDn/STn レーン 後で足す", 0x0d800000, 0x4060fc00, RD | RM, VM, 0},
	{"LDnR", 0x0d40c000, 0x40202c00, RD, VM, 1},
	{"LDnR 後で足す", 0x0dc0c000, 0x40202c00, RD | RM, VM, 1},
};
#define NF (sizeof forms / sizeof *forms)

static uint32_t spread(uint32_t mask, uint64_t r) { return _pdep_u32((uint32_t)r, mask); }

static const uint16_t eh[] = {0, 0x8000, 1, 0x8001, 0x3ff, 0x400, 0x7bff, 0xfbff, 0x7c00, 0xfc00, 0x3c00, 0xbc00, 0x3800, 0xb800, 0x3e00, 0x4100, 0x3801, 0x37ff, 0x7800, 0xf800, 0x77ff, 0x7fff, 0xffff, 0xff, 0x100, 0x7e00, 0x7c01, 0xfe00, 0xfd00};
static const uint32_t es[] = {0, 0x80000000, 1, 0x80000001, 0x7fffff, 0x800000, 0x80800000, 0x7f7fffff, 0xff7fffff, 0x7f800000, 0xff800000, 0x3f800000, 0xbf800000, 0x3f000000, 0xbf000000, 0x3fc00000, 0x40200000, 0xc0200000, 0x3effffff, 0x3f000001, 0x4b000000, 0x4affffff,
	0x4f000000, 0xcf000000, 0x4effffff, 0xcf000001, 0x4f800000, 0x4f7fffff, 0x5f000000, 0x477fe000, 0x477ff000, 0x477fefff, 0x33000000, 0x33000001, 0x33800000, 0x387fc000, 0x7fffffff, 0xffffffff, 0xffff, 0x10000, 0x7fc00000, 0x7f800001, 0xffc00000};
static const uint64_t ed[] = {0, 0x8000000000000000, 1, 0x8000000000000001, 0xfffffffffffff, 0x10000000000000, 0x7fefffffffffffff, 0x7ff0000000000000, 0xfff0000000000000, 0x3ff0000000000000, 0xbff0000000000000, 0x3fe0000000000000, 0xbfe0000000000000, 0x3ff8000000000000,
	0x4004000000000000, 0xc004000000000000, 0x3fdfffffffffffff, 0x4330000000000000, 0x432fffffffffffff, 0x43e0000000000000, 0xc3e0000000000000, 0x43dfffffffffffff, 0x43f0000000000000, 0x43efffffffffffff, 0x41e0000000000000, 0xc1e0000000000000, 0x41dfffffffc00000,
	0x41f0000000000000, 0x7fffffffffffffff, 0xffffffffffffffff, 0x7fffffff, 0x80000000, 0xffffffff, 0x100000000, 0x8000000080000000, 0x7ff8000000000000, 0x7ff0000000000001, 0xfff8000000000000};
static const uint8_t eb[] = {0, 1, 2, 7, 8, 9, 15, 16, 17, 0x7f, 0x80, 0x81, 0xfe, 0xff, 0xf8, 0xf7, 0xf0, 0xef, 31, 32, 33, 0xe0, 0xdf, 63, 64, 65, 0xc0, 0xbf};
#define PICK(a, r) (a)[(uint32_t)((r) >> 32) * (uint64_t)(sizeof(a) / sizeof *(a)) >> 32]
#define NN(a, n, r) (a)[(uint32_t)((r) >> 32) * (uint64_t)(sizeof(a) / sizeof *(a) - (n)) >> 32] /* 後ろの NaN を除く */

static void fill(union a64_v *v, int kind)
{
	uint64_t r = rnd();
	unsigned how = r & 15;
	const int nan = (r >> 4 & 7) == 0; /* 浮動小数点では、NaN はたまに (多いと、全部が元のコードに渡る) */
	v->d[0] = rnd();
	v->d[1] = rnd();
	if (kind == VH || (kind == VF && how < 3)) {
		for (int k = 0; k < 8; k++) {
			uint64_t x = rnd();
			if (how & 1 && (x & 3) == 0)
				v->h[k] = nan ? PICK(eh, x) : NN(eh, 4, x);
			else if (how & 4)
				v->h[k] = (uint16_t)((x >> 8 & 0x8fff) + 0x3000); /* ほどよい大きさ */
			else if (!nan && (v->h[k] & 0x7c00) == 0x7c00)
				v->h[k] &= 0xbfff;
		}
	} else if (kind == VF && how < 9) {
		for (int k = 0; k < 4; k++) {
			uint64_t x = rnd();
			if ((x & 3) == 0)
				v->s[k] = nan ? PICK(es, x) : NN(es, 5, x);
			else if (x & 4)
				v->s[k] = (uint32_t)(0x3c000000u + (uint32_t)(x >> 8) % 0x14000000u) | (uint32_t)(x >> 60) << 31;
			else if (x & 8) /* 半分のちょうどと、その隣 */
				v->s[k] = (uint32_t)_mm_cvtsi128_si32(_mm_castps_si128(_mm_set_ss((float)(int8_t)(x >> 8) + 0.5f))) + (uint32_t)((x >> 32) % 3) - 1;
			else if (!nan && (v->s[k] & 0x7f800000) == 0x7f800000)
				v->s[k] &= 0xbfffffff;
		}
	} else if (kind == VF) {
		for (int k = 0; k < 2; k++) {
			uint64_t x = rnd();
			if ((x & 3) == 0)
				v->d[k] = nan ? PICK(ed, x) : NN(ed, 3, x);
			else if (x & 4)
				v->d[k] = (0x3f80000000000000 + (x >> 8) % 0x0500000000000000) | x >> 60 << 63;
			else if (x & 8)
				v->d[k] = (uint64_t)_mm_cvtsi128_si64(_mm_castpd_si128(_mm_set_sd((double)(int8_t)(x >> 8) + 0.5))) + (x >> 32) % 3 - 1;
			else if (!nan && (v->d[k] & 0x7ff0000000000000) == 0x7ff0000000000000)
				v->d[k] &= 0xbfffffffffffffff;
		}
	} else if (how < 4) {
		for (int k = 0; k < 16; k++)
			v->b[k] = PICK(eb, rnd());
	} else if (how < 7) {
		static const uint16_t e[] = {0, 1, 0x7fff, 0x8000, 0x8001, 0xffff, 0xff, 0x100, 0x7f, 0x80, 0xff80, 0xff7f, 0x4000, 0xc000, 0xfff0, 0xffef, 16, 17};
		for (int k = 0; k < 8; k++)
			v->h[k] = PICK(e, rnd());
	} else if (how < 10) {
		static const uint32_t e[] = {0, 1, 0x7fffffff, 0x80000000, 0x80000001, 0xffffffff, 0xffff, 0x10000, 0x7fff, 0x8000, 0xffff8000, 0xffff7fff, 0x40000000, 0xc0000000, 0xffffffe0, 0xffffffdf, 32, 33};
		for (int k = 0; k < 4; k++)
			v->s[k] = PICK(e, rnd());
	} else if (how < 13) {
		for (int k = 0; k < 2; k++)
			v->d[k] = NN(ed, 3, rnd()) >> (rnd() & 1 ? rnd() & 63 : 0);
	}
}

static struct a64_cpu ca, cb; /* 元の、速い道 */
static uint32_t code[2];
static _Alignas(64) uint8_t mem0[256], mema[256], memb[256];
static unsigned mx_of(uint32_t fpcr)
{
	static const unsigned rc[4] = {0, _MM_ROUND_UP, _MM_ROUND_DOWN, _MM_ROUND_TOWARD_ZERO};
	return 0x1f80 | rc[fpcr >> 22 & 3] | (fpcr >> 24 & 1 ? _MM_FLUSH_ZERO_ON | 0x40 : 0);
}
static const char *who = "?";
static int report(uint32_t i, const struct a64_cpu *in, int ra, int rb)
{
	printf("NG %s: 命令 %08x 止まり方 %d / %d fpcr %08x fpsr %08x / %08x (初め %08x) pc %+lld\n", who, i, ra, rb, in->fpcr, ca.fpsr, cb.fpsr, in->fpsr, (long long)(cb.pc - ca.pc));
	unsigned r[4] = {i & 31, i >> 5 & 31, i >> 16 & 31, i >> 10 & 31};
	for (int k = 0; k < 4; k++)
		printf("  初め v%u %016llx%016llx x%u %llx\n", r[k], (unsigned long long)in->v[r[k]].d[1], (unsigned long long)in->v[r[k]].d[0], r[k], (unsigned long long)(r[k] < 31 ? in->x[r[k]] : in->sp));
	for (int k = 0; k < 32; k++) {
		if (memcmp(&ca.v[k], &cb.v[k], 16))
			printf("  v%d %016llx%016llx / %016llx%016llx\n", k, (unsigned long long)ca.v[k].d[1], (unsigned long long)ca.v[k].d[0], (unsigned long long)cb.v[k].d[1], (unsigned long long)cb.v[k].d[0]);
		if (k < 31 && ca.x[k] != cb.x[k])
			printf("  x%d %llx / %llx\n", k, (unsigned long long)ca.x[k], (unsigned long long)cb.x[k]);
	}
	return 1;
}
/* cb に入力がある。両方で走らせて比べる。違えば 1。*ok は元のコードが動かしたか */
static int one(uint32_t i, int mem, int *ok)
{
	static struct a64_cpu in;
	int ra, rb;
	code[0] = i;
	cb.pc = (uint64_t)(uintptr_t)code;
	ca = in = cb;
	if (mem) {
		memcpy(mema, mem0, sizeof mema);
		/* 同じ番地で走らせる */
		ra = ref_a64_step(&ca);
		memcpy(memb, mema, sizeof memb);
		memcpy(mema, mem0, sizeof mema);
		rb = a64_step(&cb);
	} else {
		unsigned mx = mx_of(cb.fpcr);
		if (seed >> 60 == 0) /* たまに、MXCSR が合っていない (インタプリタだけで走る時の) 形 */
			mx = 0x1f80;
		_mm_setcsr(mx);
		ra = ref_a64_step(&ca);
		_mm_setcsr(mx);
		rb = a64_step(&cb);
		_mm_setcsr(0x1f80);
	}
	*ok = ra == A64_OK;
	if (ra != rb || memcmp(&ca, &cb, sizeof ca) || (mem && memcmp(memb, mema, sizeof memb)))
		return report(i, &in, ra, rb);
	return 0;
}
static void fpcr_pick(void)
{
	uint64_t r = rnd();
	cb.fpcr = (r & 7) < 5 ? 0 : (uint32_t)(r >> 32) & 0x03c00000u;
	cb.fpsr = r >> 8 & 1 ? 0 : (uint32_t)(r >> 16) & 0x0800009fu;
}

#define NVAR 65536
static uint32_t nrun[NVAR], nhit[NVAR];
static int run_rand(uint64_t count, int masked)
{
	uint64_t total = 0, hits = 0, valid = 0;
	int bad = 0;
	a64_init(&cb);
	for (int k = 0; k < 32; k++)
		fill(&cb.v[k], VI);
	for (unsigned f = 0; f < NF; f++) {
		const struct form *fm = &forms[f];
		if (_pext_u32(fm->base, fm->free) && fm->kind != VM) { /* 書き間違い: 変えるビットが、初めから 1 */
			printf("NG 表: %s の free が base と重なる\n", fm->name);
			bad++;
		}
		const uint32_t nv = 1u << __builtin_popcount(fm->free);
		who = fm->name;
		if (nv > NVAR)
			return printf("NG 表: %s の形が多すぎる\n", fm->name), 1;
		memset(nrun, 0, sizeof nrun);
		memset(nhit, 0, sizeof nhit);
		for (uint64_t n = 0; n < count && bad < 20; n++) {
			uint64_t r = rnd();
			const uint32_t var = (nv - 1) & (uint32_t)n;
			uint32_t i = (fm->base & ~fm->free) | spread(fm->free, var);
			unsigned rd = r & 31, rn = r >> 5 & 31, rm = r >> 10 & 31, ra = r >> 15 & 31;
			if ((r >> 20 & 7) == 0) /* 同じレジスタ */
				rn = rd;
			if ((r >> 23 & 7) == 0)
				rm = rn;
			if ((r >> 26 & 7) == 0)
				rm = rd;
			int mem = fm->kind == VM, ok;
			if (mem && rn == 31)
				rn = 30;
			if (mem && rm == rn)
				rm = 31;
			i |= (fm->regs & RD ? rd : 0) | (fm->regs & RN || mem ? rn << 5 : 0);
			if (fm->regs & RM)
				i |= (rm << 16) & ~fm->free & 0x1f0000;
			if (fm->regs & RM4)
				i |= (rm & 15) << 16;
			if (fm->regs & RA)
				i |= ra << 10;
			if (mem) {
				if (n % 16 == 0)
					for (int k = 0; k < 256; k += 8)
						*(uint64_t *)(mem0 + k) = rnd();
				cb.x[rm == 31 ? 0 : rm] = rnd() >> 50;
				cb.x[rn] = (uint64_t)(uintptr_t)mema + 64 + (r >> 40 & 63);
				if (r >> 30 & 1) /* 番地の印 (TBI) */
					cb.x[rn] |= r >> 56 << 56;
				fill(&cb.v[(rd + (n & 3)) & 31], VI);
			} else if (fm->kind == GP) {
				cb.x[rn & 15] = rnd();
				cb.x[rm == 31 ? 0 : rm] = rnd();
			} else {
				if (r >> 33 & 1)
					fill(&cb.v[rd], fm->kind);
				if (r >> 34 & 3)
					fill(&cb.v[rn], fm->kind);
				fill(&cb.v[i >> 16 & 31], fm->kind);
				if (fm->regs & RA)
					fill(&cb.v[ra], fm->kind);
				if ((r >> 36 & 7) == 0) /* 等しい入力 */
					cb.v[rn] = cb.v[i >> 16 & 31];
				fpcr_pick();
			}
			unsigned long long h = a64_fast_hits;
			int b = one(i, mem, &ok);
			bad += b;
			if (b)
				cb = ca;
			total++;
			if (ok)
				nrun[var]++, valid++;
			if (a64_fast_hits != h) {
				nhit[var]++, hits++;
				if (!ok)
					printf("NG %s: 知らない命令 %08x を速い道が動かした\n", fm->name, i), bad++;
			}
		}
		uint32_t miss = 0, ex = 0, nval = 0, lo = ~0u;
		for (uint32_t k = 0; k < nv; k++) {
			const uint32_t w = (fm->base & ~fm->free) | spread(fm->free, k);
			if ((w & 0x9ff80400) == 0x0f000400) /* immh が 0: MOVI の仲間 (JIT が変換する) */
				continue;
			nval += nrun[k] != 0;
			if (nrun[k] && !nhit[k])
				miss++, ex = k;
			if (nrun[k] && nhit[k] < lo)
				lo = nhit[k];
		}
		if (getenv("FAST_V"))
			printf("  %-44s 形 %5u、通らない形 %u、いちばん少ない形 %u 回\n", fm->name, nval, miss, lo);
		if (miss && fm->need && !masked && nv * 40ull <= count) {
			printf("NG %s: 速い道を 1 回も通らない形 %u (例 %08x)\n", fm->name, miss, (fm->base & ~fm->free) | spread(fm->free, ex));
			bad++;
		}
	}
	printf("形ごと: %llu 回 (動く命令 %llu、速い道 %llu)、違い %d\n", (unsigned long long)total, (unsigned long long)valid, (unsigned long long)hits, bad);
	return bad;
}
static int run_word(uint64_t count)
{
	uint64_t valid = 0, h0 = a64_fast_hits;
	int bad = 0;
	who = "でたらめ";
	a64_init(&cb);
	for (int k = 0; k < 32; k++)
		fill(&cb.v[k], k & 1 ? VI : VF);
	for (uint64_t n = 0; n < count && bad < 20; n++) {
		uint64_t r = rnd();
		uint32_t i = (uint32_t)r;
		static const uint8_t top[] = {0x0e, 0x0f, 0x4e, 0x4f, 0x2e, 0x2f, 0x6e, 0x6f, 0x5e, 0x5f, 0x7e, 0x7f, 0x1e, 0x1f, 0x9e, 0xce, 0x0c, 0x0d, 0x4c, 0x4d, 0x1a, 0x9a};
		int ok, mem, t = PICK(top, r);
		i = (i & 0xffffff) | (uint32_t)t << 24;
		mem = (t & 0xbe) == 0x0c;
		if (r >> 32 & 1 && !mem) /* 半分は、1 つの入力の形 */
			i = (i & ~0x3e0000u) | (uint32_t)(r >> 34 & 1 ? 0x200000 : r >> 35 & 1 ? 0x300000 : 0x380000);
		unsigned rn = i >> 5 & 31;
		if (mem) {
			if (rn == 31)
				i &= ~(1u << 5), rn = 30;
			if ((i >> 16 & 31) == rn)
				i |= 31u << 16;
			cb.x[(i >> 16 & 31) % 31] = rnd() >> 50;
			cb.x[rn] = (uint64_t)(uintptr_t)mema + 64 + (r >> 40 & 63);
		} else {
			fill(&cb.v[rn], r >> 36 & 1 ? VI : r >> 37 & 1 ? VF : VH);
			fill(&cb.v[i >> 16 & 31], r >> 36 & 1 ? VI : r >> 37 & 1 ? VF : VH);
			cb.x[rn % 31] = rnd();
			fpcr_pick();
		}
		if ((i & 0xffe0fc00) == 0x9ac03000) /* PACGA は、足した所と関係がない */
			continue;
		int b = one(i, mem, &ok);
		bad += b;
		if (b)
			cb = ca;
		valid += (uint64_t)ok;
	}
	printf("でたらめな命令: %llu 回 (動く命令 %llu、速い道 %llu)、違い %d\n", (unsigned long long)count, (unsigned long long)valid, (unsigned long long)(a64_fast_hits - h0), bad);
	return bad;
}

/* --- フォルト --- */
static void *fj[5];
static volatile int armed;
static uint64_t f_addr;
static int f_write;
static __attribute__((noreturn, noinline, used)) void landing(void) { __builtin_longjmp(fj, 1); }
static LONG CALLBACK on_fault(EXCEPTION_POINTERS *e)
{
	if (!armed || e->ExceptionRecord->ExceptionCode != EXCEPTION_ACCESS_VIOLATION)
		return EXCEPTION_CONTINUE_SEARCH;
	armed = 0;
	f_write = (int)e->ExceptionRecord->ExceptionInformation[0];
	f_addr = e->ExceptionRecord->ExceptionInformation[1];
	e->ContextRecord->Rip = (DWORD64)(uintptr_t)landing;
	e->ContextRecord->Rsp = (e->ContextRecord->Rsp & ~15ull) - 256 - 8;
	return EXCEPTION_CONTINUE_EXECUTION;
}
static __attribute__((noinline)) int guarded(enum a64_stop (*fn)(struct a64_cpu *), struct a64_cpu *c)
{
	if (__builtin_setjmp(fj))
		return -1;
	armed = 1;
	int r = (int)fn(c);
	armed = 0;
	return r;
}
static int run_fault(void)
{
	uint8_t *p = VirtualAlloc((void *)0x5b0000000000ull, 0x30000, MEM_RESERVE, PAGE_NOACCESS);
	if (!p || !VirtualAlloc(p + 0x10000, 0x10000, MEM_COMMIT, PAGE_READWRITE))
		return printf("NG メモリを取れない\n"), 1;
	AddVectoredExceptionHandler(1, on_fault);
	uint64_t n = 0, nf = 0;
	int bad = 0;
	for (unsigned f = 0; f < NF; f++) {
		const struct form *fm = &forms[f];
		if (fm->kind != VM)
			continue;
		who = fm->name;
		for (uint32_t var = 0; var < 1u << __builtin_popcount(fm->free); var++)
			for (int side = 0; side < 2; side++)
				for (int off = -72; off <= 72; off++) {
					const uint32_t i = (fm->base & ~fm->free) | spread(fm->free, var) | (fm->regs & RM ? 2u << 16 : 0) | 1u << 5 | 30; /* v30、v31、v0、v1 */
					for (int k = 0; k < 32; k++)
						cb.v[k].d[0] = rnd(), cb.v[k].d[1] = rnd();
					code[0] = i;
					cb.pc = (uint64_t)(uintptr_t)code;
					cb.x[1] = (uint64_t)(uintptr_t)p + (side ? 0x20000 : 0x10000) + (uint64_t)(int64_t)off;
					cb.x[2] = 5;
					cb.fpcr = cb.fpsr = 0;
					ca = cb;
					static struct a64_cpu in;
					in = cb;
					int ra = guarded(ref_a64_step, &ca);
					uint64_t aa = f_addr;
					int wa = f_write;
					int rb = guarded(a64_step, &cb);
					n++;
					nf += ra == -1;
					if (ra != rb || memcmp(&ca, &cb, sizeof ca) || (ra == -1 && (aa != f_addr || wa != f_write || (in.insn = cb.insn, memcmp(&in, &cb, sizeof cb))))) {
						printf("NG フォルト %s: 命令 %08x ずれ %d 側 %d: %d / %d 番地 %llx / %llx\n", fm->name, i, off, side, ra, rb, (unsigned long long)aa, (unsigned long long)f_addr);
						if (++bad > 10)
							return bad;
					}
				}
	}
	printf("ページの境目: %llu 回 (フォルト %llu)、違い %d\n", (unsigned long long)n, (unsigned long long)nf, bad);
	return bad;
}

/* --- 時間 --- */
static double freq;
static double bench1(enum a64_stop (*fn)(struct a64_cpu *), uint32_t i, int kind)
{
	double best = 1e9;
	static _Alignas(16) union a64_v sv[3];
	static uint8_t buf[128];
	unsigned rn = i >> 5 & 31, rm = i >> 16 & 31;
	a64_init(&cb);
	for (int k = 0; k < 32; k++)
		for (int j = 0; j < 4; j++)
			cb.v[k].s[j] = kind == VH ? 0x3c003a00u + (uint32_t)(k * 0x00100021 + j) : kind == VF ? (j & 1 ? 0x3ff80000u : 0x3fc00000u) + (uint32_t)(k * 0x1357) : 0x12345678u * (uint32_t)(k + 3 * j + 1);
	if (kind == VF && (i & 0xbfbffc00) == 0x2ea1d800)
		cb.v[rn].d[0] = cb.v[rn].d[1] = 0x3fc000003fc00000;
	for (int k = 0; k < 31; k++)
		cb.x[k] = 0x123456789abcdefull * (uint64_t)(k + 1);
	if (kind == VM)
		cb.x[rn] = (uint64_t)(uintptr_t)buf;
	code[0] = i;
	const __m128i vn = _mm_load_si128((void *)&cb.v[rn]), vm = _mm_load_si128((void *)&cb.v[rm]);
	for (int t = 0; t < 40; t++) {
		LARGE_INTEGER a, b;
		QueryPerformanceCounter(&a);
		for (int k = 0; k < 2000; k++) {
			/* JIT の S_interp は、呼ぶ前にレジスタを 16 バイトずつ書き、戻ると 16 バイトずつ読む */
			_mm_store_si128((void *)&cb.v[rn], vn);
			_mm_store_si128((void *)&cb.v[rm], vm);
			cb.pc = (uint64_t)(uintptr_t)code;
			fn(&cb);
			_mm_store_si128((void *)&sv[0], _mm_load_si128((void *)&cb.v[i & 31]));
			__asm__ volatile("" : : : "memory");
		}
		QueryPerformanceCounter(&b);
		double ns = (double)(b.QuadPart - a.QuadPart) * 1e9 / freq / 2000;
		best = ns < best ? ns : best;
	}
	return best;
}
static void bench(void)
{
	static const struct { const char *name; uint32_t i; int kind; } t[] = {
		{"NOP (床)", 0xd503201f, VI}, {"ADD v.4s (床。元のコードのまま)", 0x4ea28420, VI}, {"CRC32X", 0x9ac24c20, GP}, {"CRC32W", 0x1ac24820, GP}, {"CRC32B", 0x1ac24020, GP},
		{"SHA1C", 0x5e020020, VI}, {"SHA1P", 0x5e021020, VI}, {"SHA1M", 0x5e022020, VI}, {"SHA1H", 0x5e280820, VI}, {"SHA1SU0", 0x5e023020, VI}, {"SHA1SU1", 0x5e281820, VI},
		{"SHA512H", 0xce628020, VI}, {"SHA512H2", 0xce628420, VI}, {"SHA512SU0", 0xcec08020, VI}, {"SHA512SU1", 0xce628820, VI}, {"RAX1", 0xce628c20, VI}, {"XAR", 0xce822820, VI},
		{"SDOT .4s", 0x4e829420, VI}, {"UDOT .4s 要素", 0x6f82e020, VI}, {"SQRDMULH .8h", 0x6e62b420, VI}, {"SQDMULH .4s", 0x4ea2b420, VI}, {"SQRDMULH .8h 要素", 0x4f42d020, VI}, {"SQRDMLAH .8h", 0x6e428420, VI}, {"SQDMLAL .4s", 0x0e629020, VI},
		{"LD2 .16b", 0x4c408020, VM}, {"LD3 .16b", 0x4c404020, VM}, {"LD4 .16b", 0x4c400020, VM}, {"LD4 .8b", 0x0c400020, VM}, {"LD4 .4s", 0x4c400820, VM}, {"ST2 .16b", 0x4c008020, VM}, {"ST3 .16b", 0x4c004020, VM}, {"ST4 .16b", 0x4c000020, VM}, {"ST4 .4s", 0x4c000820, VM},
		{"LD2R .4s", 0x4d60c820, VM}, {"LD4R .16b", 0x4d60e020, VM}, {"LD3 レーン .b", 0x4d402020, VM}, {"ST3 レーン .b", 0x4d002020, VM},
		{"FMAX .4s", 0x4e22f420, VF}, {"FMAXNM .4s", 0x4e22c420, VF}, {"FMIN .2d", 0x4ee2f420, VF}, {"FADDP .4s", 0x6e22d420, VF}, {"FADDP d (スカラー)", 0x7e70d820, VF}, {"FMAXV .4s", 0x6e30f820, VF}, {"FABD .4s", 0x6ea2d420, VF}, {"FACGE .4s", 0x6e22ec20, VF},
		{"FRECPS .4s", 0x4e22fc20, VF}, {"FRSQRTS .4s", 0x4ea2fc20, VF}, {"FRECPE .4s", 0x4ea1d820, VF}, {"FRSQRTE .4s", 0x6ea1d820, VF}, {"FMULX .4s", 0x4e22dc20, VF}, {"FCMLA .4s", 0x6e82c420, VF}, {"FCADD .4s", 0x6e82e420, VF},
		{"FRINTN .4s", 0x4e218820, VF}, {"FRINTA .4s", 0x6e218820, VF}, {"FCVTNS .4s", 0x4e21a820, VF}, {"FCVTAS .4s", 0x4e21c820, VF}, {"FCVTZU .4s", 0x6ea1b820, VF}, {"FCVTZS .2d", 0x4ee1b820, VF}, {"SCVTF .2d", 0x4e61d820, VI}, {"UCVTF .4s", 0x6e21d820, VI}, {"UCVTF .2d", 0x6e61d820, VI}, {"SCVTF .4s #8", 0x4f38e420, VI}, {"FCVTZS .4s #8", 0x4f38fc20, VF},
		{"FCVTL .4s ← .4h", 0x0e217820, VH}, {"FCVTN .4h ← .4s", 0x0e216820, VF}, {"FADD .8h", 0x4e421420, VH}, {"FMUL .8h", 0x6e421c20, VH}, {"FMLA .8h", 0x4e420c20, VH}, {"SCVTF .8h", 0x4e79d820, VI}, {"FCVTZS .8h", 0x4ef9b820, VH}, {"FMLAL .4s", 0x4e22ec20, VH},
		{"FMAX s (等しい)", 0x1e214820, VF}, {"FMAXNM d", 0x1e626820, VF}, {"FRINTA s", 0x1e264020, VF}, {"FCVTAS w, s", 0x1e240020, VF}, {"FCVTZS w, s, #16", 0x1e18c020, VF}, {"FCVT h, s", 0x1e23c020, VF}, {"FABD d", 0x7ee2d420, VF}, {"FCMGT s", 0x7ea2e420, VF},
		{"TBX 1", 0x4e021020, VI}, {"TBX 2", 0x4e023020, VI}, {"MUL .16b", 0x4e229c20, VI}, {"MLA .16b", 0x4e229420, VI}, {"UHADD .16b", 0x6e220420, VI}, {"SRHADD .8h", 0x4e621420, VI}, {"SQADD .4s", 0x4ea20c20, VI},
		{"SRSHL .8h", 0x4e625420, VI}, {"SQRSHL .16b", 0x4e225c20, VI}, {"SSHL .8h", 0x4e624420, VI}, {"USHL .16b", 0x6e224420, VI}, {"SQSHL .4s #3", 0x4f237420, VI}, {"CLZ .4s", 0x6ea04820, VI}, {"CLZ .16b", 0x6e204820, VI}, {"CLS .8h", 0x4e604820, VI}, {"RBIT .16b", 0x6e605820, VI},
		{"SADDLP .16b", 0x4e202820, VI}, {"UADDLP .4s", 0x6ea02820, VI}, {"UADDLV .8h", 0x6e703820, VI}, {"SADDLV .16b", 0x4e303820, VI}, {"SSHR .16b #3", 0x4f0d0420, VI}, {"SRI .8b #4", 0x2f0c4420, VI}, {"SLI .16b #4", 0x6f0c5420, VI}, {"PMULL .8h", 0x0e22e020, VI}, {"SQXTN .2s", 0x0ea14820, VI}, {"SQRSHRN .2s #8", 0x0f389c20, VI}, {"UABAL .2d", 0x2ea25020, VI}, {"SQABS .16b", 0x4e207820, VI}};
	LARGE_INTEGER q;
	QueryPerformanceFrequency(&q);
	freq = (double)q.QuadPart;
	SetPriorityClass(GetCurrentProcess(), HIGH_PRIORITY_CLASS);
	printf("%-40s %8s %8s %6s\n", "ns / 命令 (a64_step。40 回の最小)", "前", "後", "倍");
	for (unsigned k = 0; k < sizeof t / sizeof *t; k++) {
		unsigned long long h = a64_fast_hits;
		double a = bench1(ref_a64_step, t[k].i, t[k].kind), b = bench1(a64_step, t[k].i, t[k].kind);
		printf("%-40s %8.1f %8.1f %6.1f%s\n", t[k].name, a, b, a / b, a64_fast_hits == h ? "  (元の道)" : "");
	}
}

int main(int argc, char **argv)
{
	const char *m = argc > 1 ? argv[1] : "";
	uint64_t n = argc > 3 ? strtoull(argv[3], NULL, 0) * 10000 : 200000;
	setvbuf(stdout, NULL, _IONBF, 0);
	if (argc > 2)
		seed = strtoull(argv[2], NULL, 0) * 0x9e3779b97f4a7c15ull + 1;
	if (argc > 4)
		a64_fast_mask = a64_fast_mask_i = (unsigned)strtoul(argv[4], NULL, 0);
	if (!strcmp(m, "rand"))
		return run_rand(n / NF, argc > 4) != 0;
	if (!strcmp(m, "word"))
		return run_word(n) != 0;
	if (!strcmp(m, "fault"))
		return run_fault() != 0;
	if (!strcmp(m, "bench"))
		return bench(), 0;
	return 2;
}
