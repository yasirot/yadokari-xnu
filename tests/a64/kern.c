/*
 * SPDX-License-Identifier: MIT
 *
 * JIT の速さを見る、本物に近い形の計算 (tests/a64/jitbench.c が走らせる)。arm64 (clang) でビルドし、番地によらない生のコードにする。
 * 画像の縮小、ASTC の端点を探すような最小と最大、zlib の CRC、色の並べ替え (RGB / RGBA とプレーン)、半精度の掛け算、SDOT
 */
#include <arm_neon.h>
#include <arm_acle.h>
#include <stddef.h>
typedef uint8_t u8;
typedef uint32_t u32;
typedef uint64_t u64;
/* 入口の並び。jitbench.c は番号で呼ぶ: (dst, src, n バイト) → 値 */
__asm__(".text\n b k_box\n b k_ends\n b k_crc\n b k_inter\n b k_rgb\n b k_half\n b k_dot\n b k_round\n");

/* RGBA8 を縦横半分に (2 行は src と src + n / 2) */
u64 k_box(u8 *d, const u8 *s, size_t n)
{
	const u8 *a = s, *b = s + n / 2;
	for (size_t i = 0; i + 64 <= n / 2; i += 64, d += 32) {
		uint8x16x4_t p = vld4q_u8(a + i), q = vld4q_u8(b + i);
		uint8x8x4_t r;
		for (int c = 0; c < 4; c++)
			r.val[c] = vrshrn_n_u16(vpadalq_u8(vpaddlq_u8(p.val[c]), q.val[c]), 2);
		vst4_u8(d, r);
	}
	return 0;
}
/* 4x4 の RGBA8 のブロックごとに、最小と最大、軸への射影の最小と最大、丸めた重み */
u64 k_ends(u8 *d, const u8 *s, size_t n)
{
	u64 sum = 0;
	for (size_t i = 0; i + 64 <= n; i += 64, d += 16) {
		float32x4_t px[16], lo = vdupq_n_f32(1e9f), hi = vdupq_n_f32(-1e9f), av = vdupq_n_f32(0);
		for (int k = 0; k < 4; k++) {
			uint8x16_t v = vld1q_u8(s + i + 16 * k);
			uint16x8_t l = vmovl_u8(vget_low_u8(v)), h = vmovl_high_u8(v);
			px[4 * k] = vcvtq_f32_u32(vmovl_u16(vget_low_u16(l)));
			px[4 * k + 1] = vcvtq_f32_u32(vmovl_high_u16(l));
			px[4 * k + 2] = vcvtq_f32_u32(vmovl_u16(vget_low_u16(h)));
			px[4 * k + 3] = vcvtq_f32_u32(vmovl_high_u16(h));
		}
		for (int k = 0; k < 16; k++) {
			lo = vminq_f32(lo, px[k]);
			hi = vmaxq_f32(hi, px[k]);
			av = vaddq_f32(av, px[k]);
		}
		av = vmulq_n_f32(av, 1.0f / 16);
		float32x4_t dir = vsubq_f32(hi, lo);
		float len = vaddvq_f32(vmulq_f32(dir, dir)) + 1.0f, tlo = 1e9f, thi = -1e9f, t[16];
		for (int k = 0; k < 16; k++) {
			t[k] = vaddvq_f32(vmulq_f32(vsubq_f32(px[k], av), dir)) / len;
			tlo = __builtin_fminf(tlo, t[k]);
			thi = __builtin_fmaxf(thi, t[k]);
		}
		float32x4_t sc = vdupq_n_f32(15.0f / (thi - tlo + 1e-6f)), base = vdupq_n_f32(tlo);
		uint32x4_t w[4];
		for (int k = 0; k < 4; k++)
			w[k] = vcvtnq_u32_f32(vmulq_f32(vsubq_f32(vld1q_f32(t + 4 * k), base), sc));
		uint8x16_t o = vcombine_u8(vqmovn_u16(vcombine_u16(vqmovn_u32(w[0]), vqmovn_u32(w[1]))), vqmovn_u16(vcombine_u16(vqmovn_u32(w[2]), vqmovn_u32(w[3]))));
		vst1q_u8(d, o);
		sum += vmaxvq_u8(o) + (u64)vmaxvq_f32(hi);
	}
	return sum;
}
u64 k_crc(u8 *d, const u8 *s, size_t n)
{
	u32 c = ~0u;
	(void)d;
	for (size_t i = 0; i + 8 <= n; i += 8)
		c = __crc32d(c, *(const u64 *)(s + i));
	return ~c;
}
/* 4 つのプレーンを RGBA に */
u64 k_inter(u8 *d, const u8 *s, size_t n)
{
	size_t p = n / 4;
	for (size_t i = 0; i + 16 <= p; i += 16) {
		uint8x16x4_t v = {{vld1q_u8(s + i), vld1q_u8(s + p + i), vld1q_u8(s + 2 * p + i), vld1q_u8(s + 3 * p + i)}};
		vst4q_u8(d + 4 * i, v);
	}
	return 0;
}
/* RGB を BGRA に */
u64 k_rgb(u8 *d, const u8 *s, size_t n)
{
	size_t j = 0;
	for (size_t i = 0; i + 48 <= n * 3 / 4; i += 48, j += 64) {
		uint8x16x3_t v = vld3q_u8(s + i);
		uint8x16x4_t o = {{v.val[2], v.val[1], v.val[0], vdupq_n_u8(255)}};
		vst4q_u8(d + j, o);
	}
	return j;
}
/* RGBA16F に色を掛ける (アルファも)。単精度を通す形と、半精度のままの形 */
u64 k_half(u8 *d, const u8 *s, size_t n)
{
	const float16x8_t m = vreinterpretq_f16_u16(vdupq_n_u16(0x3a66));
	const float32x4_t g = vdupq_n_f32(0.9f);
	for (size_t i = 0; i + 32 <= n; i += 32) {
		uint16x8_t mask = vdupq_n_u16(0x3bff); /* ∞ と NaN を避ける */
		float16x8_t a = vreinterpretq_f16_u16(vandq_u16(vld1q_u16((const uint16_t *)(s + i)), mask));
		float16x8_t b = vreinterpretq_f16_u16(vandq_u16(vld1q_u16((const uint16_t *)(s + i + 16)), mask));
		float32x4_t l = vmulq_f32(vcvt_f32_f16(vget_low_f16(b)), g), h = vmulq_f32(vcvt_high_f32_f16(b), g);
		vst1q_u16((uint16_t *)(d + i), vreinterpretq_u16_f16(vaddq_f16(vmulq_f16(a, m), m)));
		vst1q_u16((uint16_t *)(d + i + 16), vreinterpretq_u16_f16(vcvt_high_f16_f32(vcvt_f16_f32(l), h)));
	}
	return 0;
}
u64 k_dot(u8 *d, const u8 *s, size_t n)
{
	int32x4_t a = vdupq_n_s32(0), b = a;
	const int8x16_t k = vld1q_s8((const int8_t *)s);
	(void)d;
	for (size_t i = 0; i + 32 <= n; i += 32) {
		a = vdotq_s32(a, vld1q_s8((const int8_t *)(s + i)), k);
		b = vdotq_laneq_s32(b, vld1q_s8((const int8_t *)(s + i + 16)), k, 1);
	}
	return (u32)vaddvq_s32(vaddq_s32(a, b));
}
/* 座標の計算: 絶対値の差、最大、四捨五入、逆数の近似を 1 回直す */
u64 k_round(u8 *d, const u8 *s, size_t n)
{
	const float32x4_t one = vdupq_n_f32(1.0f), k = vdupq_n_f32(0.37f);
	for (size_t i = 0; i + 16 <= n; i += 16) {
		float32x4_t v = vaddq_f32(vcvtq_n_f32_s32(vreinterpretq_s32_u8(vld1q_u8(s + i)), 24), k);
		float32x4_t w = vmaxnmq_f32(vabdq_f32(v, one), k), r = vdivq_f32(one, w);
		r = vmulq_f32(r, vrecpsq_f32(w, r));
		vst1q_s32((int32_t *)(d + i), vaddq_s32(vcvtaq_s32_f32(vmulq_f32(v, r)), vcvtq_s32_f32(vrndnq_f32(v))));
	}
	return 0;
}