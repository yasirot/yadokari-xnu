/*
 * SPDX-License-Identifier: MIT
 *
 * arm64 の浮動小数点の 1 要素の計算 (simd.c だけが使う)。値はビットのまま渡す。sz は 1 = 半精度、2 = 単精度、3 = 倍精度。
 *
 * x86 と違う所をここで合わせる: NaN の選び方 (signaling を先に、次に左から)、計算で出る NaN の符号 (arm は正)、FMIN / FMAX の NaN と
 * ±0、整数への変換の飽和。計算そのものは SSE と FMA3。半精度は倍精度で計算してから 1 回だけ丸める。
 * FPSR は IOC (無効)、DZC (0 で割った)、QC (飽和) だけを立て、IXC / UFC / OFC / IDC は立てない。FPCR の AHP は見ない。
 * 丸めの向きと FZ は、simd.c が入口で MXCSR に写す。
 */
#pragma once
#include "a64.h"
#include <immintrin.h>
#include <string.h>

#define FP_SIGN(sz) ((sz) == 3 ? 1ull << 63 : (sz) == 2 ? 1ull << 31 : 1ull << 15)
#define FP_INF(sz) ((sz) == 3 ? 0x7ff0000000000000ull : (sz) == 2 ? 0x7f800000ull : 0x7c00ull)
#define FP_QBIT(sz) ((sz) == 3 ? 1ull << 51 : (sz) == 2 ? 1ull << 22 : 1ull << 9)
#define FP_DEFNAN(sz) (FP_INF(sz) | FP_QBIT(sz))
#define FPSR_IOC 1u
#define FPSR_DZC 2u
#define FPSR_QC (1u << 27)
#define FPCR_DN (1u << 25)

enum { RND_N = 0, RND_P = 1, RND_M = 2, RND_Z = 3, RND_A = 4, RND_ODD = 5 };

static inline unsigned fp_mode(const struct a64_cpu *c)
{
	return c->fpcr >> 22 & 3;
}
static inline double as_d(uint64_t v)
{
	double d;
	memcpy(&d, &v, 8);
	return d;
}
static inline uint64_t of_d(double d)
{
	uint64_t v;
	memcpy(&v, &d, 8);
	return v;
}
static inline float as_f(uint64_t v)
{
	uint32_t u = (uint32_t)v;
	float f;
	memcpy(&f, &u, 4);
	return f;
}
static inline uint64_t of_f(float f)
{
	uint32_t u;
	memcpy(&u, &f, 4);
	return u;
}
static inline int fp_isnan(unsigned sz, uint64_t a)
{
	return (a & (FP_SIGN(sz) - 1)) > FP_INF(sz);
}
static inline int fp_issnan(unsigned sz, uint64_t a)
{
	return fp_isnan(sz, a) && !(a & FP_QBIT(sz));
}
static inline int fp_isinf(unsigned sz, uint64_t a)
{
	return (a & (FP_SIGN(sz) - 1)) == FP_INF(sz);
}
static inline int fp_iszero(unsigned sz, uint64_t a)
{
	return (a & (FP_SIGN(sz) - 1)) == 0;
}

/* NaN でない半精度 → 倍精度 (正確) */
static inline double h2d(uint64_t a)
{
	unsigned e = a >> 10 & 31, f = a & 0x3ff;
	uint64_t s = (a >> 15 & 1) << 63;
	if (e == 31)
		return as_d(s | FP_INF(3));
	if (e == 0) {
		double d = (double)f * 0x1p-24;
		return s ? -d : d;
	}
	return as_d(s | (uint64_t)(e - 15 + 1023) << 52 | (uint64_t)f << 42);
}
/* NaN でない倍精度 → frac ビットの仮数と bias の形へ、mode で丸める (半精度と、単精度の RND_ODD) */
static inline uint64_t d_round(double d, unsigned sz, unsigned mode)
{
	uint64_t v = of_d(d), sign = v >> 63 ? FP_SIGN(sz) : 0;
	int fb = sz == 1 ? 10 : 23, emax = sz == 1 ? 15 : 127;
	uint64_t f = v & 0xfffffffffffffull;
	int e = (int)(v >> 52 & 0x7ff);
	if (e == 0x7ff)
		return sign | FP_INF(sz);
	if (e == 0 && f == 0)
		return sign;
	if (e == 0) { /* 倍精度の非正規化数は、どちらの形でも最小の数よりずっと小さい */
		e = -1023;
		f = 1;
	} else {
		e -= 1023;
		f |= 1ull << 52;
	}
	int drop = 52 - fb, be = e + emax; /* be: 出来上がりの指数の欄 */
	if (be <= 0) {
		drop += 1 - be;
		be = 0;
		if (drop > 62)
			drop = 62;
	}
	uint64_t q = f >> drop, r = f & ((1ull << drop) - 1), half = 1ull << (drop - 1);
	switch (mode) {
	case RND_N: q += r > half || (r == half && (q & 1)); break;
	case RND_A: q += r >= half; break;
	case RND_P: q += r && !sign; break;
	case RND_M: q += r && sign; break;
	case RND_ODD: q |= r != 0; break;
	default: break;
	}
	uint64_t out = be ? ((uint64_t)be << fb) + (q - (1ull << fb)) : q; /* 繰り上がりは指数の欄へそのまま上がる */
	if (out >= FP_INF(sz)) {
		int toinf = mode == RND_N || mode == RND_A || (mode == RND_P && !sign) || (mode == RND_M && sign);
		out = toinf ? FP_INF(sz) : FP_INF(sz) - 1;
	}
	return sign | out;
}
static inline double fp_to_d(unsigned sz, uint64_t a)
{
	return sz == 3 ? as_d(a) : sz == 2 ? (double)as_f(a) : h2d(a);
}

static inline uint64_t fp_nan1(struct a64_cpu *c, unsigned sz, uint64_t a)
{
	if (fp_issnan(sz, a))
		c->fpsr |= FPSR_IOC;
	return c->fpcr & FPCR_DN ? FP_DEFNAN(sz) : a | FP_QBIT(sz);
}
/* NaN があれば 1 で、答えを *r に */
static inline int fp_nan2(struct a64_cpu *c, unsigned sz, uint64_t a, uint64_t b, uint64_t *r)
{
	int na = fp_isnan(sz, a), nb = fp_isnan(sz, b);
	if (!na && !nb)
		return 0;
	if (fp_issnan(sz, a))
		*r = fp_nan1(c, sz, a);
	else if (fp_issnan(sz, b))
		*r = fp_nan1(c, sz, b);
	else
		*r = fp_nan1(c, sz, na ? a : b);
	return 1;
}
static inline uint64_t fp_invalid(struct a64_cpu *c, unsigned sz)
{
	c->fpsr |= FPSR_IOC;
	return FP_DEFNAN(sz);
}
/* 計算の答え (NaN なら無効な計算だった) */
static inline uint64_t fp_res_d(struct a64_cpu *c, double d)
{
	return d != d ? fp_invalid(c, 3) : of_d(d);
}
static inline uint64_t fp_res_f(struct a64_cpu *c, float f)
{
	return f != f ? fp_invalid(c, 2) : of_f(f);
}
static inline uint64_t fp_res_h(struct a64_cpu *c, double d)
{
	return d != d ? fp_invalid(c, 1) : d_round(d, 1, fp_mode(c));
}

enum fp_op { FP_ADD, FP_SUB, FP_MUL, FP_DIV, FP_MAX, FP_MIN, FP_MAXNM, FP_MINNM, FP_MULX, FP_ABD, FP_RECPS, FP_RSQRTS };

static uint64_t fp_muladd(struct a64_cpu *c, unsigned sz, uint64_t add, uint64_t a, uint64_t b);

static uint64_t fp2(struct a64_cpu *c, enum fp_op op, unsigned sz, uint64_t a, uint64_t b)
{
	uint64_t r, sgn = FP_SIGN(sz);
	if (op == FP_RECPS || op == FP_RSQRTS) {
		a ^= sgn;
		if (fp_nan2(c, sz, a, b, &r))
			return r;
		double k = op == FP_RECPS ? 2.0 : 3.0;
		if ((fp_isinf(sz, a) && fp_iszero(sz, b)) || (fp_iszero(sz, a) && fp_isinf(sz, b)))
			return op == FP_RECPS ? (sz == 3 ? of_d(2.0) : sz == 2 ? of_f(2.0f) : 0x4000)
					      : (sz == 3 ? of_d(1.5) : sz == 2 ? of_f(1.5f) : 0x3e00);
		if (fp_isinf(sz, a) || fp_isinf(sz, b))
			return FP_INF(sz) | ((a ^ b) & sgn);
		uint64_t kk = sz == 3 ? of_d(k) : sz == 2 ? of_f((float)k) : d_round(k, 1, 0);
		r = fp_muladd(c, sz, kk, a, b);
		return op == FP_RECPS ? r : fp2(c, FP_MUL, sz, r, sz == 3 ? of_d(0.5) : sz == 2 ? of_f(0.5f) : 0x3800);
	}
	if (op == FP_MAXNM || op == FP_MINNM) {
		/* 片方だけが quiet の NaN なら、もう片方の数 */
		int qa = fp_isnan(sz, a) && !fp_issnan(sz, a), qb = fp_isnan(sz, b) && !fp_issnan(sz, b);
		uint64_t lose = FP_INF(sz) | (op == FP_MAXNM ? sgn : 0);
		if (qa && !qb && !fp_isnan(sz, b))
			a = lose;
		else if (qb && !qa && !fp_isnan(sz, a))
			b = lose;
		op = op == FP_MAXNM ? FP_MAX : FP_MIN;
	}
	if (fp_nan2(c, sz, a, b, &r))
		return op == FP_ABD ? r & ~sgn : r;
	if (op == FP_MAX || op == FP_MIN) {
		if (sz >= 2 && (c->fpcr & 1u << 24)) { /* FZ: 非正規化数は 0 と見る。答えも 0 (計算ではないので MXCSR は効かない) */
			if (!(a & FP_INF(sz)))
				a &= sgn;
			if (!(b & FP_INF(sz)))
				b &= sgn;
		}
		double x = fp_to_d(sz, a), y = fp_to_d(sz, b);
		if (x == y)
			return op == FP_MAX ? a & b : a | b; /* ±0 の組。ほかは同じビット */
		return (op == FP_MAX) == (x > y) ? a : b;
	}
	if (op == FP_MULX) {
		if ((fp_isinf(sz, a) && fp_iszero(sz, b)) || (fp_iszero(sz, a) && fp_isinf(sz, b)))
			return ((a ^ b) & sgn) | (sz == 3 ? of_d(2.0) : sz == 2 ? of_f(2.0f) : 0x4000);
		op = FP_MUL;
	}
	if (op == FP_DIV && fp_iszero(sz, b) && !fp_iszero(sz, a) && !fp_isinf(sz, a))
		c->fpsr |= FPSR_DZC;
	if (sz == 2) {
		float x = as_f(a), y = as_f(b), z;
		switch (op) {
		case FP_ADD: z = x + y; break;
		case FP_SUB: case FP_ABD: z = x - y; break;
		case FP_MUL: z = x * y; break;
		default: z = x / y; break;
		}
		r = fp_res_f(c, z);
	} else {
		double x = fp_to_d(sz, a), y = fp_to_d(sz, b), z;
		switch (op) {
		case FP_ADD: z = x + y; break;
		case FP_SUB: case FP_ABD: z = x - y; break;
		case FP_MUL: z = x * y; break;
		default: z = x / y; break;
		}
		r = sz == 3 ? fp_res_d(c, z) : fp_res_h(c, z);
	}
	return op == FP_ABD ? r & ~sgn : r;
}

/* add + a * b (丸めは 1 回) */
static uint64_t fp_muladd(struct a64_cpu *c, unsigned sz, uint64_t add, uint64_t a, uint64_t b)
{
	int bad = (fp_isinf(sz, a) && fp_iszero(sz, b)) || (fp_iszero(sz, a) && fp_isinf(sz, b));
	uint64_t r;
	if (fp_isnan(sz, add) || fp_isnan(sz, a) || fp_isnan(sz, b)) {
		if (fp_issnan(sz, add))
			return fp_nan1(c, sz, add);
		if (fp_issnan(sz, a) || fp_issnan(sz, b)) {
			(void)fp_nan2(c, sz, fp_issnan(sz, a) ? a : b, 0, &r);
			return r;
		}
		if (fp_isnan(sz, add))
			return bad ? fp_invalid(c, sz) : fp_nan1(c, sz, add);
		(void)fp_nan2(c, sz, a, b, &r);
		return r;
	}
	if (bad)
		return fp_invalid(c, sz);
	if (sz == 3)
		return fp_res_d(c, _mm_cvtsd_f64(_mm_fmadd_sd(_mm_set_sd(as_d(a)), _mm_set_sd(as_d(b)), _mm_set_sd(as_d(add)))));
	if (sz == 2)
		return fp_res_f(c, _mm_cvtss_f32(_mm_fmadd_ss(_mm_set_ss(as_f(a)), _mm_set_ss(as_f(b)), _mm_set_ss(as_f(add)))));
	/*
	 * 半精度: 積 (22 ビット) は倍精度で正確。和がちょうど半分になって迷うのは、積の頭が答えの 12 ビット目より上の時だけで、その時は和も
	 * 53 ビットに収まる。ほかの向きの丸めでは、和も同じ向きに丸まる (MXCSR) ので、2 回丸めても答えは同じ
	 */
	return fp_res_h(c, h2d(a) * h2d(b) + h2d(add));
}

static uint64_t fp_sqrt(struct a64_cpu *c, unsigned sz, uint64_t a)
{
	if (fp_isnan(sz, a))
		return fp_nan1(c, sz, a);
	if (fp_iszero(sz, a))
		return a;
	if (a & FP_SIGN(sz))
		return fp_invalid(c, sz);
	if (sz == 2)
		return of_f(_mm_cvtss_f32(_mm_sqrt_ss(_mm_set_ss(as_f(a)))));
	double d = _mm_cvtsd_f64(_mm_sqrt_sd(_mm_setzero_pd(), _mm_set_sd(fp_to_d(sz, a))));
	return sz == 3 ? of_d(d) : fp_res_h(c, d);
}

/* NZCV の形 */
static uint32_t fp_cmp(struct a64_cpu *c, unsigned sz, uint64_t a, uint64_t b, int signal)
{
	if (fp_isnan(sz, a) || fp_isnan(sz, b)) {
		if (signal || fp_issnan(sz, a) || fp_issnan(sz, b))
			c->fpsr |= FPSR_IOC;
		return A64_C | A64_V;
	}
	double x = fp_to_d(sz, a), y = fp_to_d(sz, b);
	return x == y ? A64_Z | A64_C : x < y ? A64_N : A64_C;
}

static double d_rint(double d, unsigned mode)
{
	__m128d v = _mm_set_sd(d);
	switch (mode) {
	case RND_N: v = _mm_round_sd(v, v, _MM_FROUND_TO_NEAREST_INT | _MM_FROUND_NO_EXC); break;
	case RND_P: v = _mm_round_sd(v, v, _MM_FROUND_TO_POS_INF | _MM_FROUND_NO_EXC); break;
	case RND_M: v = _mm_round_sd(v, v, _MM_FROUND_TO_NEG_INF | _MM_FROUND_NO_EXC); break;
	default: v = _mm_round_sd(v, v, _MM_FROUND_TO_ZERO | _MM_FROUND_NO_EXC); break;
	}
	double r = _mm_cvtsd_f64(v);
	if (mode == RND_A && (d - r >= 0.5 || d - r <= -0.5))
		r += d < 0 ? -1.0 : 1.0;
	return r;
}
/* FRINT*。limit が 32 / 64 なら FRINT32 / FRINT64 (範囲の外は最小値) */
static uint64_t fp_rint(struct a64_cpu *c, unsigned sz, uint64_t a, unsigned mode, unsigned limit)
{
	if (limit && (fp_isnan(sz, a) || fp_isinf(sz, a))) {
		c->fpsr |= FPSR_IOC;
		return sz == 3 ? of_d(limit == 32 ? -0x1p31 : -0x1p63) : of_f(limit == 32 ? -0x1p31f : -0x1p63f);
	}
	if (fp_isnan(sz, a))
		return fp_nan1(c, sz, a);
	double r = d_rint(fp_to_d(sz, a), mode), m = limit == 32 ? 0x1p31 : 0x1p63;
	if (limit && (r >= m || r < -m)) {
		c->fpsr |= FPSR_IOC;
		r = -m;
	}
	uint64_t v = sz == 3 ? of_d(r) : sz == 2 ? of_f((float)r) : d_round(r, 1, 0);
	return v | (a & FP_SIGN(sz)); /* -0.3 → -0 */
}
static uint64_t fp_to_int(struct a64_cpu *c, unsigned sz, uint64_t a, unsigned mode, int uns, unsigned bits, unsigned fbits)
{
	if (fp_isnan(sz, a)) {
		c->fpsr |= FPSR_IOC;
		return 0;
	}
	double d = fp_to_d(sz, a) * as_d((uint64_t)(1023 + fbits) << 52), r = d_rint(d, mode);
	double hi = as_d((uint64_t)(1023 + bits - !uns) << 52), lo = uns ? 0 : -hi;
	uint64_t m = bits == 64 ? ~0ull : (1ull << bits) - 1;
	if (r >= hi) {
		c->fpsr |= FPSR_IOC;
		return uns ? m : m >> 1;
	}
	if (r < lo) {
		c->fpsr |= FPSR_IOC;
		return uns ? 0 : (m >> 1) + 1;
	}
	return (uns ? (r >= 0x1p63 ? (uint64_t)(int64_t)(r - 0x1p63) + (1ull << 63) : (uint64_t)(int64_t)r) : (uint64_t)(int64_t)r) & m;
}
/* v は下 bits ビットの整数 */
static uint64_t fp_from_int(struct a64_cpu *c, unsigned sz, uint64_t v, int uns, unsigned bits, unsigned fbits)
{
	int neg = 0;
	if (bits < 64)
		v = uns ? v & ((1ull << bits) - 1) : (uint64_t)((int64_t)(v << (64 - bits)) >> (64 - bits));
	if (!uns && (int64_t)v < 0) {
		neg = 1;
		v = 0 - v;
	}
	double k = as_d((uint64_t)(1023 - (int)fbits) << 52);
	if (sz == 3 || sz == 2) {
		/* 63 ビットに縮める (落ちたビットは一番下に残すので、丸めは変わらない) */
		int big = v >> 63;
		int64_t t = big ? (int64_t)(v >> 1 | (v & 1)) : (int64_t)v;
		if (neg)
			t = -t;
		if (sz == 3) {
			double d = _mm_cvtsd_f64(_mm_cvtsi64_sd(_mm_setzero_pd(), t));
			return of_d(d * (big ? 2.0 : 1.0) * k);
		}
		float f = _mm_cvtss_f32(_mm_cvtsi64_ss(_mm_setzero_ps(), t));
		return of_f(f * (big ? 2.0f : 1.0f) * (float)k);
	}
	if (v >> 53)
		v = (v >> 11 | ((v & 0x7ff) != 0)) << 11;
	double d = _mm_cvtsd_f64(_mm_cvtsi64_sd(_mm_setzero_pd(), (int64_t)(v >> 1))) * 2 + (double)(int)(v & 1);
	return d_round((neg ? -d : d) * k, 1, fp_mode(c));
}
/* 精度の変換。odd は FCVTXN (奇数への丸め) */
static uint64_t fp_cvt(struct a64_cpu *c, unsigned to, unsigned from, uint64_t a, int odd)
{
	static const unsigned char fb[4] = {0, 10, 23, 52};
	if (fp_isnan(from, a)) {
		if (fp_issnan(from, a))
			c->fpsr |= FPSR_IOC;
		if (c->fpcr & FPCR_DN)
			return FP_DEFNAN(to);
		uint64_t f = a & (FP_QBIT(from) - 1);
		f = to > from ? f << (fb[to & 3] - fb[from & 3]) : f >> (fb[from & 3] - fb[to & 3]);
		return (a & FP_SIGN(from) ? FP_SIGN(to) : 0) | FP_DEFNAN(to) | f;
	}
	if (to == 3)
		return of_d(fp_to_d(from, a));
	if (to == 1)
		return d_round(fp_to_d(from, a), 1, fp_mode(c));
	if (odd)
		return d_round(as_d(a), 2, RND_ODD);
	return from == 3 ? of_f(_mm_cvtss_f32(_mm_cvtsd_ss(_mm_setzero_ps(), _mm_set_sd(as_d(a))))) : of_f((float)h2d(a));
}

/* FRECPE、FRSQRTE、URECPE、URSQRTE の表 (手引きの RecipEstimate と RecipSqrtEstimate) */
static unsigned recip_est(unsigned a)
{
	a = a * 2 + 1;
	return ((1u << 19) / a + 1) / 2;
}
static unsigned rsqrt_est(unsigned a)
{
	a = a < 256 ? a * 2 + 1 : ((a >> 1 << 1) + 1) * 2;
	unsigned b = 512;
	while (a * (b + 1) * (b + 1) < (1u << 28))
		b++;
	return (b + 1) / 2;
}
static uint64_t fp_estimate(struct a64_cpu *c, unsigned sz, uint64_t a, int rsqrt)
{
	int fb = sz == 3 ? 52 : sz == 2 ? 23 : 10, bias = sz == 3 ? 1023 : sz == 2 ? 127 : 15;
	uint64_t sign = a & FP_SIGN(sz), abs = a & (FP_SIGN(sz) - 1), f = (a & ((1ull << fb) - 1)) << (52 - fb);
	int e = (int)(abs >> fb);
	if (fp_isnan(sz, a))
		return fp_nan1(c, sz, a);
	if (abs == 0) {
		c->fpsr |= FPSR_DZC;
		return sign | FP_INF(sz);
	}
	if (rsqrt && sign)
		return fp_invalid(c, sz);
	if (abs == FP_INF(sz))
		return sign;
	const uint64_t top = 1ull << 51, fm = (1ull << 52) - 1;
	if (rsqrt) {
		if (e == 0) {
			while (!(f & top)) {
				f = f << 1 & fm;
				e--;
			}
			f = f << 1 & fm;
		}
		unsigned s = e & 1 ? 128 + (unsigned)(f >> 45) : 256 + (unsigned)(f >> 44);
		int re = (3 * bias - 1 - e) / 2;
		return (uint64_t)re << fb | (uint64_t)(rsqrt_est(s) & 255) << (fb - 8);
	}
	if (e == 0 && (f >> 50) == 0) { /* 逆数が表せない大きさ */
		unsigned m = fp_mode(c);
		int inf = m == RND_N || (m == RND_P && !sign) || (m == RND_M && sign);
		return sign | (inf ? FP_INF(sz) : FP_INF(sz) - 1);
	}
	if (e == 0) {
		if (f & top) {
			f = f << 1 & fm;
		} else {
			e = -1;
			f = f << 2 & fm;
		}
	}
	int re = 2 * bias - 1 - e;
	uint64_t q = (uint64_t)(recip_est(256 + (unsigned)(f >> 44)) & 255) << 44;
	if (re == 0)
		q = top | q >> 1;
	else if (re == -1) {
		q = top >> 1 | q >> 2;
		re = 0;
	}
	return sign | (uint64_t)re << fb | q >> (52 - fb);
}
