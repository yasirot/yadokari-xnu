/*
 * SPDX-License-Identifier: MIT
 *
 * arm64 のインタプリタ: 浮動小数点、NEON、暗号の命令 (a64.h、interp.c)。1 要素ずつ計算する。速さは狙わない。
 * 入っているのは Apple M1 にある範囲 (半精度、SDOT、FCMA、FMLAL、RDM、AES、SHA1、SHA256、SHA512、SHA3)。
 * BFloat16、I8MM、SVE、SME は無い (A64_UNDEF)。
 */
#include "a64.h"
#include "fp.h"

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
typedef int32_t i32;
typedef int64_t i64;
typedef unsigned __int128 u128;
typedef __int128 i128;
typedef union a64_v V;
typedef struct a64_cpu C;

#define BITS(v, hi, lo) (((v) >> (lo)) & ((1u << ((hi) - (lo) + 1)) - 1))
#define BIT(v, n) (((v) >> (n)) & 1u)
#define UNDEF return A64_UNDEF

static inline u64 ge(const V *v, unsigned sz, unsigned i)
{
	switch (sz) {
	case 0: return v->b[i];
	case 1: return v->h[i];
	case 2: return v->s[i];
	default: return v->d[i];
	}
}
static inline void se(V *v, unsigned sz, unsigned i, u64 x)
{
	switch (sz) {
	case 0: v->b[i] = (u8)x; break;
	case 1: v->h[i] = (u16)x; break;
	case 2: v->s[i] = (u32)x; break;
	default: v->d[i] = x; break;
	}
}
static inline u64 ones(unsigned n)
{
	return n >= 64 ? ~0ull : (1ull << n) - 1;
}
static inline i64 sx(u64 v, unsigned bits)
{
	return (i64)(v << (64 - bits)) >> (64 - bits);
}
/* 要素を符号あり / なしで広げる */
static inline i128 ex(u64 v, unsigned sz, int uns)
{
	return uns ? (i128)(v & ones(8u << sz)) : (i128)sx(v, 8u << sz);
}
static u64 sat(C *c, i128 v, unsigned sz, int uns)
{
	unsigned bits = 8u << sz;
	i128 hi = uns ? ((i128)1 << bits) - 1 : ((i128)1 << (bits - 1)) - 1, lo = uns ? 0 : -((i128)1 << (bits - 1));
	if (v > hi) {
		c->fpsr |= FPSR_QC;
		v = hi;
	} else if (v < lo) {
		c->fpsr |= FPSR_QC;
		v = lo;
	}
	return (u64)v & ones(bits);
}
static inline u64 rx(const C *c, unsigned n)
{
	return n == 31 ? 0 : c->x[n];
}
static inline void wx(C *c, unsigned n, u64 v)
{
	if (n != 31)
		c->x[n] = v;
}
/* 8 ビットの即値を浮動小数点の定数に */
static u64 fp_imm8(unsigned sz, unsigned v)
{
	u64 s = v >> 7 & 1, b6 = v >> 6 & 1, lo = v & 0x3f;
	if (sz == 3)
		return s << 63 | (u64)(b6 ? 0xff : 0x100) << 54 | lo << 48;
	if (sz == 2)
		return s << 31 | (u64)(b6 ? 0x1f : 0x20) << 25 | lo << 19;
	return s << 15 | (u64)(b6 ? 3 : 4) << 12 | lo << 6;
}

/* --- スカラーの浮動小数点 --- */
static enum a64_stop fp_scalar(C *c, u32 i)
{
	static const unsigned char szof[4] = {2, 3, 0, 1};
	unsigned rd = BITS(i, 4, 0), rn = BITS(i, 9, 5), rm = BITS(i, 20, 16), type = BITS(i, 23, 22), sz = szof[type];
	int sf = BIT(i, 31);
	u64 a = sz ? ge(&c->v[rn], sz, 0) : 0, b = sz ? ge(&c->v[rm], sz, 0) : 0, r;
	V out = {{0}};
	if (BIT(i, 24)) { /* FMADD、FMSUB、FNMADD、FNMSUB */
		if (sf || !sz)
			UNDEF;
		u64 add = ge(&c->v[BITS(i, 14, 10)], sz, 0), sg = FP_SIGN(sz);
		int o1 = BIT(i, 21), o0 = BIT(i, 15);
		r = fp_muladd(c, sz, o1 ? add ^ sg : add, o0 != o1 ? a ^ sg : a, b);
		se(&out, sz, 0, r);
		c->v[rd] = out;
		return A64_OK;
	}
	if (!BIT(i, 21)) { /* 固定小数点との変換 */
		unsigned rmode = BITS(i, 20, 19), op = BITS(i, 18, 16), fb = 64 - BITS(i, 15, 10);
		if (!sz || (!sf && fb > 32))
			UNDEF;
		if (rmode == 3 && op <= 1) {
			wx(c, rd, fp_to_int(c, sz, a, RND_Z, (int)op, sf ? 64 : 32, fb));
			return A64_OK;
		}
		if (rmode == 0 && (op == 2 || op == 3)) {
			se(&out, sz, 0, fp_from_int(c, sz, rx(c, rn), op == 3, sf ? 64 : 32, fb));
			c->v[rd] = out;
			return A64_OK;
		}
		UNDEF;
	}
	if (BITS(i, 15, 10) == 0) { /* 整数のレジスタとの行き来 */
		unsigned rmode = BITS(i, 20, 19), op = BITS(i, 18, 16), bits = sf ? 64 : 32;
		if (op >= 6) {
			if (type == 2 && sf && rmode == 1) { /* FMOV Xd, Vn.D[1] と逆 */
				if (op == 6)
					wx(c, rd, c->v[rn].d[1]);
				else
					c->v[rd].d[1] = rx(c, rn);
				return A64_OK;
			}
			if (type == 1 && !sf && rmode == 3 && op == 6) { /* FJCVTZS */
				double d = as_d(a), t;
				u32 v = 0;
				int exact = 0, in = 0;
				if (d - d == 0) {
					t = d_rint(d, RND_Z);
					in = t >= -0x1p31 && t < 0x1p31;
					exact = t == d && in && a != 1ull << 63;
					int e = (int)(a >> 52 & 0x7ff) - 1075; /* 仮数 × 2^e の下 32 ビット */
					u64 m = (a & ones(52)) | 1ull << 52, q = e >= 32 ? 0 : e >= 0 ? m << e : e > -64 ? m >> -e : 0;
					v = (u32)(a >> 63 ? 0 - q : q);
				}
				if (!in)
					c->fpsr |= FPSR_IOC;
				wx(c, rd, v);
				c->nzcv = exact ? A64_Z : 0;
				return A64_OK;
			}
			if (rmode || !sz || (type == 0 && sf) || (type == 1 && !sf))
				UNDEF;
			if (op == 6) {
				wx(c, rd, a);
			} else {
				se(&out, sz, 0, rx(c, rn));
				c->v[rd] = out;
			}
			return A64_OK;
		}
		if (!sz)
			UNDEF;
		if (op == 2 || op == 3) {
			if (rmode)
				UNDEF;
			se(&out, sz, 0, fp_from_int(c, sz, rx(c, rn), op == 3, bits, 0));
			c->v[rd] = out;
			return A64_OK;
		}
		if (op >= 4 && rmode)
			UNDEF;
		wx(c, rd, fp_to_int(c, sz, a, op >= 4 ? RND_A : rmode, op & 1, bits, 0));
		return A64_OK;
	}
	if (sf || !sz)
		UNDEF;
	if (BITS(i, 14, 10) == 0x10) { /* 1 つの入力 */
		unsigned op = BITS(i, 20, 15), to = sz;
		switch (op) {
		case 0: r = a; break;
		case 1: r = a & ~FP_SIGN(sz); break;
		case 2: r = a ^ FP_SIGN(sz); break;
		case 3: r = fp_sqrt(c, sz, a); break;
		case 4: case 5: case 7:
			to = szof[op & 3];
			if (to == sz)
				UNDEF;
			r = fp_cvt(c, to, sz, a, 0);
			break;
		case 8: case 9: case 10: case 11: r = fp_rint(c, sz, a, op & 3, 0); break;
		case 12: r = fp_rint(c, sz, a, RND_A, 0); break;
		case 14: case 15: r = fp_rint(c, sz, a, fp_mode(c), 0); break;
		case 16: case 17: case 18: case 19:
			if (sz == 1)
				UNDEF;
			r = fp_rint(c, sz, a, op & 1 ? fp_mode(c) : RND_Z, op & 2 ? 64 : 32);
			break;
		default: UNDEF;
		}
		se(&out, to, 0, r);
		c->v[rd] = out;
		return A64_OK;
	}
	if (BITS(i, 13, 10) == 8) { /* FCMP、FCMPE */
		if (BITS(i, 15, 14) || BITS(i, 2, 0) || (BIT(i, 3) && rm))
			UNDEF;
		c->nzcv = fp_cmp(c, sz, a, BIT(i, 3) ? 0 : b, BIT(i, 4));
		return A64_OK;
	}
	if (BITS(i, 12, 10) == 4) { /* FMOV (即値) */
		if (rn)
			UNDEF;
		se(&out, sz, 0, fp_imm8(sz, BITS(i, 20, 13)));
		c->v[rd] = out;
		return A64_OK;
	}
	switch (BITS(i, 11, 10)) {
	case 1: /* FCCMP、FCCMPE */
		if (a64_cond(c, BITS(i, 15, 12)))
			c->nzcv = fp_cmp(c, sz, a, b, BIT(i, 4));
		else
			c->nzcv = BITS(i, 3, 0) << 28;
		return A64_OK;
	case 2: { /* 2 つの入力 */
		static const unsigned char ops[8] = {FP_MUL, FP_DIV, FP_ADD, FP_SUB, FP_MAX, FP_MIN, FP_MAXNM, FP_MINNM};
		unsigned op = BITS(i, 15, 12);
		if (op > 8)
			UNDEF;
		r = fp2(c, op == 8 ? FP_MUL : ops[op], sz, a, b);
		se(&out, sz, 0, op == 8 ? r ^ FP_SIGN(sz) : r);
		c->v[rd] = out;
		return A64_OK;
	}
	case 3: /* FCSEL */
		se(&out, sz, 0, a64_cond(c, BITS(i, 15, 12)) ? a : b);
		c->v[rd] = out;
		return A64_OK;
	}
	UNDEF;
}

/* --- 同じ形の 3 つ --- */
/* レジスタの数だけのシフト。v は広げた値 */
static u64 shift_by(C *c, i128 v, int sh, unsigned sz, int uns, int round, int satur)
{
	int bits = 8 << sz;
	i128 r;
	if (sh >= 0) {
		if (sh >= bits) {
			if (!satur || v == 0)
				return 0;
			return sat(c, v > 0 ? (i128)1 << 100 : -((i128)1 << 100), sz, uns);
		}
		r = (i128)((u128)v << sh);
	} else {
		int n = -sh;
		if (n > bits + 1)
			r = round ? 0 : v < 0 ? -1 : 0;
		else
			r = (round ? v + ((i128)1 << (n - 1)) : v) >> n;
	}
	return satur ? sat(c, r, sz, uns) : (u64)r & ones((unsigned)bits);
}
static u64 pmul(u64 a, u64 b, unsigned bits, u64 *hi)
{
	u128 r = 0;
	for (unsigned k = 0; k < bits; k++)
		if (b >> k & 1)
			r ^= (u128)a << k;
	if (hi)
		*hi = (u64)(r >> 64);
	return (u64)r;
}
static i128 dmulh(i128 a, i128 b, unsigned sz, int round, i128 acc)
{
	unsigned bits = 8u << sz;
	return (acc * ((i128)1 << bits) + 2 * a * b + (round ? (i128)1 << (bits - 1) : 0)) >> bits;
}

static int fp_three(C *c, unsigned op, int u, int a, unsigned sz, u64 x, u64 y, u64 d, u64 *r)
{
	u64 sg = FP_SIGN(sz), m = ones(8u << sz);
	switch (op) {
	case 0x18: *r = fp2(c, a ? FP_MINNM : FP_MAXNM, sz, x, y); return 1;
	case 0x19:
		if (u)
			return 0;
		*r = fp_muladd(c, sz, d, a ? x ^ sg : x, y);
		return 1;
	case 0x1a: *r = fp2(c, u && a ? FP_ABD : a ? FP_SUB : FP_ADD, sz, x, y); return 1;
	case 0x1b:
		if (a)
			return 0;
		*r = fp2(c, u ? FP_MUL : FP_MULX, sz, x, y);
		return 1;
	case 0x1c: {
		if (!u && a)
			return 0;
		u32 f = fp_cmp(c, sz, x, y, u);
		*r = (!u ? f == (A64_Z | A64_C) : a ? f == A64_C : f == A64_C || f == (A64_Z | A64_C)) ? m : 0;
		return 1;
	}
	case 0x1d: {
		if (!u)
			return 0;
		u32 f = fp_cmp(c, sz, x & ~sg, y & ~sg, 1);
		*r = (a ? f == A64_C : f == A64_C || f == (A64_Z | A64_C)) ? m : 0;
		return 1;
	}
	case 0x1e: *r = fp2(c, a ? FP_MIN : FP_MAX, sz, x, y); return 1;
	case 0x1f:
		if (u && a)
			return 0;
		*r = fp2(c, u ? FP_DIV : a ? FP_RSQRTS : FP_RECPS, sz, x, y);
		return 1;
	}
	return 0;
}
/* FMLAL、FMLSL: 半精度の積を単精度に足す (丸めは 1 回) */
static u64 fmlal(C *c, u64 d, u64 x, u64 y, int neg)
{
	if (neg)
		x ^= 0x8000;
	return fp_muladd(c, 2, d, fp_cvt(c, 2, 1, x, 0), fp_cvt(c, 2, 1, y, 0));
}
static enum a64_stop three_same_fp(C *c, u32 i, unsigned op, unsigned sz, int a, int sc)
{
	unsigned rd = BITS(i, 4, 0), q = BIT(i, 30), n = sc ? 1 : (q ? 16u : 8u) >> sz;
	int u = BIT(i, 29);
	const V x = c->v[BITS(i, 9, 5)], y = c->v[BITS(i, 20, 16)], d = c->v[rd];
	V r = {{0}};
	if (!sc && !q && sz == 3)
		UNDEF;
	int pair = u && (op == 0x18 || op == 0x1e || (op == 0x1a && !a));
	if (sc && (pair || op == 0x18 || op == 0x19 || op == 0x1e || (op == 0x1a && !(u && a)) || (op == 0x1b && u) || (op == 0x1f && u)))
		UNDEF;
	for (unsigned k = 0; k < n; k++) {
		u64 p, s, v;
		if (pair) {
			const V *src = k < n / 2 ? &x : &y;
			unsigned b = k < n / 2 ? k : k - n / 2;
			p = ge(src, sz, 2 * b);
			s = ge(src, sz, 2 * b + 1);
		} else {
			p = ge(&x, sz, k);
			s = ge(&y, sz, k);
		}
		if (!fp_three(c, op, u, a, sz, p, s, ge(&d, sz, k), &v))
			UNDEF;
		se(&r, sz, k, v);
	}
	c->v[rd] = r;
	return A64_OK;
}
static enum a64_stop three_same(C *c, u32 i, int sc)
{
	unsigned rd = BITS(i, 4, 0), op = BITS(i, 15, 11), sz = BITS(i, 23, 22), q = BIT(i, 30);
	int u = BIT(i, 29);
	const V x = c->v[BITS(i, 9, 5)], y = c->v[BITS(i, 20, 16)], d = c->v[rd];
	V r = {{0}};
	if (op >= 0x18) {
		if (!sc && !(sz & 1) && ((op == 0x1d && !u) || (op == 0x19 && u))) { /* FMLAL、FMLSL (2 は上の半分) */
			unsigned n = q ? 4 : 2, off = u ? n : 0;
			for (unsigned k = 0; k < n; k++)
				r.s[k] = (u32)fmlal(c, d.s[k], x.h[off + k], y.h[off + k], (int)(sz >> 1));
			c->v[rd] = r;
			return A64_OK;
		}
		return three_same_fp(c, i, op, (sz & 1) + 2, (int)(sz >> 1), sc);
	}
	if (op == 3) { /* 論理 */
		if (sc)
			UNDEF;
		for (unsigned k = 0; k < (q ? 2u : 1u); k++) {
			u64 n = x.d[k], m = y.d[k], o = d.d[k];
			switch (sz | (unsigned)u << 2) {
			case 0: r.d[k] = n & m; break;
			case 1: r.d[k] = n & ~m; break;
			case 2: r.d[k] = n | m; break;
			case 3: r.d[k] = n | ~m; break;
			case 4: r.d[k] = n ^ m; break;
			case 5: r.d[k] = (n & o) | (m & ~o); break; /* BSL */
			case 6: r.d[k] = (n & m) | (o & ~m); break; /* BIT */
			default: r.d[k] = (o & m) | (n & ~m); break; /* BIF */
			}
		}
		c->v[rd] = r;
		return A64_OK;
	}
	unsigned bits = 8u << sz, n = sc ? 1 : (q ? 16u : 8u) >> sz;
	u64 m = ones(bits);
	if (sc) {
		int any = op == 1 || op == 5 || op == 9 || op == 0xb; /* どの大きさでも */
		int d64 = op == 6 || op == 7 || op == 8 || op == 0xa || op == 0x10 || op == 0x11;
		if (!(any || (d64 && sz == 3) || (op == 0x16 && (sz == 1 || sz == 2))))
			UNDEF;
	} else {
		if (sz == 3 && !q)
			UNDEF;
		if (sz == 3 && (op == 0 || op == 2 || op == 4 || (op >= 0xc && op <= 0xf) || (op >= 0x12 && op <= 0x16 && op != 0x17)))
			UNDEF;
		if ((op == 0x13 && u && sz) || (op == 0x16 && (sz == 0 || sz == 3)) || (op == 0x17 && u))
			UNDEF;
	}
	for (unsigned k = 0; k < n; k++) {
		u64 xa = ge(&x, sz, k), ya = ge(&y, sz, k), da = ge(&d, sz, k), v;
		i128 a = ex(xa, sz, u), b = ex(ya, sz, u);
		if (op == 0x14 || op == 0x15 || op == 0x17) { /* 隣どうし */
			const V *s = k < n / 2 ? &x : &y;
			unsigned e = k < n / 2 ? k : k - n / 2;
			xa = ge(s, sz, 2 * e);
			ya = ge(s, sz, 2 * e + 1);
			a = ex(xa, sz, u);
			b = ex(ya, sz, u);
		}
		switch (op) {
		case 0x00: v = (u64)((a + b) >> 1); break;
		case 0x01: v = sat(c, a + b, sz, u); break;
		case 0x02: v = (u64)((a + b + 1) >> 1); break;
		case 0x04: v = (u64)((a - b) >> 1); break;
		case 0x05: v = sat(c, a - b, sz, u); break;
		case 0x06: v = a > b ? m : 0; break;
		case 0x07: v = a >= b ? m : 0; break;
		case 0x08: v = shift_by(c, a, (int8_t)ya, sz, u, 0, 0); break;
		case 0x09: v = shift_by(c, a, (int8_t)ya, sz, u, 0, 1); break;
		case 0x0a: v = shift_by(c, a, (int8_t)ya, sz, u, 1, 0); break;
		case 0x0b: v = shift_by(c, a, (int8_t)ya, sz, u, 1, 1); break;
		case 0x0c: case 0x14: v = a > b ? xa : ya; break;
		case 0x0d: case 0x15: v = a < b ? xa : ya; break;
		case 0x0e: v = (u64)(a > b ? a - b : b - a); break;
		case 0x0f: v = da + (u64)(a > b ? a - b : b - a); break;
		case 0x10: v = u ? xa - ya : xa + ya; break;
		case 0x11: v = (u ? xa == ya : (xa & ya) != 0) ? m : 0; break;
		case 0x12: v = u ? da - xa * ya : da + xa * ya; break;
		case 0x13: v = u ? pmul(xa, ya, 8, NULL) : xa * ya; break;
		case 0x16: v = sat(c, dmulh(sx(xa, bits), sx(ya, bits), sz, u, 0), sz, 0); break;
		default: v = xa + ya; break; /* 0x17 ADDP */
		}
		se(&r, sz, k, v);
	}
	c->v[rd] = r;
	return A64_OK;
}

/* SQRDMLAH、SDOT、FCMLA、FCADD */
static void fcmla(C *c, V *r, const V *d, const V *x, const V *y, unsigned sz, unsigned n, unsigned rot, int elem, unsigned idx)
{
	u64 sg = FP_SIGN(sz);
	for (unsigned k = 0; k < n / 2; k++) {
		unsigned m = elem ? idx : k;
		u64 xr = ge(x, sz, 2 * k), xi = ge(x, sz, 2 * k + 1), yr = ge(y, sz, 2 * m), yi = ge(y, sz, 2 * m + 1), e1, e2, e3, e4;
		switch (rot) {
		case 0: e1 = yr; e2 = xr; e3 = yi; e4 = xr; break;
		case 1: e1 = yi ^ sg; e2 = xi; e3 = yr; e4 = xi; break;
		case 2: e1 = yr ^ sg; e2 = xr; e3 = yi ^ sg; e4 = xr; break;
		default: e1 = yi; e2 = xi; e3 = yr ^ sg; e4 = xi; break;
		}
		se(r, sz, 2 * k, fp_muladd(c, sz, ge(d, sz, 2 * k), e2, e1));
		se(r, sz, 2 * k + 1, fp_muladd(c, sz, ge(d, sz, 2 * k + 1), e4, e3));
	}
}
static u32 dot4(const V *x, const V *y, unsigned k, unsigned m, int u)
{
	i64 t = 0;
	for (unsigned b = 0; b < 4; b++)
		t += u ? (i64)x->b[4 * k + b] * y->b[4 * m + b] : (i64)(int8_t)x->b[4 * k + b] * (int8_t)y->b[4 * m + b];
	return (u32)t;
}
static enum a64_stop three_extra(C *c, u32 i, int sc)
{
	unsigned rd = BITS(i, 4, 0), op = BITS(i, 14, 11), sz = BITS(i, 23, 22), q = BIT(i, 30), n = sc ? 1 : (q ? 16u : 8u) >> sz;
	int u = BIT(i, 29);
	const V x = c->v[BITS(i, 9, 5)], y = c->v[BITS(i, 20, 16)], d = c->v[rd];
	V r = {{0}};
	if (op <= 1 && u) {
		if (sz == 0 || sz == 3)
			UNDEF;
		for (unsigned k = 0; k < n; k++) {
			i128 a = ex(ge(&x, sz, k), sz, 0), b = ex(ge(&y, sz, k), sz, 0);
			se(&r, sz, k, sat(c, dmulh(op ? -a : a, b, sz, 1, ex(ge(&d, sz, k), sz, 0)), sz, 0));
		}
	} else if (op == 2 && !sc && sz == 2) {
		for (unsigned k = 0; k < n; k++)
			r.s[k] = d.s[k] + dot4(&x, &y, k, k, u);
	} else if (op >= 8 && u && !sc && sz && !(sz == 3 && !q)) {
		if (op < 12) {
			fcmla(c, &r, &d, &x, &y, sz, n, op & 3, 0, 0);
		} else if (!(op & 1)) { /* FCADD #90、#270 */
			u64 sg = FP_SIGN(sz);
			int r270 = BIT(i, 12);
			for (unsigned k = 0; k < n; k += 2) {
				u64 yr = ge(&y, sz, k), yi = ge(&y, sz, k + 1);
				se(&r, sz, k, fp2(c, FP_ADD, sz, ge(&x, sz, k), r270 ? yi : yi ^ sg));
				se(&r, sz, k + 1, fp2(c, FP_ADD, sz, ge(&x, sz, k + 1), r270 ? yr ^ sg : yr));
			}
		} else {
			UNDEF;
		}
	} else {
		UNDEF;
	}
	c->v[rd] = r;
	return A64_OK;
}

/* --- 広げる、縮める 3 つ --- */
static enum a64_stop three_diff(C *c, u32 i, int sc)
{
	unsigned rd = BITS(i, 4, 0), op = BITS(i, 15, 12), sz = BITS(i, 23, 22), q = BIT(i, 30);
	int u = BIT(i, 29), dm = op == 9 || op == 11 || op == 13;
	const V x = c->v[BITS(i, 9, 5)], y = c->v[BITS(i, 20, 16)], d = c->v[rd];
	V r = {{0}};
	if (op == 15 || (dm && (u || sz == 0)) || (sc && !dm))
		UNDEF;
	if (op == 14) { /* PMULL */
		if (u || sz == 1 || sz == 2)
			UNDEF;
		if (sz == 3) {
			r.d[0] = pmul(x.d[q], y.d[q], 64, &r.d[1]);
		} else {
			for (unsigned k = 0; k < 8; k++)
				r.h[k] = (u16)pmul(x.b[8 * q + k], y.b[8 * q + k], 8, NULL);
		}
		c->v[rd] = r;
		return A64_OK;
	}
	if (sz == 3)
		UNDEF;
	unsigned n = sc ? 1 : 8u >> sz, off = sc ? 0 : q * n, ws = sz + 1;
	if (op == 4 || op == 6) { /* ADDHN、SUBHN (U は丸める) */
		if (q)
			r.d[0] = d.d[0];
		for (unsigned k = 0; k < n; k++) {
			u64 a = ge(&x, ws, k), b = ge(&y, ws, k), v = op == 4 ? a + b : a - b;
			if (u)
				v += 1ull << ((8u << sz) - 1);
			se(&r, sz, off + k, v >> (8u << sz));
		}
		c->v[rd] = r;
		return A64_OK;
	}
	for (unsigned k = 0; k < n; k++) {
		i128 a = ex(ge(&x, sz, off + k), sz, u), b = ex(ge(&y, sz, off + k), sz, u), da = ex(ge(&d, ws, k), ws, u), v;
		if (op == 1 || op == 3)
			a = ex(ge(&x, ws, k), ws, u);
		switch (op) {
		case 0: case 1: v = a + b; break;
		case 2: case 3: v = a - b; break;
		case 5: v = da + (a > b ? a - b : b - a); break;
		case 7: v = a > b ? a - b : b - a; break;
		case 8: v = da + a * b; break;
		case 10: v = da - a * b; break;
		case 12: v = a * b; break;
		default: { /* SQDMULL の仲間: 2 倍したところでまず飽和 */
			i128 p = sx(sat(c, 2 * a * b, ws, 0), 8u << ws);
			v = op == 13 ? p : (i128)sx(sat(c, op == 9 ? da + p : da - p, ws, 0), 8u << ws);
		}
		}
		se(&r, ws, k, (u64)v);
	}
	c->v[rd] = r;
	return A64_OK;
}

/* --- 2 つ (入力は 1 つ) --- */
static int fp_misc(C *c, unsigned key, unsigned sz, u64 a, u64 *r)
{
	u64 m = ones(8u << sz), sg = FP_SIGN(sz);
	unsigned cur = fp_mode(c);
	/* key は U << 6 | a << 5 | opcode */
#define K(u, a, op) ((u) << 6 | (a) << 5 | (op))
	switch (key) {
	case K(0, 0, 0x18): *r = fp_rint(c, sz, a, RND_N, 0); return 1;
	case K(0, 0, 0x19): *r = fp_rint(c, sz, a, RND_M, 0); return 1;
	case K(0, 1, 0x18): *r = fp_rint(c, sz, a, RND_P, 0); return 1;
	case K(0, 1, 0x19): *r = fp_rint(c, sz, a, RND_Z, 0); return 1;
	case K(1, 0, 0x18): *r = fp_rint(c, sz, a, RND_A, 0); return 1;
	case K(1, 0, 0x19): case K(1, 1, 0x19): *r = fp_rint(c, sz, a, cur, 0); return 1;
	case K(0, 0, 0x1e): case K(0, 0, 0x1f): case K(1, 0, 0x1e): case K(1, 0, 0x1f):
		if (sz == 1)
			return 0;
		*r = fp_rint(c, sz, a, key >> 6 ? cur : RND_Z, key & 1 ? 64 : 32);
		return 1;
	case K(0, 0, 0x1a): case K(1, 0, 0x1a): *r = fp_to_int(c, sz, a, RND_N, key >> 6, 8u << sz, 0); return 1;
	case K(0, 0, 0x1b): case K(1, 0, 0x1b): *r = fp_to_int(c, sz, a, RND_M, key >> 6, 8u << sz, 0); return 1;
	case K(0, 0, 0x1c): case K(1, 0, 0x1c): *r = fp_to_int(c, sz, a, RND_A, key >> 6, 8u << sz, 0); return 1;
	case K(0, 1, 0x1a): case K(1, 1, 0x1a): *r = fp_to_int(c, sz, a, RND_P, key >> 6, 8u << sz, 0); return 1;
	case K(0, 1, 0x1b): case K(1, 1, 0x1b): *r = fp_to_int(c, sz, a, RND_Z, key >> 6, 8u << sz, 0); return 1;
	case K(0, 0, 0x1d): case K(1, 0, 0x1d): *r = fp_from_int(c, sz, a, key >> 6, 8u << sz, 0); return 1;
	case K(0, 1, 0x0c): *r = fp_cmp(c, sz, a, 0, 1) == A64_C ? m : 0; return 1;                /* > 0 */
	case K(0, 1, 0x0d): *r = fp_cmp(c, sz, a, 0, 0) == (A64_Z | A64_C) ? m : 0; return 1;      /* = 0 */
	case K(0, 1, 0x0e): *r = fp_cmp(c, sz, a, 0, 1) == A64_N ? m : 0; return 1;                /* < 0 */
	case K(1, 1, 0x0c): { u32 f = fp_cmp(c, sz, a, 0, 1); *r = f == A64_C || f == (A64_Z | A64_C) ? m : 0; return 1; }
	case K(1, 1, 0x0d): { u32 f = fp_cmp(c, sz, a, 0, 1); *r = f == A64_N || f == (A64_Z | A64_C) ? m : 0; return 1; }
	case K(0, 1, 0x0f): *r = a & ~sg; return 1;
	case K(1, 1, 0x0f): *r = a ^ sg; return 1;
	case K(0, 1, 0x1d): *r = fp_estimate(c, sz, a, 0); return 1;
	case K(1, 1, 0x1d): *r = fp_estimate(c, sz, a, 1); return 1;
	case K(1, 1, 0x1f): *r = fp_sqrt(c, sz, a); return 1;
	}
	return 0;
}
static u64 frecpx(C *c, unsigned sz, u64 a)
{
	int fb = sz == 3 ? 52 : sz == 2 ? 23 : 10;
	u64 em = FP_INF(sz), e = a & em;
	if (fp_isnan(sz, a))
		return fp_nan1(c, sz, a);
	return (a & FP_SIGN(sz)) | (e ? ~e & em : em - (1ull << fb));
}
static enum a64_stop two_misc_fp(C *c, u32 i, unsigned sz, int sc)
{
	unsigned rd = BITS(i, 4, 0), op = BITS(i, 16, 12), q = BIT(i, 30), n = sc ? 1 : (q ? 16u : 8u) >> sz;
	unsigned key = K((u32)BIT(i, 29), (u32)BIT(i, 23), op);
	const V x = c->v[BITS(i, 9, 5)];
	V r = {{0}};
	if (!sc && sz == 3 && !q)
		UNDEF;
	if (sc) {
		if (key == K(0, 1, 0x1f)) {
			se(&r, sz, 0, frecpx(c, sz, ge(&x, sz, 0)));
			c->v[rd] = r;
			return A64_OK;
		}
		if (op == 0x0f || op == 0x18 || op == 0x19 || op >= 0x1e)
			UNDEF; /* ベクターだけ */
	}
	for (unsigned k = 0; k < n; k++) {
		u64 v;
		if (!fp_misc(c, key, sz, ge(&x, sz, k), &v))
			UNDEF;
		se(&r, sz, k, v);
	}
	c->v[rd] = r;
	return A64_OK;
}
static enum a64_stop two_misc(C *c, u32 i, int sc)
{
	unsigned rd = BITS(i, 4, 0), op = BITS(i, 16, 12), sz = BITS(i, 23, 22), q = BIT(i, 30);
	int u = BIT(i, 29);
	const V x = c->v[BITS(i, 9, 5)], d = c->v[rd];
	V r = {{0}};
	if (op == 0x16 && (sc ? u && sz == 1 : !u ? sz < 2 : sz == 1)) { /* FCVTN、FCVTXN */
		unsigned from = sz + 2, n = sc ? 1 : 8u >> (from - 1);
		if (q && !sc)
			r.d[0] = d.d[0];
		for (unsigned k = 0; k < n; k++)
			se(&r, from - 1, (q && !sc ? n : 0) + k, fp_cvt(c, from - 1, from, ge(&x, from, k), u));
		c->v[rd] = r;
		return A64_OK;
	}
	if (op == 0x17 && !u && !sc && sz < 2) { /* FCVTL */
		unsigned from = sz + 1, n = 8u >> from;
		for (unsigned k = 0; k < n; k++)
			se(&r, from + 1, k, fp_cvt(c, from + 1, from, ge(&x, from, (q ? n : 0) + k), 0));
		c->v[rd] = r;
		return A64_OK;
	}
	if (op == 0x1c && (sz & 2) && !(sz & 1) && !sc) { /* URECPE、URSQRTE */
		for (unsigned k = 0; k < (q ? 4u : 2u); k++) {
			u32 a = x.s[k];
			r.s[k] = u ? (a >> 30 ? rsqrt_est(a >> 23) << 23 : ~0u) : (a >> 31 ? recip_est(a >> 23) << 23 : ~0u);
		}
		c->v[rd] = r;
		return A64_OK;
	}
	if ((op >= 0x0c && op <= 0x0f) || op >= 0x18)
		return two_misc_fp(c, i, (sz & 1) + 2, sc);
	unsigned bits = 8u << sz, n = sc ? 1 : (q ? 16u : 8u) >> sz;
	u64 m = ones(bits);
	switch (op) {
	case 0x00: case 0x01: { /* REV64、REV32、REV16 */
		unsigned g = op ? 1 : u ? 2 : 3; /* まとまりの大きさ */
		if (sc || (op && u) || sz >= g)
			UNDEF;
		unsigned x1 = (1u << (g - sz)) - 1;
		for (unsigned k = 0; k < n; k++)
			se(&r, sz, k ^ x1, ge(&x, sz, k));
		c->v[rd] = r;
		return A64_OK;
	}
	case 0x02: case 0x06: /* ADDLP、ADALP */
		if (sc || sz == 3)
			UNDEF;
		for (unsigned k = 0; k < n / 2; k++)
			se(&r, sz + 1, k, (u64)(ex(ge(&x, sz, 2 * k), sz, u) + ex(ge(&x, sz, 2 * k + 1), sz, u)) + (op == 6 ? ge(&d, sz + 1, k) : 0));
		c->v[rd] = r;
		return A64_OK;
	case 0x12: case 0x14: /* XTN、SQXTUN、SQXTN、UQXTN */
		if (sz == 3 || (sc && op == 0x12 && !u))
			UNDEF;
		n = sc ? 1 : 8u >> sz;
		if (q && !sc)
			r.d[0] = d.d[0];
		for (unsigned k = 0; k < n; k++) {
			u64 v = ge(&x, sz + 1, k);
			if (op == 0x14)
				v = sat(c, ex(v, sz + 1, u), sz, u);
			else if (u)
				v = sat(c, ex(v, sz + 1, 0), sz, 1);
			se(&r, sz, (q && !sc ? n : 0) + k, v);
		}
		c->v[rd] = r;
		return A64_OK;
	case 0x13: /* SHLL */
		if (sc || !u || sz == 3)
			UNDEF;
		n = 8u >> sz;
		for (unsigned k = 0; k < n; k++)
			se(&r, sz + 1, k, ge(&x, sz, q * n + k) << bits);
		c->v[rd] = r;
		return A64_OK;
	}
	if (sc) {
		int any = op == 3 || op == 7, d64 = (op >= 8 && op <= 0xb && !(op == 0xa && u)) && sz == 3;
		if (!any && !d64)
			UNDEF;
	} else if (sz == 3 && (!q || op == 4 || op == 5)) {
		UNDEF;
	}
	if ((op == 5 && sz > (unsigned)u) || (op == 0xa && u))
		UNDEF;
	if (op == 5 && u && sz == 1) { /* RBIT */
		n = q ? 16 : 8;
		for (unsigned k = 0; k < n; k++) {
			unsigned v = x.b[k], t = 0;
			for (int b = 0; b < 8; b++)
				t |= (v >> b & 1) << (7 - b);
			r.b[k] = (u8)t;
		}
		c->v[rd] = r;
		return A64_OK;
	}
	for (unsigned k = 0; k < n; k++) {
		u64 a = ge(&x, sz, k), v;
		i128 s = ex(a, sz, 0);
		switch (op) {
		case 0x03: /* SUQADD、USQADD */
			v = sat(c, ex(ge(&d, sz, k), sz, u) + ex(a, sz, !u), sz, u);
			break;
		case 0x04: {
			u64 t = u ? a : (a ^ (s < 0 ? m : 0));
			unsigned z = t ? (unsigned)__builtin_clzll(t) - (64 - bits) : bits;
			v = u ? z : z - 1;
			break;
		}
		case 0x05: v = u ? ~a : (u64)__builtin_popcountll(a); break;
		case 0x07: v = sat(c, u || s < 0 ? -s : s, sz, 0); break;
		case 0x08: v = (u ? s >= 0 : s > 0) ? m : 0; break;
		case 0x09: v = (u ? s <= 0 : s == 0) ? m : 0; break;
		case 0x0a: v = s < 0 ? m : 0; break;
		case 0x0b: v = (u64)(u || s < 0 ? -s : s); break;
		default: UNDEF;
		}
		se(&r, sz, k, v);
	}
	c->v[rd] = r;
	return A64_OK;
}

/* --- 全体を 1 つに、隣の 2 つを 1 つに --- */
static enum a64_stop across(C *c, u32 i, int sc)
{
	unsigned rd = BITS(i, 4, 0), op = BITS(i, 16, 12), sz = BITS(i, 23, 22), q = BIT(i, 30);
	int u = BIT(i, 29);
	const V x = c->v[BITS(i, 9, 5)];
	V r = {{0}};
	if (op == 0x0c || op == 0x0f || (sc && op == 0x0d)) {
		unsigned fs = u ? (sz & 1) + 2 : 1;
		int a = (int)(sz >> 1);
		if ((!u && (sz & 1)) || (!sc && u && (fs == 3 || !q)) || (op == 0x0d && a))
			UNDEF;
		enum fp_op o = op == 0x0d ? FP_ADD : op == 0x0c ? (a ? FP_MINNM : FP_MAXNM) : (a ? FP_MIN : FP_MAX);
		unsigned n = sc ? 2 : (q ? 16u : 8u) >> fs;
		u64 t[8];
		for (unsigned k = 0; k < n; k++)
			t[k] = ge(&x, fs, k);
		for (; n > 1; n /= 2) /* 手引きの Reduce: 半分ずつに分けて、隣どうしから */
			for (unsigned k = 0; k < n / 2; k++)
				t[k] = fp2(c, o, fs, t[2 * k], t[2 * k + 1]);
		se(&r, fs, 0, t[0]);
		c->v[rd] = r;
		return A64_OK;
	}
	if (sc) {
		if (op != 0x1b || u || sz != 3)
			UNDEF;
		r.d[0] = x.d[0] + x.d[1];
		c->v[rd] = r;
		return A64_OK;
	}
	if (sz == 3 || (sz == 2 && !q) || (op == 0x1b && u))
		UNDEF;
	unsigned n = (q ? 16u : 8u) >> sz;
	i128 t = ex(ge(&x, sz, 0), sz, u);
	for (unsigned k = 1; k < n; k++) {
		i128 v = ex(ge(&x, sz, k), sz, u);
		switch (op) {
		case 0x03: case 0x1b: t += v; break;
		case 0x0a: t = v > t ? v : t; break;
		case 0x1a: t = v < t ? v : t; break;
		default: UNDEF;
		}
	}
	if (op != 0x03 && op != 0x1b && op != 0x0a && op != 0x1a)
		UNDEF;
	se(&r, op == 3 ? sz + 1 : sz, 0, (u64)t);
	c->v[rd] = r;
	return A64_OK;
}

/* --- 写し、並べ替え、表 --- */
static enum a64_stop copy(C *c, u32 i, int sc)
{
	unsigned rd = BITS(i, 4, 0), rn = BITS(i, 9, 5), imm5 = BITS(i, 20, 16), imm4 = BITS(i, 14, 11), q = BIT(i, 30);
	int op = BIT(i, 29);
	if (!(imm5 & 15))
		UNDEF;
	unsigned sz = (unsigned)__builtin_ctz(imm5), idx = imm5 >> (sz + 1);
	const V x = c->v[rn];
	V r = {{0}};
	if (sc) {
		if (op || imm4)
			UNDEF;
		se(&r, sz, 0, ge(&x, sz, idx));
		c->v[rd] = r;
		return A64_OK;
	}
	if (op) { /* INS (要素) */
		if (!q)
			UNDEF;
		se(&c->v[rd], sz, idx, ge(&x, sz, imm4 >> sz));
		return A64_OK;
	}
	switch (imm4) {
	case 0: case 1: { /* DUP */
		if (sz == 3 && !q)
			UNDEF;
		u64 v = imm4 ? rx(c, rn) : ge(&x, sz, idx);
		for (unsigned k = 0; k < (q ? 16u : 8u) >> sz; k++)
			se(&r, sz, k, v);
		c->v[rd] = r;
		return A64_OK;
	}
	case 3: /* INS (汎用) */
		if (!q)
			UNDEF;
		se(&c->v[rd], sz, idx, rx(c, rn));
		return A64_OK;
	case 5: { /* SMOV */
		if (sz > (q ? 2u : 1u))
			UNDEF;
		i64 v = sx(ge(&x, sz, idx), 8u << sz);
		wx(c, rd, q ? (u64)v : (u32)v);
		return A64_OK;
	}
	case 7: /* UMOV */
		if ((sz == 3) != q)
			UNDEF;
		wx(c, rd, ge(&x, sz, idx));
		return A64_OK;
	}
	UNDEF;
}
static enum a64_stop permute(C *c, u32 i)
{
	unsigned rd = BITS(i, 4, 0), rn = BITS(i, 9, 5), rm = BITS(i, 20, 16), q = BIT(i, 30), bytes = q ? 16 : 8;
	const V x = c->v[rn], y = c->v[rm];
	V r = {{0}};
	if (BIT(i, 29)) { /* EXT */
		unsigned p = BITS(i, 14, 11);
		if (BITS(i, 23, 22) || BIT(i, 10) || (!q && p > 7))
			UNDEF;
		for (unsigned k = 0; k < bytes; k++)
			r.b[k] = p + k < bytes ? x.b[p + k] : y.b[p + k - bytes];
		c->v[rd] = r;
		return A64_OK;
	}
	if (BITS(i, 11, 10) == 0) { /* TBL、TBX */
		unsigned regs = BITS(i, 14, 13) + 1;
		if (BITS(i, 23, 22))
			UNDEF;
		for (unsigned k = 0; k < bytes; k++) {
			unsigned t = y.b[k];
			r.b[k] = t < regs * 16 ? c->v[(rn + t / 16) & 31].b[t % 16] : BIT(i, 12) ? c->v[rd].b[k] : 0;
		}
		c->v[rd] = r;
		return A64_OK;
	}
	unsigned sz = BITS(i, 23, 22), op = BITS(i, 14, 12), n = bytes >> sz, part = op >> 2;
	if (BITS(i, 11, 10) != 2 || (sz == 3 && !q))
		UNDEF;
	for (unsigned k = 0; k < n; k++) {
		u64 v;
		switch (op & 3) {
		case 1: { /* UZP */
			unsigned t = 2 * k + part;
			v = t < n ? ge(&x, sz, t) : ge(&y, sz, t - n);
			break;
		}
		case 2: /* TRN */
			v = k & 1 ? ge(&y, sz, (k & ~1u) + part) : ge(&x, sz, k + part);
			break;
		case 3: /* ZIP */
			v = ge(k & 1 ? &y : &x, sz, part * n / 2 + k / 2);
			break;
		default: UNDEF;
		}
		se(&r, sz, k, v);
	}
	c->v[rd] = r;
	return A64_OK;
}

/* --- 即値 --- */
static enum a64_stop mod_imm(C *c, u32 i)
{
	unsigned rd = BITS(i, 4, 0), q = BIT(i, 30), op = BIT(i, 29), cm = BITS(i, 15, 12), b = BITS(i, 18, 16) << 5 | BITS(i, 9, 5);
	u64 v;
	if (BIT(i, 11)) { /* 半精度の FMOV */
		if (cm != 15 || op)
			UNDEF;
		v = fp_imm8(1, b) * 0x0001000100010001ull;
	} else {
		switch (cm >> 1) {
		case 0: case 1: case 2: case 3: v = (u64)b << (8 * (cm >> 1)) | (u64)b << (8 * (cm >> 1) + 32); break;
		case 4: case 5: v = ((u64)b << (8 * (cm >> 1 & 1))) * 0x0001000100010001ull; break;
		case 6: v = (cm & 1 ? (u64)b << 16 | 0xffff : (u64)b << 8 | 0xff) * 0x0000000100000001ull; break;
		default:
			if (!(cm & 1)) {
				if (op) {
					v = 0;
					for (int k = 0; k < 8; k++)
						if (b >> k & 1)
							v |= 0xffull << (8 * k);
				} else {
					v = b * 0x0101010101010101ull;
				}
			} else if (op) {
				if (!q)
					UNDEF;
				v = fp_imm8(3, b);
			} else {
				v = fp_imm8(2, b) * 0x0000000100000001ull;
			}
		}
	}
	int logic = cm < 12 && (cm & 1), inv = op && cm < 14;
	if (inv)
		v = ~v;
	V r = {{0}};
	for (unsigned k = 0; k < (q ? 2u : 1u); k++)
		r.d[k] = !logic ? v : op ? c->v[rd].d[k] & v : c->v[rd].d[k] | v;
	c->v[rd] = r;
	return A64_OK;
}
static enum a64_stop shift_imm(C *c, u32 i, int sc)
{
	unsigned rd = BITS(i, 4, 0), op = BITS(i, 15, 11), immhb = BITS(i, 22, 16), q = BIT(i, 30);
	int u = BIT(i, 29);
	unsigned sz = 31 - (unsigned)__builtin_clz(immhb >> 3), bits = 8u << sz;
	unsigned rs = 2 * bits - immhb, ls = immhb - bits; /* 右と左のシフトの数 */
	const V x = c->v[BITS(i, 9, 5)], d = c->v[rd];
	V r = {{0}};
	if (op >= 0x10 && op <= 0x13) { /* 縮める */
		int satur = op >= 0x12 || u, round = op & 1, su = op < 0x12 && u;
		if (sz == 3 || (sc && !satur))
			UNDEF;
		unsigned n = sc ? 1 : 8u >> sz, off = q && !sc ? n : 0;
		if (off)
			r.d[0] = d.d[0];
		for (unsigned k = 0; k < n; k++) {
			i128 v = ex(ge(&x, sz + 1, k), sz + 1, satur ? (su ? 0 : u) : 1);
			v = (round ? v + ((i128)1 << (rs - 1)) : v) >> rs;
			se(&r, sz, off + k, satur ? sat(c, v, sz, su || u) : (u64)v);
		}
		c->v[rd] = r;
		return A64_OK;
	}
	if (op == 0x14) { /* SSHLL、USHLL */
		if (sz == 3 || sc)
			UNDEF;
		unsigned n = 8u >> sz;
		for (unsigned k = 0; k < n; k++)
			se(&r, sz + 1, k, (u64)ex(ge(&x, sz, q * n + k), sz, u) << ls);
		c->v[rd] = r;
		return A64_OK;
	}
	unsigned n = sc ? 1 : (q ? 16u : 8u) >> sz;
	if (!sc && sz == 3 && !q)
		UNDEF;
	if (op == 0x1c || op == 0x1f) { /* 固定小数点との変換 */
		if (sz == 0)
			UNDEF;
		for (unsigned k = 0; k < n; k++) {
			u64 a = ge(&x, sz, k);
			se(&r, sz, k, op == 0x1c ? fp_from_int(c, sz, a, u, bits, rs) : fp_to_int(c, sz, a, RND_Z, u, bits, rs));
		}
		c->v[rd] = r;
		return A64_OK;
	}
	if (sc && sz != 3 && op != 0x0c && op != 0x0e)
		UNDEF;
	for (unsigned k = 0; k < n; k++) {
		u64 a = ge(&x, sz, k), da = ge(&d, sz, k), v;
		i128 e = ex(a, sz, u);
		switch (op) {
		case 0x00: v = (u64)(e >> rs); break;
		case 0x02: v = da + (u64)(e >> rs); break;
		case 0x04: v = (u64)((e + ((i128)1 << (rs - 1))) >> rs); break;
		case 0x06: v = da + (u64)((e + ((i128)1 << (rs - 1))) >> rs); break;
		case 0x08: { /* SRI */
			if (!u)
				UNDEF;
			u64 m = rs == bits ? 0 : ones(bits) >> rs;
			v = (da & ~m) | (rs == 64 ? 0 : a >> rs);
			break;
		}
		case 0x0a: v = u ? (da & ones(ls)) | a << ls : a << ls; break; /* SLI、SHL */
		case 0x0c: /* SQSHLU */
			if (!u)
				UNDEF;
			v = sat(c, ex(a, sz, 0) * ((i128)1 << ls), sz, 1);
			break;
		case 0x0e: v = sat(c, e * ((i128)1 << ls), sz, u); break;
		default: UNDEF;
		}
		se(&r, sz, k, v);
	}
	c->v[rd] = r;
	return A64_OK;
}

/* --- 要素を掛ける --- */
static enum a64_stop by_elem(C *c, u32 i, int sc)
{
	unsigned rd = BITS(i, 4, 0), sz = BITS(i, 23, 22), op = BITS(i, 15, 12), q = BIT(i, 30);
	unsigned L = BIT(i, 21), M = BIT(i, 20), H = BIT(i, 11), rm4 = BITS(i, 19, 16);
	int u = BIT(i, 29);
	unsigned key = (unsigned)u << 4 | op;
	const V x = c->v[BITS(i, 9, 5)], d = c->v[rd];
	V r = {{0}};
	int fp = key == 0x01 || key == 0x05 || key == 0x09 || key == 0x19;
	if (fp) { /* FMLA、FMLS、FMUL、FMULX */
		unsigned fs, idx, rm;
		if (sz == 1)
			UNDEF;
		if (sz == 0) {
			fs = 1; idx = H << 2 | L << 1 | M; rm = rm4;
		} else if (sz == 2) {
			fs = 2; idx = H << 1 | L; rm = M << 4 | rm4;
		} else {
			if (L || (!q && !sc))
				UNDEF;
			fs = 3; idx = H; rm = M << 4 | rm4;
		}
		u64 e = ge(&c->v[rm], fs, idx);
		for (unsigned k = 0; k < (sc ? 1 : (q ? 16u : 8u) >> fs); k++) {
			u64 a = ge(&x, fs, k);
			se(&r, fs, k, op == 9 ? fp2(c, u ? FP_MULX : FP_MUL, fs, a, e)
					      : fp_muladd(c, fs, ge(&d, fs, k), op == 5 ? a ^ FP_SIGN(fs) : a, e));
		}
		c->v[rd] = r;
		return A64_OK;
	}
	if (sz == 2 && !sc && (key == 0x00 || key == 0x04 || key == 0x18 || key == 0x1c)) { /* FMLAL、FMLSL */
		unsigned n = q ? 4 : 2, off = u ? n : 0;
		u64 e = c->v[rm4].h[H << 2 | L << 1 | M];
		for (unsigned k = 0; k < n; k++)
			r.s[k] = (u32)fmlal(c, d.s[k], x.h[off + k], e, (op & 4) != 0);
		c->v[rd] = r;
		return A64_OK;
	}
	if (u && !sc && (op & 9) == 1) { /* FCMLA */
		if (sz != 1 && sz != 2)
			UNDEF;
		if (sz == 2 ? L || !q : H && !q)
			UNDEF;
		fcmla(c, &r, &d, &x, &c->v[M << 4 | rm4], sz, (q ? 16u : 8u) >> sz, op >> 1 & 3, 1, sz == 1 ? H << 1 | L : H);
		c->v[rd] = r;
		return A64_OK;
	}
	if (op == 14) { /* SDOT、UDOT */
		if (sc || sz != 2)
			UNDEF;
		const V y = c->v[M << 4 | rm4];
		for (unsigned k = 0; k < (q ? 4u : 2u); k++)
			r.s[k] = d.s[k] + dot4(&x, &y, k, H << 1 | L, u);
		c->v[rd] = r;
		return A64_OK;
	}
	if (sz != 1 && sz != 2)
		UNDEF;
	u64 ye = sz == 1 ? c->v[rm4].h[H << 2 | L << 1 | M] : c->v[M << 4 | rm4].s[H << 1 | L];
	unsigned n = sc ? 1 : (q ? 16u : 8u) >> sz, ws = sz + 1;
	switch (key) {
	case 0x08: case 0x10: case 0x14: /* MUL、MLA、MLS */
		if (sc)
			UNDEF;
		for (unsigned k = 0; k < n; k++) {
			u64 p = ge(&x, sz, k) * ye, da = ge(&d, sz, k);
			se(&r, sz, k, op == 8 ? p : op == 0 ? da + p : da - p);
		}
		break;
	case 0x0c: case 0x0d: case 0x1d: case 0x1f: /* SQDMULH、SQRDMULH、SQRDMLAH、SQRDMLSH */
		for (unsigned k = 0; k < n; k++) {
			i128 a = ex(ge(&x, sz, k), sz, 0), acc = u ? ex(ge(&d, sz, k), sz, 0) : 0;
			se(&r, sz, k, sat(c, dmulh(key == 0x1f ? -a : a, ex(ye, sz, 0), sz, key != 0x0c, acc), sz, 0));
		}
		break;
	case 0x02: case 0x06: case 0x0a: case 0x12: case 0x16: case 0x1a: /* SMLAL など */
	case 0x03: case 0x07: case 0x0b:                                  /* SQDMLAL など */
		if (sc && !(op & 1))
			UNDEF;
		n = sc ? 1 : 8u >> sz;
		for (unsigned k = 0; k < n; k++) {
			i128 a = ex(ge(&x, sz, (sc ? 0 : q * n) + k), sz, u), p = a * ex(ye, sz, u), da = ex(ge(&d, ws, k), ws, u), v;
			if (op & 1) {
				p = sx(sat(c, 2 * p, ws, 0), 8u << ws);
				v = op == 0xb ? p : (i128)sx(sat(c, op == 3 ? da + p : da - p, ws, 0), 8u << ws);
			} else {
				v = op == 0xa ? p : op == 2 ? da + p : da - p;
			}
			se(&r, ws, k, (u64)v);
		}
		break;
	default:
		UNDEF;
	}
	c->v[rd] = r;
	return A64_OK;
}

/* --- 暗号 --- */
static u8 gmul(u8 a, u8 b)
{
	u8 r = 0;
	for (; b; b >>= 1) {
		if (b & 1)
			r ^= a;
		a = (u8)(a << 1 ^ (a & 0x80 ? 0x1b : 0));
	}
	return r;
}
static u8 sbox[256], inv_sbox[256];
static void aes_init(void)
{
	if (__atomic_load_n(&sbox[0], __ATOMIC_ACQUIRE))
		return;
	for (unsigned v = 256; v-- > 0;) { /* 0 番は最後 (0x63 が入れば出来上がり) */
		u8 inv = 0;
		for (unsigned t = 1; v && t < 256; t++)
			if (gmul((u8)v, (u8)t) == 1) {
				inv = (u8)t;
				break;
			}
		u8 s = inv;
		for (int k = 1; k < 5; k++)
			s ^= (u8)(inv << k | inv >> (8 - k));
		s ^= 0x63;
		inv_sbox[s] = (u8)v;
		__atomic_store_n(&sbox[v], s, __ATOMIC_RELEASE);
	}
}
static enum a64_stop aes(C *c, u32 i)
{
	unsigned op = BITS(i, 16, 12), rd = BITS(i, 4, 0);
	const V x = c->v[BITS(i, 9, 5)];
	V t, r;
	if (BITS(i, 31, 22) != 0x138 || op < 4 || op > 7)
		UNDEF;
	aes_init();
	if (op < 6) {
		for (int k = 0; k < 2; k++)
			t.d[k] = c->v[rd].d[k] ^ x.d[k];
		for (unsigned k = 0; k < 16; k++) /* ShiftRows と SubBytes */
			r.b[k] = op == 4 ? sbox[t.b[(k + 4 * (k & 3)) & 15]] : inv_sbox[t.b[(k + 12 * (k & 3)) & 15]];
	} else {
		static const u8 fwd[4] = {2, 3, 1, 1}, inv[4] = {14, 11, 13, 9};
		const u8 *m = op == 6 ? fwd : inv;
		for (unsigned k = 0; k < 16; k++) {
			u8 v = 0;
			for (unsigned j = 0; j < 4; j++)
				v ^= gmul(x.b[(k & 12) + ((k + j) & 3)], m[j]);
			r.b[k] = v;
		}
	}
	c->v[rd] = r;
	return A64_OK;
}
static inline u32 rol(u32 v, int n)
{
	return v << n | v >> (32 - n);
}
static inline u32 ror(u32 v, int n)
{
	return v >> n | v << (32 - n);
}
static inline u64 ror64(u64 v, int n)
{
	return v >> n | v << (64 - n);
}
static void sha256_rounds(V *abcd, V *efgh, const V *wk)
{
	for (int k = 0; k < 4; k++) {
		u32 a = abcd->s[0], b = abcd->s[1], cc = abcd->s[2], d = abcd->s[3], e = efgh->s[0], f = efgh->s[1], g = efgh->s[2], h = efgh->s[3];
		u32 t1 = h + (ror(e, 6) ^ ror(e, 11) ^ ror(e, 25)) + ((e & f) ^ (~e & g)) + wk->s[k];
		u32 t2 = (ror(a, 2) ^ ror(a, 13) ^ ror(a, 22)) + ((a & b) ^ (a & cc) ^ (b & cc));
		*efgh = (V){.s = {d + t1, e, f, g}};
		*abcd = (V){.s = {t1 + t2, a, b, cc}};
	}
}
static enum a64_stop sha_three(C *c, u32 i)
{
	unsigned rd = BITS(i, 4, 0);
	const V n = c->v[BITS(i, 9, 5)], m = c->v[BITS(i, 20, 16)];
	V d = c->v[rd];
	switch (BITS(i, 14, 12)) {
	case 0: case 1: case 2: { /* SHA1C、SHA1P、SHA1M */
		unsigned op = BITS(i, 14, 12);
		u32 e = n.s[0];
		for (int k = 0; k < 4; k++) {
			u32 b = d.s[1], cc = d.s[2], dd = d.s[3];
			u32 f = op == 0 ? (b & cc) | (~b & dd) : op == 1 ? b ^ cc ^ dd : (b & cc) | (b & dd) | (cc & dd);
			u32 t = rol(d.s[0], 5) + f + e + m.s[k];
			e = d.s[3];
			d = (V){.s = {t, d.s[0], rol(d.s[1], 30), d.s[2]}};
		}
		break;
	}
	case 3: /* SHA1SU0 */
		d = (V){.s = {d.s[0] ^ d.s[2] ^ m.s[0], d.s[1] ^ d.s[3] ^ m.s[1], d.s[2] ^ n.s[0] ^ m.s[2], d.s[3] ^ n.s[1] ^ m.s[3]}};
		break;
	case 4: { /* SHA256H */
		V e = n;
		sha256_rounds(&d, &e, &m);
		break;
	}
	case 5: { /* SHA256H2 */
		V a = n;
		sha256_rounds(&a, &d, &m);
		break;
	}
	case 6: { /* SHA256SU1 */
		u32 w[8];
		for (int k = 0; k < 4; k++) {
			u32 t = k < 2 ? m.s[k + 2] : w[k - 2];
			w[k] = (ror(t, 17) ^ ror(t, 19) ^ t >> 10) + d.s[k] + (k < 3 ? n.s[k + 1] : m.s[0]);
		}
		memcpy(d.s, w, 16);
		break;
	}
	default:
		UNDEF;
	}
	c->v[rd] = d;
	return A64_OK;
}
static enum a64_stop sha_two(C *c, u32 i)
{
	unsigned rd = BITS(i, 4, 0);
	const V n = c->v[BITS(i, 9, 5)];
	V d = c->v[rd], r = {{0}};
	switch (BITS(i, 16, 12)) {
	case 0: /* SHA1H */
		r.s[0] = rol(n.s[0], 30);
		break;
	case 1: /* SHA1SU1 */
		for (int k = 0; k < 4; k++)
			r.s[k] = rol(d.s[k] ^ (k < 3 ? n.s[k + 1] : 0), 1);
		r.s[3] ^= rol(r.s[0], 1);
		break;
	case 2: /* SHA256SU0 */
		for (int k = 0; k < 4; k++) {
			u32 t = k < 3 ? d.s[k + 1] : n.s[0];
			r.s[k] = d.s[k] + (ror(t, 7) ^ ror(t, 18) ^ t >> 3);
		}
		break;
	default:
		UNDEF;
	}
	c->v[rd] = r;
	return A64_OK;
}
static enum a64_stop crypto_ce(C *c, u32 i)
{
	unsigned rd = BITS(i, 4, 0);
	const V n = c->v[BITS(i, 9, 5)], m = c->v[BITS(i, 20, 16)], a = c->v[BITS(i, 14, 10)];
	V d = c->v[rd], r;
#define S0(x) (ror64(x, 1) ^ ror64(x, 8) ^ (x) >> 7)
#define S1(x) (ror64(x, 19) ^ ror64(x, 61) ^ (x) >> 6)
	switch (BITS(i, 23, 21)) {
	case 0: case 1: /* EOR3、BCAX */
		if (BIT(i, 15))
			UNDEF;
		for (int k = 0; k < 2; k++)
			r.d[k] = BIT(i, 21) ? n.d[k] ^ (m.d[k] & ~a.d[k]) : n.d[k] ^ m.d[k] ^ a.d[k];
		break;
	case 4: /* XAR */
		for (int k = 0; k < 2; k++) {
			u64 t = n.d[k] ^ m.d[k];
			unsigned s = BITS(i, 15, 10);
			r.d[k] = s ? ror64(t, (int)s) : t;
		}
		break;
	case 3:
		if (BITS(i, 15, 12) != 8)
			UNDEF;
		switch (BITS(i, 11, 10)) {
		case 0: { /* SHA512H */
			u64 e = m.d[1], s = ror64(e, 14) ^ ror64(e, 18) ^ ror64(e, 41);
			r.d[1] = ((e & n.d[0]) ^ (~e & n.d[1])) + s + d.d[1];
			e = r.d[1] + m.d[0];
			s = ror64(e, 14) ^ ror64(e, 18) ^ ror64(e, 41);
			r.d[0] = ((e & m.d[1]) ^ (~e & n.d[0])) + s + d.d[0];
			break;
		}
		case 1: { /* SHA512H2 */
			u64 t = m.d[0], s = ror64(t, 28) ^ ror64(t, 34) ^ ror64(t, 39);
			r.d[1] = ((t & n.d[0]) ^ (t & m.d[1]) ^ (m.d[1] & n.d[0])) + s + d.d[1];
			t = r.d[1];
			s = ror64(t, 28) ^ ror64(t, 34) ^ ror64(t, 39);
			r.d[0] = ((t & m.d[0]) ^ (t & m.d[1]) ^ (m.d[1] & m.d[0])) + s + d.d[0];
			break;
		}
		case 2: /* SHA512SU1 */
			for (int k = 0; k < 2; k++)
				r.d[k] = d.d[k] + S1(n.d[k]) + m.d[k];
			break;
		default: /* RAX1 */
			for (int k = 0; k < 2; k++)
				r.d[k] = n.d[k] ^ ror64(m.d[k], 63);
			break;
		}
		break;
	case 6: /* SHA512SU0 */
		if (BITS(i, 20, 10) != 0x20)
			UNDEF;
		r.d[0] = d.d[0] + S0(d.d[1]);
		r.d[1] = d.d[1] + S0(n.d[0]);
		break;
	default:
		UNDEF;
	}
	c->v[rd] = r;
	return A64_OK;
}

static enum a64_stop advsimd(C *c, u32 i)
{
	int sc = BIT(i, 28);
	if (BIT(i, 31)) {
		if (i >> 24 == 0xce)
			return crypto_ce(c, i);
		UNDEF;
	}
	if (sc && !BIT(i, 30))
		UNDEF;
	if (BIT(i, 24)) {
		if (!BIT(i, 10))
			return by_elem(c, i, sc);
		if (BIT(i, 23))
			UNDEF;
		if (BITS(i, 22, 19) == 0)
			return sc ? A64_UNDEF : mod_imm(c, i);
		return shift_imm(c, i, sc);
	}
	if (BIT(i, 21)) {
		if (BIT(i, 10))
			return three_same(c, i, sc);
		if (!BIT(i, 11))
			return three_diff(c, i, sc);
		switch (BITS(i, 20, 17)) {
		case 0: return two_misc(c, i, sc);
		case 8: return across(c, i, sc);
		case 4:
			if (BITS(i, 23, 22) || BIT(i, 29))
				UNDEF;
			return sc ? sha_two(c, i) : aes(c, i);
		case 12: /* 半精度の 2 つ */
			return BIT(i, 22) ? two_misc_fp(c, i, 1, sc) : A64_UNDEF;
		}
		UNDEF;
	}
	if (BIT(i, 10)) {
		if (BIT(i, 15))
			return three_extra(c, i, sc);
		if (BITS(i, 23, 21) == 0)
			return copy(c, i, sc);
		if (BIT(i, 22) && !BIT(i, 14)) /* 半精度の 3 つ */
			return three_same_fp(c, i, 0x18 | BITS(i, 13, 11), 1, BIT(i, 23), sc);
		UNDEF;
	}
	if (BIT(i, 15))
		UNDEF;
	if (sc)
		return BITS(i, 11, 10) == 0 && BITS(i, 23, 22) == 0 && !BIT(i, 29) ? sha_three(c, i) : A64_UNDEF;
	return permute(c, i);
}

enum a64_stop a64_simd(struct a64_cpu *c, uint32_t i)
{
	/* 既定 (最も近い偶数へ、非正規化数をそのまま) 以外の時だけ、MXCSR を合わせる */
	static const u32 rc[4] = {0, _MM_ROUND_UP, _MM_ROUND_DOWN, _MM_ROUND_TOWARD_ZERO};
	u32 save = _mm_getcsr(), want = (save & ~(_MM_ROUND_MASK | _MM_FLUSH_ZERO_MASK | 0x40u)) | rc[fp_mode(c)];
	if (c->fpcr & 1u << 24)
		want |= _MM_FLUSH_ZERO_ON | 0x40u; /* FZ: 入力も 0 に (DAZ) */
	if ((want ^ save) & 0xffc0u)
		_mm_setcsr(want);
	enum a64_stop r = (i >> 25 & 0xf) == 0xf && !(i >> 29 & 3) && BIT(i, 28) ? fp_scalar(c, i) : advsimd(c, i);
	if ((want ^ save) & 0xffc0u)
		_mm_setcsr(save);
	return r;
}
