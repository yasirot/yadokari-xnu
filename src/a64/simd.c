/*
 * SPDX-License-Identifier: MIT
 *
 * arm64 のインタプリタ: 浮動小数点、NEON、暗号の命令 (a64.h、interp.c)。1 要素ずつ計算するコードが動作の基準で、JIT が
 * 変換しない命令には、まとめて計算する「速い道」(下の方) もある。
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

#ifndef A64_SLOW
/* --- 速い道 --- */
/*
 * JIT が変換しない命令 (jit.c と jit_simd.h が 0 を返すもの) を、x86 のベクターの命令でまとめて計算する。上の 1 要素ずつのコードが動作の
 * 基準で、ここの関数は、答えが必ず同じになる時だけ 1 を返す。0 を返す時は cpu を何も変えていない (上のコードがやり直す)。
 * - 浮動小数点は、入力か答えに NaN があれば渡す (NaN の選び方と IOC は上のコードが決める)。丸めの向きと FZ は、MXCSR が FPCR と
 *   合っている時 (JIT の中はいつもそう) だけ x86 に任せ、合っていなければ渡す
 * - 入力と答えを f_mask で切るので、スカラーと 64 ビットの形は 128 ビットの形と同じ計算になる (使わない要素は 0 として計算する)
 * tests/a64/fast.sh が、全部の形を上のコードと突き合わせる (A64_FAST_TEST。A64_SLOW なら、ここを使わない)
 */
#include <cpuid.h>
#define NOINL static __attribute__((noinline))
#define INL static inline __attribute__((always_inline))
enum { FF_READY = 1, FF_BASE = 2, FF_SHA = 4, FF_SHA512 = 8, FF_DOT = 16, FF_GFNI = 32 };
static unsigned f_feat;
static u8 est_recip[256], est_rsqrt[512]; /* FRECPE、FRSQRTE の表 (仮数の上の 8 ビット。平方根は指数の一番下のビットも) */
#ifdef A64_FAST_TEST
unsigned a64_fast_mask = ~0u; /* 使ってよい FF_* (試験が、持っていない CPU のふりをする) */
unsigned long long a64_fast_hits;
#else
#define a64_fast_mask ~0u
#endif

static __attribute__((noinline, cold)) unsigned f_init(void)
{
	unsigned a, b, cx, d, f = FF_READY, lo, hi;
	__cpuid(1, a, b, cx, d);
	const unsigned need = bit_OSXSAVE | bit_AVX | bit_FMA | bit_F16C | bit_PCLMUL | bit_SSE4_1 | bit_SSSE3;
	if ((cx & need) == need && __get_cpuid_max(0, NULL) >= 7) {
		__asm__("xgetbv" : "=a"(lo), "=d"(hi) : "c"(0));
		__cpuid_count(7, 0, a, b, cx, d);
		if ((lo & 6) == 6 && (b & (bit_AVX2 | bit_BMI | bit_BMI2)) == (bit_AVX2 | bit_BMI | bit_BMI2)) {
			f |= FF_BASE | (b & bit_SHA ? FF_SHA : 0) | (cx & bit_GFNI ? FF_GFNI : 0);
			if (a >= 1) {
				__cpuid_count(7, 1, a, b, cx, d);
				f |= (a & bit_SHA512 ? FF_SHA512 : 0) | (d & bit_AVXVNNIINT8 ? FF_DOT : 0);
			}
		}
	}
	/* 平方根の方は rsqrt_est と同じ計算。入力の大きい方から進めれば、前の答えの続きから探せる */
	for (unsigned k = 256, y = 512; k-- > 0;) { /* 指数が偶数 */
		est_recip[k] = (u8)recip_est(256 + k);
		while ((((256 + k) | 1) * 2) * (y + 1) * (y + 1) < 1u << 28)
			y++;
		est_rsqrt[k] = (u8)((y + 1) / 2);
	}
	for (unsigned k = 256, y = 512; k-- > 0;) { /* 奇数 */
		while (((128 + k / 2) * 2 + 1) * (y + 1) * (y + 1) < 1u << 28)
			y++;
		est_rsqrt[256 + k] = (u8)((y + 1) / 2);
	}
	__atomic_store_n(&f_feat, f, __ATOMIC_RELEASE);
	return f;
}
INL unsigned f_have(void)
{
	unsigned f = __atomic_load_n(&f_feat, __ATOMIC_ACQUIRE);
	return (__builtin_expect(!f, 0) ? f_init() : f) & a64_fast_mask;
}

#pragma GCC push_options
#pragma GCC target("avx2,bmi,bmi2,f16c,pclmul,fma")
typedef __m128i M;
typedef __m256i MM;
/* f_mask の番号: 0〜3 は下の 1 要素 (sz)、3 は下の半分、4 は全部。ベクターの形は 3 + q */
static const _Alignas(16) u8 f_mask[5][16] = {
	{255}, {255, 255}, {255, 255, 255, 255}, {255, 255, 255, 255, 255, 255, 255, 255},
	{255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255}};
static const u64 f_rep[4] = {0x0101010101010101ull, 0x0001000100010001ull, 0x0000000100000001ull, 1};
INL M msk(unsigned k) { return _mm_load_si128((const M *)f_mask[k]); }
INL M vr(const C *c, unsigned n) { return _mm_load_si128((const M *)&c->v[n]); }
INL M vrk(const C *c, unsigned n, unsigned k) { return _mm_and_si128(vr(c, n), msk(k)); }
INL int fin(C *c, unsigned rd, M r, unsigned k)
{
	_mm_store_si128((M *)&c->v[rd], _mm_and_si128(r, msk(k)));
	return 1;
}
INL void qc(C *c, M bad)
{
	if (!_mm_testz_si128(bad, bad))
		c->fpsr |= FPSR_QC;
}
INL M rep(unsigned sz, u64 v) { return _mm_set1_epi64x((i64)(v * f_rep[sz])); }
INL M smin_(unsigned sz) { return rep(sz, 1ull << ((8u << sz) - 1)); }
INL M ones_(void) { return _mm_set1_epi8(-1); }
INL M zero_(void) { return _mm_setzero_si128(); }
INL M cnt(unsigned n) { return _mm_cvtsi32_si128((int)n); }
#define BYSZ(sz, b_, h_, s_, d_) ((sz) == 0 ? (b_) : (sz) == 1 ? (h_) : (sz) == 2 ? (s_) : (d_))
INL M add_(M a, M b, unsigned sz) { return BYSZ(sz, _mm_add_epi8(a, b), _mm_add_epi16(a, b), _mm_add_epi32(a, b), _mm_add_epi64(a, b)); }
INL M sub_(M a, M b, unsigned sz) { return BYSZ(sz, _mm_sub_epi8(a, b), _mm_sub_epi16(a, b), _mm_sub_epi32(a, b), _mm_sub_epi64(a, b)); }
INL M eq_(M a, M b, unsigned sz) { return BYSZ(sz, _mm_cmpeq_epi8(a, b), _mm_cmpeq_epi16(a, b), _mm_cmpeq_epi32(a, b), _mm_cmpeq_epi64(a, b)); }
INL M neg_(M a, unsigned sz) { return BYSZ(sz, _mm_cmpgt_epi8(zero_(), a), _mm_srai_epi16(a, 15), _mm_srai_epi32(a, 31), _mm_cmpgt_epi64(zero_(), a)); }
/* レーンの全部を同じ数だけ (0〜64) */
INL M srl_(M a, unsigned n, unsigned sz)
{
	if (sz == 0)
		return _mm_and_si128(_mm_srl_epi16(a, cnt(n)), _mm_set1_epi8((char)(0xffu >> n)));
	return sz == 1 ? _mm_srl_epi16(a, cnt(n)) : sz == 2 ? _mm_srl_epi32(a, cnt(n)) : _mm_srl_epi64(a, cnt(n));
}
INL M sll_(M a, unsigned n, unsigned sz)
{
	if (sz == 0)
		return _mm_and_si128(_mm_sll_epi16(a, cnt(n)), _mm_set1_epi8((char)(0xffu << n)));
	return sz == 1 ? _mm_sll_epi16(a, cnt(n)) : sz == 2 ? _mm_sll_epi32(a, cnt(n)) : _mm_sll_epi64(a, cnt(n));
}
INL M sra_(M a, unsigned n, unsigned sz)
{
	if (sz == 1)
		return _mm_sra_epi16(a, cnt(n));
	if (sz == 2)
		return _mm_sra_epi32(a, cnt(n));
	M s = neg_(a, sz);
	return _mm_xor_si128(srl_(_mm_xor_si128(a, s), n, sz), s);
}
/* v >> n を丸めて (n は 1〜幅) */
INL M rsr_(M a, unsigned n, unsigned sz, int uns)
{
	M b = _mm_and_si128(srl_(a, n - 1, sz), rep(sz, 1));
	return add_(uns ? srl_(a, n, sz) : sra_(a, n, sz), b, sz);
}
INL M bsel(M a, M b, M m) { return _mm_blendv_epi8(a, b, m); } /* m なら b */
/* 要素を全部のレーンに */
INL M dupe(const V *v, unsigned sz, unsigned idx)
{
	return sz == 1 ? _mm_set1_epi16((short)v->h[idx]) : sz == 2 ? _mm_set1_epi32((i32)v->s[idx]) : _mm_set1_epi64x((i64)v->d[idx]);
}
INL M lo256(MM a) { return _mm256_castsi256_si128(a); }
INL M hi256(MM a) { return _mm256_extracti128_si256(a, 1); }

/* 飽和する足し算と引き算。飽和したレーンは *bad が 0 でない */
INL M qaddsub(M a, M b, unsigned sz, int uns, int sub, M *bad)
{
	M r = sub ? sub_(a, b, sz) : add_(a, b, sz), s;
	if (sz == 0) {
		s = sub ? (uns ? _mm_subs_epu8(a, b) : _mm_subs_epi8(a, b)) : uns ? _mm_adds_epu8(a, b) : _mm_adds_epi8(a, b);
	} else if (sz == 1) {
		s = sub ? (uns ? _mm_subs_epu16(a, b) : _mm_subs_epi16(a, b)) : uns ? _mm_adds_epu16(a, b) : _mm_adds_epi16(a, b);
	} else if (uns) {
		M g = smin_(sz), x = _mm_xor_si128(a, g), y = _mm_xor_si128(sub ? b : r, g);
		M ov = sub ? (sz == 2 ? _mm_cmpgt_epi32(y, x) : _mm_cmpgt_epi64(y, x)) : sz == 2 ? _mm_cmpgt_epi32(x, y) : _mm_cmpgt_epi64(x, y);
		s = sub ? _mm_andnot_si128(ov, r) : _mm_or_si128(r, ov);
	} else {
		M ov = sub ? _mm_and_si128(_mm_xor_si128(a, b), _mm_xor_si128(a, r)) : _mm_and_si128(_mm_xor_si128(a, r), _mm_xor_si128(b, r));
		M lim = _mm_xor_si128(neg_(a, sz), _mm_xor_si128(smin_(sz), ones_()));
		s = bsel(r, lim, neg_(ov, sz));
	}
	*bad = _mm_or_si128(*bad, _mm_xor_si128(r, s));
	return s;
}

/* --- 整数の 3 つ --- */
/* SSHL の仲間の 8 と 16 ビット: 32 ビットに広げた 8 レーン */
INL MM shl8(MM v, MM sh, unsigned bits, int uns, int round, int satur, MM *bad)
{
	MM n = _mm256_sub_epi32(_mm256_setzero_si256(), sh), r = _mm256_srav_epi32(v, n);
	if (round)
		r = _mm256_add_epi32(r, _mm256_and_si256(_mm256_srav_epi32(v, _mm256_sub_epi32(n, _mm256_set1_epi32(1))), _mm256_set1_epi32(1)));
	MM l = _mm256_sllv_epi32(v, _mm256_min_epi32(sh, _mm256_set1_epi32((i32)bits)));
	r = _mm256_blendv_epi8(l, r, _mm256_srai_epi32(sh, 31));
	const i32 m = (i32)((1u << bits) - 1);
	if (satur) {
		MM s = uns ? _mm256_min_epu32(r, _mm256_set1_epi32(m)) : _mm256_max_epi32(_mm256_min_epi32(r, _mm256_set1_epi32(m >> 1)), _mm256_set1_epi32(~(m >> 1)));
		*bad = _mm256_or_si256(*bad, _mm256_xor_si256(r, s));
		r = s;
	}
	return _mm256_and_si256(r, _mm256_set1_epi32(m));
}
NOINL int f_shl_small(C *c, unsigned rd, M x, M y, unsigned sz, unsigned k, unsigned op, int u)
{
	const int round = op >> 1 & 1, satur = op & 1;
	MM bad = _mm256_setzero_si256();
	M r;
	if (sz) {
		MM v = u ? _mm256_cvtepu16_epi32(x) : _mm256_cvtepi16_epi32(x);
		MM a = shl8(v, _mm256_cvtepi16_epi32(_mm_srai_epi16(_mm_slli_epi16(y, 8), 8)), 16, u, round, satur, &bad);
		r = _mm_packus_epi32(lo256(a), hi256(a));
	} else {
		M xh = _mm_unpackhi_epi64(x, x), yh = _mm_unpackhi_epi64(y, y);
		MM a = shl8(u ? _mm256_cvtepu8_epi32(x) : _mm256_cvtepi8_epi32(x), _mm256_cvtepi8_epi32(y), 8, u, round, satur, &bad);
		MM b = shl8(u ? _mm256_cvtepu8_epi32(xh) : _mm256_cvtepi8_epi32(xh), _mm256_cvtepi8_epi32(yh), 8, u, round, satur, &bad);
		a = _mm256_permute4x64_epi64(_mm256_packus_epi32(a, b), 0xd8);
		r = _mm_packus_epi16(lo256(a), hi256(a));
	}
	if (!_mm256_testz_si256(bad, bad))
		c->fpsr |= FPSR_QC;
	return fin(c, rd, r, k);
}
/* 32 と 64 ビット */
NOINL int f_shl_big(C *c, unsigned rd, M x, M y, unsigned sz, unsigned k, unsigned op, int u)
{
	const int round = op >> 1 & 1, satur = op & 1;
	M s = neg_(x, sz), l, r, sh, sgn, back, bit = zero_(), one = rep(sz, 1);
	if (sz == 2) {
		sh = _mm_srai_epi32(_mm_slli_epi32(y, 24), 24);
		sgn = _mm_srai_epi32(sh, 31);
		M n = _mm_sub_epi32(zero_(), sh), n1 = _mm_sub_epi32(n, one);
		l = _mm_sllv_epi32(x, sh);
		r = u ? _mm_srlv_epi32(x, n) : _mm_srav_epi32(x, n);
		if (round)
			bit = u ? _mm_srlv_epi32(x, n1) : _mm_srav_epi32(x, n1);
		back = u ? _mm_srlv_epi32(l, sh) : _mm_srav_epi32(l, sh);
	} else {
		sh = _mm_cvtepi8_epi64(_mm_shuffle_epi8(y, _mm_cvtsi32_si128(0x0800)));
		sgn = _mm_cmpgt_epi64(zero_(), sh);
		M n = _mm_sub_epi64(zero_(), sh), n1 = _mm_sub_epi64(n, one), g = u ? zero_() : s, xs = _mm_xor_si128(x, g);
		l = _mm_sllv_epi64(x, sh);
		r = _mm_xor_si128(_mm_srlv_epi64(xs, n), g);
		if (round)
			bit = _mm_xor_si128(_mm_srlv_epi64(xs, n1), g);
		M ls = u ? zero_() : _mm_cmpgt_epi64(zero_(), l);
		back = _mm_xor_si128(_mm_srlv_epi64(_mm_xor_si128(l, ls), sh), ls);
	}
	r = add_(r, _mm_and_si128(bit, one), sz);
	if (satur) {
		M ov = _mm_andnot_si128(_mm_or_si128(eq_(back, x, sz), sgn), ones_());
		l = bsel(l, u ? ones_() : _mm_xor_si128(s, _mm_xor_si128(smin_(sz), ones_())), ov);
		qc(c, ov);
	}
	return fin(c, rd, bsel(l, r, sgn), k);
}
/* SQDMULH、SQRDMULH。-1 × -1 の時だけ飽和し、その時だけ答えが最小値になる */
INL M dmulh_(M x, M y, unsigned sz, int round, M *bad)
{
	M r;
	if (sz == 1) {
		r = round ? _mm_mulhrs_epi16(x, y) : _mm_or_si128(_mm_slli_epi16(_mm_mulhi_epi16(x, y), 1), _mm_srli_epi16(_mm_mullo_epi16(x, y), 15));
	} else {
		M e = _mm_mul_epi32(x, y), o = _mm_mul_epi32(_mm_srli_epi64(x, 32), _mm_srli_epi64(y, 32));
		e = _mm_add_epi64(e, e);
		o = _mm_add_epi64(o, o);
		if (round) {
			M h = _mm_set1_epi64x(1ll << 31);
			e = _mm_add_epi64(e, h);
			o = _mm_add_epi64(o, h);
		}
		r = _mm_blend_epi16(_mm_srli_epi64(e, 32), o, 0xcc);
	}
	M b = eq_(r, smin_(sz), sz);
	*bad = b;
	return _mm_xor_si128(r, b);
}
/* SQRDMLAH、SQRDMLSH: (acc << 幅 ± 2ab + 丸め) >> 幅 を、半分にして (acc << (幅 - 1) ± ab + 丸め / 2) >> (幅 - 1) で。倍の幅からあふれない */
NOINL int f_rdmla(C *c, unsigned rd, M d, M x, M y, unsigned sz, unsigned k, int sub)
{
	M r, bad;
	if (sz == 1) {
		MM p = _mm256_madd_epi16(_mm256_cvtepi16_epi32(x), _mm256_cvtepu16_epi32(y));
		MM a = _mm256_add_epi32(_mm256_slli_epi32(_mm256_cvtepi16_epi32(d), 15), _mm256_set1_epi32(1 << 14));
		a = _mm256_srai_epi32(sub ? _mm256_sub_epi32(a, p) : _mm256_add_epi32(a, p), 15);
		r = _mm_packs_epi32(lo256(a), hi256(a));
		a = _mm256_xor_si256(a, _mm256_cvtepi16_epi32(r));
		bad = _mm_or_si128(lo256(a), hi256(a));
	} else {
		MM p = _mm256_mul_epi32(_mm256_cvtepi32_epi64(x), _mm256_cvtepi32_epi64(y));
		MM a = _mm256_add_epi64(_mm256_slli_epi64(_mm256_cvtepi32_epi64(d), 31), _mm256_set1_epi64x(1 << 30));
		a = sub ? _mm256_sub_epi64(a, p) : _mm256_add_epi64(a, p);
		MM t = _mm256_slli_epi64(a, 1); /* 答えは上の 32 ビット。ビット 63 と 62 が違えば、はみ出している */
		__m128 al = _mm_castsi128_ps(lo256(a)), ah = _mm_castsi128_ps(hi256(a)), tl = _mm_castsi128_ps(lo256(t)), th = _mm_castsi128_ps(hi256(t));
		M h = _mm_castps_si128(_mm_shuffle_ps(al, ah, 0xdd));
		r = _mm_castps_si128(_mm_shuffle_ps(tl, th, 0xdd));
		bad = _mm_srai_epi32(_mm_xor_si128(h, r), 31);
		r = bsel(r, _mm_xor_si128(_mm_srai_epi32(h, 31), _mm_set1_epi32(0x7fffffff)), bad);
	}
	qc(c, bad);
	return fin(c, rd, r, k);
}
/* 多項式の積 (8 ビット × 8 ビット → 16 ビット) を 8 つ。入力は 16 ビットに広げたもの */
INL M pmul8(M a, M b)
{
	M r = zero_();
	for (int k = 0; k < 8; k++) /* b のビット k をレーンの符号へ */
		r = _mm_xor_si128(r, _mm_and_si128(_mm_sll_epi16(a, cnt((unsigned)k)), _mm_srai_epi16(_mm_sll_epi16(b, cnt(15u - (unsigned)k)), 15)));
	return r;
}
INL M mul8(M a, M b)
{
	M lo = _mm_and_si128(_mm_mullo_epi16(a, b), _mm_set1_epi16(0xff));
	return _mm_or_si128(lo, _mm_mullo_epi16(_mm_srli_epi16(a, 8), _mm_and_si128(b, _mm_set1_epi16((short)0xff00))));
}
NOINL int f_pmul(C *c, unsigned rd, M x, M y, unsigned k)
{
	M b = _mm_set1_epi16(0xff);
	M l = pmul8(_mm_cvtepu8_epi16(x), _mm_cvtepu8_epi16(y)), h = pmul8(_mm_unpackhi_epi8(x, zero_()), _mm_unpackhi_epi8(y, zero_()));
	return fin(c, rd, _mm_packus_epi16(_mm_and_si128(l, b), _mm_and_si128(h, b)), k);
}
NOINL int f_int3(C *c, u32 i, int sc)
{
	unsigned rd = BITS(i, 4, 0), op = BITS(i, 15, 11), sz = BITS(i, 23, 22), q = BIT(i, 30), k = sc ? sz : 3 + q;
	int u = BIT(i, 29);
	if (!sc && sz == 3 && !q)
		return 0;
	M x = vrk(c, BITS(i, 9, 5), k), y = vrk(c, BITS(i, 20, 16), k), r, bad = zero_();
	switch (op) {
	case 0x00: case 0x02: case 0x04: { /* SHADD、SRHADD、SHSUB と、U の形 */
		if (sc || sz == 3)
			return 0;
		M g = u ? zero_() : smin_(sz); /* 符号ありは、最小値だけずらして符号なしで計算する */
		x = _mm_xor_si128(x, g);
		y = _mm_xor_si128(y, g);
		if (op == 0) {
			r = _mm_xor_si128(add_(_mm_and_si128(x, y), srl_(_mm_xor_si128(x, y), 1, sz), sz), g);
		} else {
			M up = sz == 0 ? _mm_avg_epu8(x, y) : sz == 1 ? _mm_avg_epu16(x, y) : _mm_sub_epi32(_mm_or_si128(x, y), _mm_srli_epi32(_mm_xor_si128(x, y), 1));
			r = op == 2 ? _mm_xor_si128(up, g) : sub_(x, up, sz); /* (a - b) >> 1 は a - (a + b + 1 >> 1) */
		}
		break;
	}
	case 0x01: case 0x05:
		r = qaddsub(x, y, sz, u, op == 5, &bad);
		qc(c, bad);
		break;
	case 0x08: case 0x0a:
		if (sc && sz != 3)
			return 0;
		/* fall through */
	case 0x09: case 0x0b:
		return sz < 2 ? f_shl_small(c, rd, x, y, sz, k, op, u) : f_shl_big(c, rd, x, y, sz, k, op, u);
	case 0x12: case 0x13: /* バイトの MLA、MLS、MUL、PMUL */
		if (sc || sz)
			return 0;
		if (op == 0x13 && u)
			return f_pmul(c, rd, x, y, k);
		r = mul8(x, y);
		if (op == 0x12)
			r = u ? _mm_sub_epi8(vr(c, rd), r) : _mm_add_epi8(vr(c, rd), r);
		break;
	case 0x16:
		if (sz == 0 || sz == 3)
			return 0;
		r = dmulh_(x, y, sz, u, &bad);
		qc(c, bad);
		break;
	default: return 0;
	}
	return fin(c, rd, r, k);
}

/* SDOT、UDOT */
__attribute__((target("avxvnniint8"))) NOINL int f_dot_ni(C *c, unsigned rd, M x, M y, unsigned k, int u)
{
	M d = vr(c, rd);
	return fin(c, rd, u ? _mm_dpbuud_epi32(d, x, y) : _mm_dpbssd_epi32(d, x, y), k);
}
NOINL int f_dot(C *c, unsigned rd, M x, M y, unsigned k, int u)
{
	MM a = u ? _mm256_madd_epi16(_mm256_cvtepu8_epi16(x), _mm256_cvtepu8_epi16(y)) : _mm256_madd_epi16(_mm256_cvtepi8_epi16(x), _mm256_cvtepi8_epi16(y));
	return fin(c, rd, _mm_add_epi32(vr(c, rd), _mm_hadd_epi32(lo256(a), hi256(a))), k);
}

/* --- 浮動小数点 --- */
/* MXCSR の丸めの向きと FZ が FPCR と同じか */
INL int mx_ok(const C *c)
{
	static const u32 rc[4] = {0, _MM_ROUND_UP, _MM_ROUND_DOWN, _MM_ROUND_TOWARD_ZERO};
	return !((_mm_getcsr() ^ (rc[fp_mode(c)] | (c->fpcr >> 24 & 1 ? _MM_FLUSH_ZERO_ON | 0x40u : 0))) & (_MM_ROUND_MASK | _MM_FLUSH_ZERO_MASK | 0x40u));
}
/*
 * 2 つの入力の計算。code は (op & 7) << 2 | U << 1 | a (op は fp_three と同じ 0x18〜0x1f。隣どうしの形は、先に並べ替えて渡す)。
 * 0 なら渡す、1 なら *out は数、2 なら *out はレーンごとの全部 1 か 0。fz: FMAX と FMIN の、入力の非正規化数を 0 にする形 (渡す)
 */
#define FCODE(op, u, a) (((op) & 7) << 2 | (unsigned)(u) << 1 | (unsigned)(a))
#define DEF_FP3(NAME, T, P, S)                                                                                                                 \
	INL int NAME(unsigned code, T x, T y, T d, int fz, T *out)                                                                             \
	{                                                                                                                                      \
		const T sg = P##_set1_##S(-0.0f);                                                                                              \
		T r;                                                                                                                           \
		switch (code >> 2) {                                                                                                           \
		case 0: case 6: /* 等しい時 (±0) は、FMAX なら 2 つの AND、FMIN なら OR */                                             \
			if (fz || P##_movemask_##S(P##_cmp_##S(x, y, _CMP_UNORD_Q)))                                                           \
				return 0;                                                                                                      \
			*out = code & 1 ? P##_or_##S(P##_min_##S(x, y), P##_min_##S(y, x)) : P##_and_##S(P##_max_##S(x, y), P##_max_##S(y, x)); \
			return 1;                                                                                                              \
		case 1:                                                                                                                        \
			if (code & 2)                                                                                                          \
				return 0;                                                                                                      \
			r = code & 1 ? P##_fnmadd_##S(x, y, d) : P##_fmadd_##S(x, y, d);                                                       \
			break;                                                                                                                 \
		case 2:                                                                                                                        \
			r = code & 1 ? P##_sub_##S(x, y) : P##_add_##S(x, y);                                                                  \
			if ((code & 3) == 3)                                                                                                   \
				r = P##_andnot_##S(sg, r);                                                                                     \
			break;                                                                                                                 \
		case 3: /* FMULX は、∞ × 0 (答えが NaN) だけが違う */                                                                    \
			if (code & 1)                                                                                                          \
				return 0;                                                                                                      \
			r = P##_mul_##S(x, y);                                                                                                 \
			break;                                                                                                                 \
		case 4: case 5:                                                                                                                \
			if (code >> 2 == 5 ? !(code & 2) : (code & 3) == 1)                                                                    \
				return 0;                                                                                                      \
			if (code >> 2 == 5)                                                                                                    \
				x = P##_andnot_##S(sg, x), y = P##_andnot_##S(sg, y);                                                          \
			if (P##_movemask_##S(P##_cmp_##S(x, y, _CMP_UNORD_Q)))                                                                 \
				return 0;                                                                                                      \
			*out = !(code & 2) ? P##_cmp_##S(x, y, _CMP_EQ_OQ) : code & 1 ? P##_cmp_##S(x, y, _CMP_GT_OQ) : P##_cmp_##S(x, y, _CMP_GE_OQ); \
			return 2;                                                                                                              \
		default:                                                                                                                       \
			if (code & 2) {                                                                                                        \
				if (code & 1 || P##_movemask_##S(P##_cmp_##S(y, P##_setzero_##S(), _CMP_EQ_OQ))) /* 0 で割る: DZC */    \
					return 0;                                                                                              \
				r = P##_div_##S(x, y);                                                                                         \
			} else if (code & 1) {                                                                                                 \
				r = P##_mul_##S(P##_fnmadd_##S(x, y, P##_set1_##S(3.0f)), P##_set1_##S(0.5f));                                 \
			} else {                                                                                                               \
				r = P##_fnmadd_##S(x, y, P##_set1_##S(2.0f));                                                                  \
			}                                                                                                                      \
		}                                                                                                                              \
		if (P##_movemask_##S(P##_cmp_##S(r, r, _CMP_UNORD_Q)))                                                                         \
			return 0;                                                                                                              \
		*out = r;                                                                                                                      \
		return 1;                                                                                                                      \
	}
DEF_FP3(fp3_ps, __m128, _mm, ps)
DEF_FP3(fp3_pd, __m128d, _mm, pd)
DEF_FP3(fp3_ph, __m256, _mm256, ps)
/*
 * 半精度の c + a × b (最も近い偶数への丸めの時だけ)。単精度で 1 回丸めた答えを、半精度へもう 1 回丸めて違いが出るのは、下の 13 ビットが
 * ちょうど半分の時だけ (半精度でふつうの数になる大きさなら)。その時と小さい時は、積が単精度で正確なのを使って、和の誤差 (TwoSum) から和を
 * 「奇数への丸め」に直しておく
 */
INL __m256 fma_ph(__m256 a, __m256 b, __m256 c)
{
	__m256 f = _mm256_fmadd_ps(a, b, c);
	MM fi = _mm256_castps_si256(f), ab = _mm256_and_si256(fi, _mm256_set1_epi32(0x7fffffff));
	MM risk = _mm256_andnot_si256(_mm256_cmpeq_epi32(ab, _mm256_setzero_si256()), _mm256_cmpgt_epi32(_mm256_set1_epi32(0x38800000), ab));
	risk = _mm256_or_si256(risk, _mm256_cmpeq_epi32(_mm256_and_si256(fi, _mm256_set1_epi32(0x1fff)), _mm256_set1_epi32(0x1000)));
	if (_mm256_testz_si256(risk, risk))
		return f;
	__m256 p = _mm256_mul_ps(a, b), s = _mm256_add_ps(p, c), t = _mm256_sub_ps(s, p);
	__m256 e = _mm256_add_ps(_mm256_sub_ps(p, _mm256_sub_ps(s, t)), _mm256_sub_ps(c, t));
	MM si = _mm256_castps_si256(s), one = _mm256_set1_epi32(1);
	MM adj = _mm256_or_si256(_mm256_srai_epi32(_mm256_xor_si256(si, _mm256_castps_si256(e)), 31), one); /* 誤差の向きに 1 つ隣 */
	adj = _mm256_and_si256(adj, _mm256_castps_si256(_mm256_cmp_ps(e, _mm256_setzero_ps(), _CMP_NEQ_OQ)));
	adj = _mm256_andnot_si256(_mm256_cmpeq_epi32(_mm256_and_si256(si, one), one), adj);
	return _mm256_castsi256_ps(_mm256_add_epi32(si, adj));
}
INL int nan_ps8(__m256 r) { return _mm256_movemask_ps(_mm256_cmp_ps(r, r, _CMP_UNORD_Q)); }
INL M to_ph(__m256 r) { return _mm256_cvtps_ph(r, _MM_FROUND_CUR_DIRECTION); }
INL M mask_ph(__m256 r) { return _mm_packs_epi32(lo256(_mm256_castps_si256(r)), hi256(_mm256_castps_si256(r))); }
NOINL int fp3_half(C *c, unsigned rd, unsigned code, M x, M y, M d, unsigned k)
{
	__m256 a = _mm256_cvtph_ps(x), b = _mm256_cvtph_ps(y), r;
	if (code >> 2 == 1 || (code >> 2 == 7 && !(code & 2))) {
		if (fp_mode(c) || (code >> 2 == 1 && code & 2))
			return 0;
		if (code >> 2 == 7 || code & 1)
			a = _mm256_xor_ps(a, _mm256_set1_ps(-0.0f));
		r = fma_ph(a, b, code >> 2 == 1 ? _mm256_cvtph_ps(d) : _mm256_set1_ps(code & 1 ? 3.0f : 2.0f));
		if (nan_ps8(r))
			return 0;
		if (code >> 2 == 7 && code & 1)
			r = _mm256_mul_ps(_mm256_cvtph_ps(to_ph(r)), _mm256_set1_ps(0.5f));
		return fin(c, rd, to_ph(r), k);
	}
	const int abd = code == FCODE(0x1a, 1, 1); /* 符号を消すのは、丸めた後 */
	switch (fp3_ph(abd ? FCODE(0x1a, 0, 1) : code, a, b, a, 0, &r)) {
	case 0: return 0;
	case 1: return fin(c, rd, abd ? _mm_andnot_si128(smin_(1), to_ph(r)) : to_ph(r), k);
	default: return fin(c, rd, mask_ph(r), k);
	}
}
/* x、y、d は k で切ってある。よく通る所 (f_fp3) には埋め込み、ほかは fp3 を呼ぶ (Win64 では、ベクターの引数はメモリを通る) */
INL int fp3_in(C *c, unsigned rd, unsigned code, unsigned fs, M x, M y, M d, unsigned k)
{
	if (!mx_ok(c))
		return 0;
	if (code == FCODE(0x1f, 1, 0)) /* 使わないレーンを 0 / 0 にしない */
		y = _mm_or_si128(y, _mm_andnot_si128(msk(k), fs == 1 ? _mm_set1_epi16(0x3c00) : fs == 2 ? _mm_set1_epi32(0x3f800000) : _mm_set1_epi64x(0x3ff0000000000000)));
	const int fz = c->fpcr >> 24 & 1;
	if (fs == 1)
		return fp3_half(c, rd, code, x, y, d, k);
	if (fs == 2) {
		__m128 r;
		if (!fp3_ps(code, _mm_castsi128_ps(x), _mm_castsi128_ps(y), _mm_castsi128_ps(d), fz, &r))
			return 0;
		return fin(c, rd, _mm_castps_si128(r), k);
	}
	__m128d r;
	if (!fp3_pd(code, _mm_castsi128_pd(x), _mm_castsi128_pd(y), _mm_castsi128_pd(d), fz, &r))
		return 0;
	return fin(c, rd, _mm_castpd_si128(r), k);
}
NOINL int fp3(C *c, unsigned rd, unsigned code, unsigned fs, M x, M y, M d, unsigned k)
{
	return fp3_in(c, rd, code, fs, x, y, d, k);
}
INL M pick_h(M x, int odd)
{
	return _mm_shuffle_epi8(x, odd ? _mm_set_epi64x(0x0f0e0b0a07060302, 0x0f0e0b0a07060302) : _mm_set_epi64x(0x0d0c090805040100, 0x0d0c090805040100));
}
/* 隣どうしの形の並べ替え: *x は偶数番、*y は奇数番 */
INL void pair_(M *x, M *y, unsigned fs, unsigned q)
{
	M a = *x, b = *y;
	if (!q)
		a = b = _mm_unpacklo_epi64(a, b);
	if (fs == 1) {
		*x = _mm_unpacklo_epi64(pick_h(a, 0), pick_h(b, 0));
		*y = _mm_unpacklo_epi64(pick_h(a, 1), pick_h(b, 1));
	} else if (fs == 2) {
		*x = _mm_castps_si128(_mm_shuffle_ps(_mm_castsi128_ps(a), _mm_castsi128_ps(b), 0x88));
		*y = _mm_castps_si128(_mm_shuffle_ps(_mm_castsi128_ps(a), _mm_castsi128_ps(b), 0xdd));
	} else {
		*x = _mm_unpacklo_epi64(a, b);
		*y = _mm_unpackhi_epi64(a, b);
	}
}
NOINL int f_fp3(C *c, u32 i, unsigned op, unsigned fs, unsigned a, int sc)
{
	unsigned rd = BITS(i, 4, 0), q = BIT(i, 30), u = BIT(i, 29), k = sc ? fs : 3 + q;
	if (!sc && !q && fs == 3)
		return 0;
	int pair = u && (op == 0x18 || op == 0x1e || (op == 0x1a && !a));
	if (sc && (pair || op == 0x18 || op == 0x19 || op == 0x1e || (op == 0x1a && !(u && a)) || (op == 0x1b && u) || (op == 0x1f && u)))
		return 0;
	M x = vrk(c, BITS(i, 9, 5), k), y = vrk(c, BITS(i, 20, 16), k);
	if (pair)
		pair_(&x, &y, fs, q);
	return fp3_in(c, rd, FCODE(op, u, a), fs, x, y, vrk(c, rd, k), k);
}
/* FMLAL、FMLSL: x と y は、使う 4 つを下に寄せたもの */
NOINL int f_fmlal(C *c, unsigned rd, M x, M y, unsigned k, int neg)
{
	if (!mx_ok(c))
		return 0;
	if (k == 3)
		x = _mm_and_si128(x, msk(2)), y = _mm_and_si128(y, msk(2));
	__m128 a = _mm_cvtph_ps(x), b = _mm_cvtph_ps(y), d = _mm_castsi128_ps(vrk(c, rd, k)), r = neg ? _mm_fnmadd_ps(a, b, d) : _mm_fmadd_ps(a, b, d);
	if (_mm_movemask_ps(_mm_cmp_ps(r, r, _CMP_UNORD_Q)))
		return 0;
	return fin(c, rd, _mm_castps_si128(r), k);
}
NOINL int f_fmlal_v(C *c, u32 i, int neg)
{
	unsigned q = BIT(i, 30);
	M x = vr(c, BITS(i, 9, 5)), y = vr(c, BITS(i, 20, 16));
	if (BIT(i, 29)) { /* 上の半分 */
		x = q ? _mm_unpackhi_epi64(x, x) : _mm_srli_epi64(x, 32);
		y = q ? _mm_unpackhi_epi64(y, y) : _mm_srli_epi64(y, 32);
	}
	return f_fmlal(c, BITS(i, 4, 0), x, y, 3 + q, neg);
}
/* FCMLA (rot は 90 度の数)。y は、要素の形なら使う組を全部に写したもの */
NOINL int f_fcmla(C *c, unsigned rd, M x, M y, unsigned fs, unsigned k, unsigned rot)
{
	/* 実部は x の (rot が奇数なら虚部)、虚部も同じもの。y は、奇数なら入れ替える */
	M sg_lo, sg_hi, sg = zero_();
	if (fs == 1) {
		x = _mm_shuffle_epi8(x, rot & 1 ? _mm_set_epi64x(0x0f0e0f0e0b0a0b0a, 0x0706070603020302) : _mm_set_epi64x(0x0d0c0d0c09080908, 0x0504050401000100));
		if (rot & 1)
			y = _mm_or_si128(_mm_slli_epi32(y, 16), _mm_srli_epi32(y, 16));
		sg_lo = _mm_set1_epi32(0x8000);
		sg_hi = _mm_set1_epi32((i32)0x80000000);
	} else if (fs == 2) {
		x = rot & 1 ? _mm_shuffle_epi32(x, 0xf5) : _mm_shuffle_epi32(x, 0xa0);
		if (rot & 1)
			y = _mm_shuffle_epi32(y, 0xb1);
		sg_lo = _mm_set1_epi64x(0x80000000);
		sg_hi = _mm_set1_epi64x((i64)(1ull << 63));
	} else {
		x = rot & 1 ? _mm_unpackhi_epi64(x, x) : _mm_unpacklo_epi64(x, x);
		if (rot & 1)
			y = _mm_shuffle_epi32(y, 0x4e);
		sg_lo = _mm_set_epi64x(0, (i64)(1ull << 63));
		sg_hi = _mm_set_epi64x((i64)(1ull << 63), 0);
	}
	if (rot == 1 || rot == 2)
		sg = sg_lo;
	if (rot >= 2)
		sg = _mm_or_si128(sg, sg_hi);
	return fp3(c, rd, FCODE(0x19, 0, 0), fs, x, _mm_xor_si128(y, sg), vrk(c, rd, k), k);
}
NOINL int f_extra(C *c, u32 i, int sc, unsigned have)
{
	unsigned rd = BITS(i, 4, 0), op = BITS(i, 14, 11), sz = BITS(i, 23, 22), q = BIT(i, 30), k = sc ? sz : 3 + q;
	int u = BIT(i, 29);
	M x = vrk(c, BITS(i, 9, 5), k), y = vrk(c, BITS(i, 20, 16), k);
	if (op == 2 && !sc && sz == 2)
		return have & FF_DOT ? f_dot_ni(c, rd, x, y, k, u) : f_dot(c, rd, x, y, k, u);
	if (!u)
		return 0;
	if (op <= 1)
		return sz == 1 || sz == 2 ? f_rdmla(c, rd, vrk(c, rd, k), x, y, sz, k, (int)op) : 0;
	if (op < 8 || sc || !sz || (sz == 3 && !q) || op == 13 || op == 15)
		return 0;
	if (op < 12)
		return f_fcmla(c, rd, x, y, sz, k, op & 3);
	/* FCADD: 組の中を入れ替えて、90 度なら実部に足す方、270 度なら虚部に足す方の符号を逆に */
	u64 sg;
	if (sz == 1)
		y = _mm_or_si128(_mm_slli_epi32(y, 16), _mm_srli_epi32(y, 16)), sg = 0x0000800000008000ull << (op == 14 ? 16 : 0);
	else if (sz == 2)
		y = _mm_shuffle_epi32(y, 0xb1), sg = 0x80000000ull << (op == 14 ? 32 : 0);
	else
		y = _mm_shuffle_epi32(y, 0x4e), sg = 1ull << 63;
	M s = sz < 3 ? _mm_set1_epi64x((i64)sg) : op == 14 ? _mm_set_epi64x((i64)sg, 0) : _mm_set_epi64x(0, (i64)sg);
	return fp3(c, rd, FCODE(0x1a, 0, 0), sz, x, _mm_xor_si128(y, s), x, k);
}

/* --- 広げる 3 つ --- */
/* SQDMULL の仲間。x と y は下に寄せた sz の要素 (スカラーなら 1 つ)。key: 1 = 書くだけ、2 = 足す、3 = 引く */
NOINL int f_qdmull(C *c, unsigned rd, M x, M y, unsigned sz, unsigned k, int key)
{
	M p, bad = zero_();
	if (sz == 1) {
		p = _mm_madd_epi16(_mm_cvtepi16_epi32(x), _mm_cvtepu16_epi32(y));
		p = _mm_add_epi32(p, p);
	} else {
		p = _mm_mul_epi32(_mm_cvtepi32_epi64(x), _mm_cvtepi32_epi64(y));
		p = _mm_add_epi64(p, p);
	}
	bad = eq_(p, smin_(sz + 1), sz + 1); /* -1 × -1 の時だけ */
	p = _mm_xor_si128(p, bad);
	if (key > 1)
		p = qaddsub(vrk(c, rd, k), p, sz + 1, 0, key == 3, &bad);
	qc(c, bad);
	return fin(c, rd, p, k);
}
NOINL int f_diff(C *c, u32 i, int sc)
{
	unsigned rd = BITS(i, 4, 0), op = BITS(i, 15, 12), sz = BITS(i, 23, 22), q = BIT(i, 30);
	int u = BIT(i, 29);
	M x = vr(c, BITS(i, 9, 5)), y = vr(c, BITS(i, 20, 16));
	if (sc)
		x = _mm_and_si128(x, msk(sz)), y = _mm_and_si128(y, msk(sz));
	else if (q)
		x = _mm_unpackhi_epi64(x, x), y = _mm_unpackhi_epi64(y, y);
	switch (op) {
	case 9: case 11: case 13:
		if (u || sz == 0 || sz == 3)
			return 0;
		return f_qdmull(c, rd, x, y, sz, sc ? sz + 1 : 4, op == 13 ? 1 : op == 9 ? 2 : 3);
	case 14:
		if (u || sz || sc)
			return 0;
		return fin(c, rd, pmul8(_mm_cvtepu8_epi16(x), _mm_cvtepu8_epi16(y)), 4);
	case 5: case 7: { /* 32 → 64 ビットの SABAL、SABDL */
		if (sz != 2 || sc)
			return 0;
		M a = u ? _mm_cvtepu32_epi64(x) : _mm_cvtepi32_epi64(x), b = u ? _mm_cvtepu32_epi64(y) : _mm_cvtepi32_epi64(y);
		M d = _mm_sub_epi64(a, b), s = _mm_cmpgt_epi64(b, a);
		d = _mm_sub_epi64(_mm_xor_si128(d, s), s);
		return fin(c, rd, op == 5 ? _mm_add_epi64(vr(c, rd), d) : d, 4);
	}
	}
	return 0;
}

/* --- 2 つ (入力は 1 つ) --- */
/* 幅が倍の x を、飽和させて sz に。答えは下の 64 ビット。sgn: 元が符号付き、uns: 先が符号なし */
INL M qxtn_(M x, unsigned sz, int sgn, int uns, M *bad)
{
	M r;
	if (sz == 2) {
		M lo = _mm_shuffle_epi32(x, 0x08), hi = _mm_shuffle_epi32(x, 0x5d), neg = _mm_srai_epi32(hi, 31);
		M ok = _mm_cmpeq_epi32(hi, uns ? zero_() : _mm_srai_epi32(lo, 31));
		*bad = _mm_xor_si128(ok, ones_());
		return bsel(!sgn ? ones_() : _mm_xor_si128(neg, uns ? ones_() : _mm_set1_epi32(0x7fffffff)), lo, ok);
	}
	if (sz) {
		M t = sgn ? x : _mm_min_epu32(x, _mm_set1_epi32(0xffff));
		r = uns ? _mm_packus_epi32(t, t) : _mm_packs_epi32(t, t);
		*bad = _mm_xor_si128(x, uns ? _mm_cvtepu16_epi32(r) : _mm_cvtepi16_epi32(r));
	} else {
		M t = sgn ? x : _mm_min_epu16(x, _mm_set1_epi16(0xff));
		r = uns ? _mm_packus_epi16(t, t) : _mm_packs_epi16(t, t);
		*bad = _mm_xor_si128(x, uns ? _mm_cvtepu8_epi16(r) : _mm_cvtepi8_epi16(r));
	}
	return r;
}
INL int fin_narrow(C *c, unsigned rd, M r, unsigned sz, int sc, unsigned q)
{
	if (q && !sc)
		return fin(c, rd, _mm_unpacklo_epi64(vr(c, rd), r), 4);
	return fin(c, rd, r, sc ? sz : 3);
}
INL M clz_(M x, unsigned sz)
{
	const M nl = _mm_set1_epi8(15);
	const M hi = _mm_setr_epi8(8, 3, 2, 2, 1, 1, 1, 1, 0, 0, 0, 0, 0, 0, 0, 0), lo = _mm_setr_epi8(8, 7, 6, 6, 5, 5, 5, 5, 4, 4, 4, 4, 4, 4, 4, 4);
	M r = _mm_min_epu8(_mm_shuffle_epi8(hi, _mm_and_si128(_mm_srli_epi16(x, 4), nl)), _mm_shuffle_epi8(lo, _mm_and_si128(x, nl)));
	if (sz >= 1) { /* 上の半分が全部 0 なら、下の半分の数を足す */
		M h = _mm_srli_epi16(r, 8), l = _mm_and_si128(r, _mm_set1_epi16(0xff));
		r = _mm_add_epi16(h, _mm_and_si128(l, _mm_cmpeq_epi16(h, _mm_set1_epi16(8))));
	}
	if (sz >= 2) {
		M h = _mm_srli_epi32(r, 16), l = _mm_and_si128(r, _mm_set1_epi32(0xffff));
		r = _mm_add_epi32(h, _mm_and_si128(l, _mm_cmpeq_epi32(h, _mm_set1_epi32(16))));
	}
	return r;
}
__attribute__((target("gfni"))) NOINL int f_rbit_ni(C *c, unsigned rd, M x, unsigned k)
{
	return fin(c, rd, _mm_gf2p8affine_epi64_epi8(x, _mm_set1_epi64x((i64)0x8040201008040201ull), 0), k);
}
NOINL int f_misc(C *c, u32 i, int sc, unsigned have)
{
	unsigned rd = BITS(i, 4, 0), op = BITS(i, 16, 12), sz = BITS(i, 23, 22), q = BIT(i, 30), k = sc ? sz : 3 + q;
	int u = BIT(i, 29);
	M x = vr(c, BITS(i, 9, 5)), r, bad;
	if (op == 0x12 || op == 0x14) { /* SQXTUN、SQXTN、UQXTN */
		if (sz == 3 || (op == 0x12 && !u))
			return 0;
		if (sc)
			x = _mm_and_si128(x, msk(sz + 1));
		r = qxtn_(x, sz, op == 0x12 || !u, u, &bad);
		qc(c, bad);
		return fin_narrow(c, rd, r, sz, sc, q);
	}
	if (!sc && sz == 3 && !q)
		return 0;
	x = _mm_and_si128(x, msk(k));
	switch (op) {
	case 0x02: case 0x06: /* ADDLP、ADALP */
		if (sc || sz == 3)
			return 0;
		if (sz == 0)
			r = u ? _mm_maddubs_epi16(x, _mm_set1_epi8(1)) : _mm_maddubs_epi16(_mm_set1_epi8(1), x);
		else if (sz == 1)
			r = u ? _mm_add_epi32(_mm_srli_epi32(x, 16), _mm_and_si128(x, _mm_set1_epi32(0xffff))) : _mm_madd_epi16(x, _mm_set1_epi16(1));
		else
			r = u ? _mm_add_epi64(_mm_srli_epi64(x, 32), _mm_and_si128(x, _mm_set1_epi64x(0xffffffff)))
			      : _mm_add_epi64(_mm_cvtepi32_epi64(_mm_shuffle_epi32(x, 0x08)), _mm_cvtepi32_epi64(_mm_shuffle_epi32(x, 0x0d)));
		if (op == 6)
			r = add_(r, vr(c, rd), sz + 1);
		break;
	case 0x04: /* CLS、CLZ */
		if (sc || sz == 3)
			return 0;
		r = clz_(u ? x : _mm_xor_si128(x, neg_(x, sz)), sz);
		if (!u)
			r = add_(r, ones_(), sz);
		break;
	case 0x05: /* RBIT */
		if (sc || !u || sz != 1)
			return 0;
		if (have & FF_GFNI)
			return f_rbit_ni(c, rd, x, k);
		{
			const M nl = _mm_set1_epi8(15), t = _mm_setr_epi8(0, 8, 4, 12, 2, 10, 6, 14, 1, 9, 5, 13, 3, 11, 7, 15);
			M l = _mm_shuffle_epi8(t, _mm_and_si128(x, nl)), h = _mm_shuffle_epi8(t, _mm_and_si128(_mm_srli_epi16(x, 4), nl));
			r = _mm_or_si128(_mm_slli_epi16(l, 4), h);
		}
		break;
	case 0x07: { /* SQABS、SQNEG */
		M s = u ? ones_() : neg_(x, sz);
		bad = eq_(x, smin_(sz), sz);
		r = _mm_xor_si128(sub_(_mm_xor_si128(x, s), s, sz), bad);
		qc(c, bad);
		break;
	}
	case 0x0b: { /* ABS、NEG */
		if (sc && sz != 3)
			return 0;
		M s = u ? ones_() : neg_(x, sz);
		r = sub_(_mm_xor_si128(x, s), s, sz);
		break;
	}
	default: return 0;
	}
	return fin(c, rd, r, k);
}

/* いちばん近い整数へ。5 つの向き (RND_*) と、6 は今の向き */
#define RND_CUR 6
#define DEF_RINT(NAME, T, P, S)                                                                                                      \
	INL T NAME(T x, unsigned mode)                                                                                               \
	{                                                                                                                            \
		switch (mode) {                                                                                                      \
		case RND_N: return P##_round_##S(x, _MM_FROUND_TO_NEAREST_INT | _MM_FROUND_NO_EXC);                                  \
		case RND_P: return P##_round_##S(x, _MM_FROUND_TO_POS_INF | _MM_FROUND_NO_EXC);                                      \
		case RND_M: return P##_round_##S(x, _MM_FROUND_TO_NEG_INF | _MM_FROUND_NO_EXC);                                      \
		case RND_CUR: return P##_round_##S(x, _MM_FROUND_CUR_DIRECTION | _MM_FROUND_NO_EXC);                                 \
		}                                                                                                                    \
		T r = P##_round_##S(x, _MM_FROUND_TO_ZERO | _MM_FROUND_NO_EXC);                                                      \
		if (mode != RND_A)                                                                                                   \
			return r;                                                                                                    \
		const T sg = P##_set1_##S(-0.0f);                                                                                    \
		T up = P##_cmp_##S(P##_andnot_##S(sg, P##_sub_##S(x, r)), P##_set1_##S(0.5f), _CMP_GE_OQ); /* ちょうど半分は外へ */ \
		return P##_or_##S(P##_add_##S(r, P##_and_##S(up, P##_or_##S(P##_and_##S(sg, x), P##_set1_##S(1.0f)))), P##_and_##S(sg, x)); \
	}
DEF_RINT(rint_ps, __m128, _mm, ps)
DEF_RINT(rint_pd, __m128d, _mm, pd)
DEF_RINT(rint_ph, __m256, _mm256, ps)

/* 整数にした単精度 → 32 ビットの整数。範囲の外は飽和、NaN は 0 (どちらも IOC) */
INL M toint_ps(C *c, __m128 r, int uns)
{
	const __m128 h = _mm_set1_ps(0x1p31f);
	M v;
	__m128 bad = _mm_cmp_ps(r, r, _CMP_UNORD_Q);
	if (uns) {
		__m128 big = _mm_cmp_ps(r, h, _CMP_GE_OQ), over = _mm_cmp_ps(r, _mm_set1_ps(0x1p32f), _CMP_GE_OQ), neg = _mm_cmp_ps(r, _mm_setzero_ps(), _CMP_LT_OQ);
		v = _mm_cvttps_epi32(_mm_sub_ps(r, _mm_and_ps(big, h)));
		v = _mm_xor_si128(v, _mm_slli_epi32(_mm_castps_si128(big), 31));
		v = _mm_andnot_si128(_mm_castps_si128(_mm_or_ps(neg, bad)), _mm_or_si128(v, _mm_castps_si128(over)));
		bad = _mm_or_ps(bad, _mm_or_ps(over, neg));
	} else {
		__m128 over = _mm_cmp_ps(r, h, _CMP_GE_OQ);
		v = _mm_andnot_si128(_mm_castps_si128(bad), _mm_xor_si128(_mm_cvttps_epi32(r), _mm_castps_si128(over)));
		bad = _mm_or_ps(bad, _mm_or_ps(over, _mm_cmp_ps(r, _mm_set1_ps(-0x1p31f), _CMP_LT_OQ)));
	}
	if (_mm_movemask_ps(bad))
		c->fpsr |= FPSR_IOC;
	return v;
}
INL M toint_ph(C *c, __m256 r, int uns)
{
	const __m256 hi = _mm256_set1_ps(uns ? 65535.0f : 32767.0f), lo = _mm256_set1_ps(uns ? 0.0f : -32768.0f);
	__m256 t = _mm256_max_ps(_mm256_min_ps(r, hi), lo); /* NaN は、min が hi にする。下で 0 に */
	__m256 nan = _mm256_cmp_ps(r, r, _CMP_UNORD_Q);
	if (_mm256_movemask_ps(_mm256_cmp_ps(t, r, _CMP_NEQ_UQ)))
		c->fpsr |= FPSR_IOC;
	MM v = _mm256_andnot_si256(_mm256_castps_si256(nan), _mm256_cvttps_epi32(t));
	return uns ? _mm_packus_epi32(lo256(v), hi256(v)) : _mm_packs_epi32(lo256(v), hi256(v));
}
/* 倍精度は AVX2 にまとめての変換が無いので 1 つずつ。範囲の外は渡す */
INL int toint_pd(__m128d r, int uns, M *v)
{
	i64 a = _mm_cvttsd_si64(r), b = _mm_cvttsd_si64(_mm_unpackhi_pd(r, r));
	if (uns ? (a | b) < 0 : a == INT64_MIN || b == INT64_MIN)
		return 0;
	*v = _mm_set_epi64x(b, a);
	return 1;
}
NOINL int f_toint(C *c, unsigned rd, M x, unsigned fs, unsigned k, unsigned mode, int uns, unsigned fb)
{
	if (fs == 2) {
		__m128 a = _mm_castsi128_ps(x);
		if (fb) /* 2 の累乗を掛けるだけなので、丸まらない */
			a = _mm_mul_ps(a, _mm_castsi128_ps(_mm_set1_epi32((i32)((127 + fb) << 23))));
		return fin(c, rd, toint_ps(c, rint_ps(a, mode), uns), k);
	}
	if (fs == 1) {
		__m256 a = _mm256_cvtph_ps(x);
		if (fb)
			a = _mm256_mul_ps(a, _mm256_set1_ps(as_f((127 + fb) << 23)));
		return fin(c, rd, toint_ph(c, rint_ph(a, mode), uns), k);
	}
	__m128d a = _mm_castsi128_pd(x);
	if (fb)
		a = _mm_mul_pd(a, _mm_castsi128_pd(_mm_set1_epi64x((i64)((u64)(1023 + fb) << 52))));
	M v;
	return toint_pd(rint_pd(a, mode), uns, &v) ? fin(c, rd, v, k) : 0;
}
NOINL int f_fromint(C *c, unsigned rd, M x, unsigned fs, unsigned k, int uns, unsigned fb)
{
	const M nosign = _mm_srli_epi64(ones_(), 1);
	if (fs == 2) {
		__m128 r;
		if (uns) { /* 倍精度で正確に作ってから、1 回だけ丸める。0 は、下への丸めで -0 になるので符号を消す */
			__m256d t = _mm256_add_pd(_mm256_cvtepi32_pd(_mm_xor_si128(x, smin_(2))), _mm256_set1_pd(0x1p31));
			r = _mm_andnot_ps(_mm_set1_ps(-0.0f), _mm256_cvtpd_ps(t));
		} else {
			r = _mm_cvtepi32_ps(x);
		}
		if (fb)
			r = _mm_mul_ps(r, _mm_castsi128_ps(_mm_set1_epi32((i32)((127 - fb) << 23))));
		return fin(c, rd, _mm_castps_si128(r), k);
	}
	if (fs == 1) {
		__m256 r = _mm256_cvtepi32_ps(uns ? _mm256_cvtepu16_epi32(x) : _mm256_cvtepi16_epi32(x));
		if (fb)
			r = _mm256_mul_ps(r, _mm256_set1_ps(as_f((127 - fb) << 23)));
		return fin(c, rd, to_ph(r), k);
	}
	__m128d r;
	if (uns) { /* 上と下の 32 ビットを 2^84 と 2^52 の仮数に置く。丸まるのは最後の足し算だけ */
		__m128d h = _mm_castsi128_pd(_mm_or_si128(_mm_srli_epi64(x, 32), _mm_set1_epi64x(0x4530000000000000)));
		__m128d l = _mm_castsi128_pd(_mm_blend_epi16(x, _mm_set1_epi64x(0x4330000000000000), 0xcc));
		r = _mm_add_pd(_mm_sub_pd(h, _mm_set1_pd(0x1p84 + 0x1p52)), l);
		r = _mm_and_pd(r, _mm_castsi128_pd(nosign));
	} else {
		__m128d z = _mm_setzero_pd();
		r = _mm_unpacklo_pd(_mm_cvtsi64_sd(z, _mm_cvtsi128_si64(x)), _mm_cvtsi64_sd(z, _mm_extract_epi64(x, 1)));
	}
	if (fb)
		r = _mm_mul_pd(r, _mm_castsi128_pd(_mm_set1_epi64x((i64)((u64)(1023 - fb) << 52))));
	return fin(c, rd, _mm_castpd_si128(r), k);
}
/* FRECPE、FRSQRTE: ふつうの数で、答えもふつうの数になるものだけ */
NOINL int f_estimate(C *c, unsigned rd, M x, unsigned fs, unsigned k, int rsqrt)
{
	const u8 *tab = rsqrt ? est_rsqrt : est_recip;
	const unsigned im = rsqrt ? 511 : 255;
	M pad = _mm_andnot_si128(msk(k), fs == 2 ? _mm_set1_epi32(0x3f800000) : _mm_set1_epi64x(0x3ff0000000000000)), r;
	x = _mm_or_si128(x, pad);
	if (fs == 2) {
		M e = _mm_and_si128(_mm_srli_epi32(x, 23), _mm_set1_epi32(rsqrt ? 0x1ff : 0xff)); /* 平方根は符号も (負なら範囲の外) */
		M t = _mm_sub_epi32(e, _mm_set1_epi32(1));
		if (!_mm_test_all_ones(_mm_cmpeq_epi32(_mm_min_epu32(t, _mm_set1_epi32(rsqrt ? 253 : 251)), t)))
			return 0;
		M ix = _mm_srli_epi32(x, 15);
		u64 a = (u64)_mm_cvtsi128_si64(ix), b = (u64)_mm_extract_epi64(ix, 1);
		r = _mm_insert_epi32(_mm_cvtsi32_si128(tab[a & im]), tab[a >> 32 & im], 1);
		r = _mm_insert_epi32(_mm_insert_epi32(r, tab[b & im], 2), tab[b >> 32 & im], 3);
		M re = rsqrt ? _mm_srli_epi32(_mm_sub_epi32(_mm_set1_epi32(380), e), 1) : _mm_sub_epi32(_mm_set1_epi32(253), e);
		r = _mm_or_si128(_mm_slli_epi32(r, 15), _mm_or_si128(_mm_slli_epi32(re, 23), _mm_and_si128(x, _mm_set1_epi32((i32)0x80000000))));
	} else {
		u64 v[2] = {(u64)_mm_cvtsi128_si64(x), (u64)_mm_extract_epi64(x, 1)};
		for (int j = 0; j < 2; j++) {
			unsigned e = (unsigned)(v[j] >> 52) & (rsqrt ? 0xfff : 0x7ff);
			if (e - 1 > (rsqrt ? 2045u : 2043u))
				return 0;
			v[j] = (v[j] & 1ull << 63) | (u64)(rsqrt ? (3068 - e) / 2 : 2045 - e) << 52 | (u64)tab[v[j] >> 44 & im] << 44;
		}
		r = _mm_set_epi64x((i64)v[1], (i64)v[0]);
	}
	return fin(c, rd, r, k);
}
/* 単精度と半精度の変換 (4 つまで)。to_half でなければ、x は下に寄せた半精度 */
NOINL int f_cvt_half(C *c, unsigned rd, M x, int to_half, int sc, unsigned q)
{
	if (!mx_ok(c))
		return 0;
	if (sc)
		x = _mm_and_si128(x, msk(to_half ? 2 : 1));
	__m128 a = to_half ? _mm_castsi128_ps(x) : _mm_cvtph_ps(x);
	if (_mm_movemask_ps(_mm_cmp_ps(a, a, _CMP_UNORD_Q)))
		return 0;
	if (!to_half)
		return fin(c, rd, _mm_castps_si128(a), sc ? 2 : 4);
	return fin_narrow(c, rd, _mm_cvtps_ph(a, _MM_FROUND_CUR_DIRECTION), 1, sc, q);
}
NOINL int f_cvt_half_v(C *c, u32 i, int to_half)
{
	unsigned q = BIT(i, 30);
	M x = vr(c, BITS(i, 9, 5));
	return f_cvt_half(c, BITS(i, 4, 0), !to_half && q ? _mm_unpackhi_epi64(x, x) : x, to_half, 0, q);
}
NOINL int f_fpmisc(C *c, u32 i, unsigned fs, int sc)
{
	unsigned rd = BITS(i, 4, 0), q = BIT(i, 30), op = BITS(i, 16, 12), k = sc ? fs : 3 + q, key = K((u32)BIT(i, 29), (u32)BIT(i, 23), op);
	if ((!sc && fs == 3 && !q) || (sc && (op == 0x0f || op == 0x18 || op == 0x19 || op >= 0x1e)) || !mx_ok(c))
		return 0;
	M x = vrk(c, BITS(i, 9, 5), k);
	const M sg = smin_(fs);
	unsigned mode;
	switch (key) {
	case K(0, 0, 0x18): mode = RND_N; goto rint;
	case K(0, 0, 0x19): mode = RND_M; goto rint;
	case K(0, 1, 0x18): mode = RND_P; goto rint;
	case K(0, 1, 0x19): mode = RND_Z; goto rint;
	case K(1, 0, 0x18): mode = RND_A; goto rint;
	case K(1, 0, 0x19): case K(1, 1, 0x19): mode = RND_CUR; goto rint;
	case K(0, 0, 0x1a): case K(1, 0, 0x1a): return f_toint(c, rd, x, fs, k, RND_N, (int)(key >> 6), 0);
	case K(0, 0, 0x1b): case K(1, 0, 0x1b): return f_toint(c, rd, x, fs, k, RND_M, (int)(key >> 6), 0);
	case K(0, 0, 0x1c): case K(1, 0, 0x1c): return f_toint(c, rd, x, fs, k, RND_A, (int)(key >> 6), 0);
	case K(0, 1, 0x1a): case K(1, 1, 0x1a): return f_toint(c, rd, x, fs, k, RND_P, (int)(key >> 6), 0);
	case K(0, 1, 0x1b): case K(1, 1, 0x1b): return f_toint(c, rd, x, fs, k, RND_Z, (int)(key >> 6), 0);
	case K(0, 0, 0x1d): case K(1, 0, 0x1d): return f_fromint(c, rd, x, fs, k, (int)(key >> 6), 0);
	case K(0, 1, 0x0c): return fp3(c, rd, FCODE(0x1c, 1, 1), fs, x, zero_(), x, k);
	case K(0, 1, 0x0d): return fp3(c, rd, FCODE(0x1c, 0, 0), fs, x, zero_(), x, k);
	case K(0, 1, 0x0e): return fp3(c, rd, FCODE(0x1c, 1, 1), fs, zero_(), x, x, k);
	case K(1, 1, 0x0c): return fp3(c, rd, FCODE(0x1c, 1, 0), fs, x, zero_(), x, k);
	case K(1, 1, 0x0d): return fp3(c, rd, FCODE(0x1c, 1, 0), fs, zero_(), x, x, k);
	case K(0, 1, 0x0f): return fin(c, rd, _mm_andnot_si128(sg, x), k);
	case K(1, 1, 0x0f): return fin(c, rd, _mm_xor_si128(sg, x), k);
	case K(0, 1, 0x1d): case K(1, 1, 0x1d): return fs == 1 ? 0 : f_estimate(c, rd, x, fs, k, (int)(key >> 6));
	case K(1, 1, 0x1f): /* FSQRT。FZ の時の負の非正規化数は、元のコードだと無効な計算になる (x86 は -0) */
		if (c->fpcr >> 24 & 1)
			return 0;
		mode = 7;
		goto rint;
	default: return 0;
	}
rint:
	if (fs == 1) {
		__m256 a = _mm256_cvtph_ps(x), r = mode == 7 ? _mm256_sqrt_ps(a) : rint_ph(a, mode);
		return nan_ps8(r) ? 0 : fin(c, rd, to_ph(r), k);
	}
	if (fs == 2) {
		__m128 a = _mm_castsi128_ps(x), r = mode == 7 ? _mm_sqrt_ps(a) : rint_ps(a, mode);
		return _mm_movemask_ps(_mm_cmp_ps(r, r, _CMP_UNORD_Q)) ? 0 : fin(c, rd, _mm_castps_si128(r), k);
	}
	__m128d a = _mm_castsi128_pd(x), r = mode == 7 ? _mm_sqrt_pd(a) : rint_pd(a, mode);
	return _mm_movemask_pd(_mm_cmp_pd(r, r, _CMP_UNORD_Q)) ? 0 : fin(c, rd, _mm_castpd_si128(r), k);
}

/* --- 全体を 1 つに --- */
NOINL int f_across(C *c, u32 i, int sc)
{
	unsigned rd = BITS(i, 4, 0), op = BITS(i, 16, 12), sz = BITS(i, 23, 22), q = BIT(i, 30);
	int u = BIT(i, 29);
	M x = vr(c, BITS(i, 9, 5));
	if (op == 0x0c || op == 0x0f || (sc && op == 0x0d)) {
		unsigned fs = u ? (sz & 1) + 2 : 1, a = sz >> 1;
		if ((!u && (sz & 1)) || (!sc && u && (fs == 3 || !q)) || (op == 0x0d && a))
			return 0;
		unsigned code = op == 0x0d ? FCODE(0x1a, 0, 0) : op == 0x0c ? FCODE(0x18, 0, a) : FCODE(0x1e, 0, a);
		if (sc) { /* 下の 2 つ */
			M y = fs == 3 ? _mm_unpackhi_epi64(x, x) : fs == 2 ? _mm_srli_epi64(x, 32) : _mm_srli_epi32(x, 16);
			x = _mm_and_si128(x, msk(fs));
			return fp3(c, rd, code, fs, x, _mm_and_si128(y, msk(fs)), x, fs);
		}
		if (!mx_ok(c))
			return 0;
		const int fz = c->fpcr >> 24 & 1;
		__m128 r;
		if (fs == 1) {
			__m128 y = _mm_cvtph_ps(q ? _mm_unpackhi_epi64(x, x) : x);
			if (!fp3_ps(code, _mm_cvtph_ps(x), y, y, 0, &r))
				return 0;
		} else {
			r = _mm_castsi128_ps(x);
			if (_mm_movemask_ps(_mm_cmp_ps(r, r, _CMP_UNORD_Q)))
				return 0;
		}
		if (!fp3_ps(code, r, _mm_movehl_ps(r, r), r, fs == 2 && fz, &r) || !fp3_ps(code, r, _mm_movehdup_ps(r), r, fs == 2 && fz, &r))
			return 0;
		return fin(c, rd, fs == 1 ? _mm_cvtps_ph(r, _MM_FROUND_CUR_DIRECTION) : _mm_castps_si128(r), fs);
	}
	if (op != 3 || sc || sz == 3 || (sz == 2 && !q))
		return 0;
	/* SADDLV、UADDLV */
	x = _mm_and_si128(x, msk(3 + q));
	if (sz == 0) {
		M s = _mm_sad_epu8(u ? x : _mm_xor_si128(x, _mm_and_si128(smin_(0), msk(3 + q))), zero_());
		s = _mm_add_epi32(s, _mm_unpackhi_epi64(s, s));
		return fin(c, rd, u ? s : _mm_sub_epi32(s, cnt(q ? 2048 : 1024)), 1);
	}
	if (sz == 1) {
		M s = u ? _mm_add_epi32(_mm_srli_epi32(x, 16), _mm_and_si128(x, _mm_set1_epi32(0xffff))) : _mm_madd_epi16(x, _mm_set1_epi16(1));
		s = _mm_add_epi32(s, _mm_shuffle_epi32(s, 0x4e));
		return fin(c, rd, _mm_add_epi32(s, _mm_shuffle_epi32(s, 0xb1)), 2);
	}
	M a = u ? _mm_unpacklo_epi32(x, zero_()) : _mm_cvtepi32_epi64(x), b = u ? _mm_unpackhi_epi32(x, zero_()) : _mm_cvtepi32_epi64(_mm_unpackhi_epi64(x, x));
	a = _mm_add_epi64(a, b);
	return fin(c, rd, _mm_add_epi64(a, _mm_unpackhi_epi64(a, a)), 3);
}

/* --- 即値のシフト --- */
NOINL int f_shift(C *c, u32 i, int sc)
{
	unsigned rd = BITS(i, 4, 0), op = BITS(i, 15, 11), immhb = BITS(i, 22, 16), q = BIT(i, 30);
	int u = BIT(i, 29);
	unsigned sz = 31 - (unsigned)__builtin_clz(immhb >> 3), bits = 8u << sz, k = sc ? sz : 3 + q;
	unsigned rs = 2 * bits - immhb, ls = immhb - bits;
	M x = vr(c, BITS(i, 9, 5)), r, bad = zero_();
	if (op >= 0x10 && op <= 0x13) {
		int su = op < 0x12;
		if (sz == 3 || (su && !u))
			return 0;
		if (sc)
			x = _mm_and_si128(x, msk(sz + 1));
		const int uin = !su && u;
		r = op & 1 ? rsr_(x, rs, sz + 1, uin) : uin ? srl_(x, rs, sz + 1) : sra_(x, rs, sz + 1);
		r = qxtn_(r, sz, !uin, su || u, &bad);
		qc(c, bad);
		return fin_narrow(c, rd, r, sz, sc, q);
	}
	if (!sc && sz == 3 && !q)
		return 0;
	x = _mm_and_si128(x, msk(k));
	if (op == 0x1c || op == 0x1f) {
		if (sz == 0 || !mx_ok(c))
			return 0;
		return op == 0x1c ? f_fromint(c, rd, x, sz, k, u, rs) : f_toint(c, rd, x, sz, k, RND_Z, u, rs);
	}
	if (sc && sz != 3 && op != 0x0c && op != 0x0e)
		return 0;
	switch (op) {
	case 0x00: case 0x02: r = u ? srl_(x, rs, sz) : sra_(x, rs, sz); break;
	case 0x04: case 0x06: r = rsr_(x, rs, sz, u); break;
	case 0x08: {
		if (!u)
			return 0;
		M m = srl_(ones_(), rs, sz);
		return fin(c, rd, _mm_or_si128(_mm_andnot_si128(m, vr(c, rd)), srl_(x, rs, sz)), k);
	}
	case 0x0a:
		r = sll_(x, ls, sz);
		if (u)
			r = _mm_or_si128(r, _mm_andnot_si128(sll_(ones_(), ls, sz), vr(c, rd)));
		break;
	case 0x0c: case 0x0e: { /* SQSHLU、SQSHL、UQSHL: 戻して同じにならなければ、あふれている */
		if (op == 0x0c && !u)
			return 0;
		M s = u && op == 0x0e ? zero_() : neg_(x, sz), lim, back;
		r = sll_(x, ls, sz);
		if (u) { /* 答えは符号なし。SQSHLU の負の数は 0 */
			back = srl_(r, ls, sz);
			lim = _mm_xor_si128(s, ones_());
			bad = _mm_or_si128(s, _mm_xor_si128(eq_(back, x, sz), ones_()));
		} else {
			back = sra_(r, ls, sz);
			lim = _mm_xor_si128(s, _mm_xor_si128(smin_(sz), ones_()));
			bad = _mm_xor_si128(eq_(back, x, sz), ones_());
		}
		r = bsel(r, lim, bad);
		qc(c, bad);
		break;
	}
	default: return 0;
	}
	if (op == 2 || op == 6)
		r = add_(r, vr(c, rd), sz);
	return fin(c, rd, r, k);
}

/* --- 要素を掛ける --- */
NOINL int f_elem(C *c, u32 i, int sc, unsigned have)
{
	unsigned rd = BITS(i, 4, 0), sz = BITS(i, 23, 22), op = BITS(i, 15, 12), q = BIT(i, 30);
	unsigned L = BIT(i, 21), Mb = BIT(i, 20), H = BIT(i, 11), rm4 = BITS(i, 19, 16), rm = Mb << 4 | rm4, k = sc ? sz : 3 + q;
	int u = BIT(i, 29);
	unsigned key = (unsigned)u << 4 | op;
	M x = vr(c, BITS(i, 9, 5));
	switch (key) {
	case 0x01: case 0x05: case 0x09: case 0x19: {
		unsigned fs = sz ? sz : 1;
		M y;
		if (sz == 1 || (sz == 3 && (L || (!q && !sc))))
			return 0;
		y = sz == 0 ? dupe(&c->v[rm4], 1, H << 2 | L << 1 | Mb) : sz == 2 ? dupe(&c->v[rm], 2, H << 1 | L) : dupe(&c->v[rm], 3, H);
		k = sc ? fs : 3 + q;
		return fp3(c, rd, op == 9 ? FCODE(0x1b, !u, 0) : FCODE(0x19, 0, op == 5), fs, _mm_and_si128(x, msk(k)), _mm_and_si128(y, msk(k)), vrk(c, rd, k), k);
	}
	case 0x0e: case 0x1e:
		if (sc || sz != 2)
			return 0;
		x = _mm_and_si128(x, msk(k));
		return have & FF_DOT ? f_dot_ni(c, rd, x, dupe(&c->v[rm], 2, H << 1 | L), k, u) : f_dot(c, rd, x, dupe(&c->v[rm], 2, H << 1 | L), k, u);
	case 0x00: case 0x04: case 0x18: case 0x1c:
		if (sz != 2 || sc)
			return 0;
		if (u)
			x = q ? _mm_unpackhi_epi64(x, x) : _mm_srli_epi64(x, 32);
		return f_fmlal(c, rd, x, dupe(&c->v[rm4], 1, H << 2 | L << 1 | Mb), k, (op & 4) != 0);
	}
	if (u && !sc && (op & 9) == 1) { /* FCMLA */
		if ((sz != 1 && sz != 2) || (sz == 2 ? L || !q : H && !q))
			return 0;
		const V *v = &c->v[rm];
		M y = sz == 1 ? _mm_set1_epi32((i32)v->s[H << 1 | L]) : _mm_set1_epi64x((i64)v->d[H]);
		return f_fcmla(c, rd, _mm_and_si128(x, msk(k)), _mm_and_si128(y, msk(k)), sz, k, op >> 1 & 3);
	}
	if (sz != 1 && sz != 2)
		return 0;
	M y = sz == 1 ? dupe(&c->v[rm4], 1, H << 2 | L << 1 | Mb) : dupe(&c->v[rm], 2, H << 1 | L), bad;
	switch (key) {
	case 0x0c: case 0x0d: {
		M r = dmulh_(_mm_and_si128(x, msk(k)), y, sz, key == 0x0d, &bad);
		qc(c, bad);
		return fin(c, rd, r, k);
	}
	case 0x1d: case 0x1f: return f_rdmla(c, rd, vrk(c, rd, k), _mm_and_si128(x, msk(k)), y, sz, k, key == 0x1f);
	case 0x03: case 0x07: case 0x0b:
		x = sc ? _mm_and_si128(x, msk(sz)) : q ? _mm_unpackhi_epi64(x, x) : x;
		return f_qdmull(c, rd, x, y, sz, sc ? sz + 1 : 4, op == 11 ? 1 : op == 3 ? 2 : 3);
	}
	return 0;
}

/* --- TBX --- */
NOINL int f_tbx(C *c, u32 i)
{
	unsigned rd = BITS(i, 4, 0), rn = BITS(i, 9, 5), regs = BITS(i, 14, 13) + 1;
	M y = vr(c, BITS(i, 20, 16)), t = y, r = zero_(), in = _mm_cmpeq_epi8(_mm_min_epu8(y, _mm_set1_epi8((char)(regs * 16 - 1))), y);
	for (unsigned j = 0; j < regs; j++) { /* 16 以上の番号は最上位のビットが立ち、pshufb が 0 にする */
		r = _mm_or_si128(r, _mm_shuffle_epi8(vr(c, (rn + j) & 31), _mm_adds_epu8(t, _mm_set1_epi8(0x70))));
		t = _mm_sub_epi8(t, _mm_set1_epi8(16));
	}
	return fin(c, rd, bsel(vr(c, rd), r, in), 3 + BIT(i, 30));
}

/* --- 暗号 --- */
/* SHA1C、SHA1P、SHA1M。x86 は a を上のレーンに置き、段の定数を自分で足す (arm の Vm は足した後なので、先に引く) */
__attribute__((target("sha"))) NOINL int f_sha1(C *c, u32 i)
{
	unsigned rd = BITS(i, 4, 0), op = BITS(i, 14, 12);
	static const u32 kk[3] = {0x5a827999, 0x6ed9eba1, 0x8f1bbcdc};
	M d = _mm_shuffle_epi32(vr(c, rd), 0x1b), w = _mm_sub_epi32(vr(c, BITS(i, 20, 16)), _mm_set1_epi32((i32)kk[op]));
	w = _mm_shuffle_epi32(_mm_add_epi32(w, _mm_and_si128(vr(c, BITS(i, 9, 5)), msk(2))), 0x1b);
	d = op == 0 ? _mm_sha1rnds4_epu32(d, w, 0) : op == 1 ? _mm_sha1rnds4_epu32(d, w, 1) : _mm_sha1rnds4_epu32(d, w, 2);
	return fin(c, rd, _mm_shuffle_epi32(d, 0x1b), 4);
}
NOINL int f_sha_three(C *c, u32 i, unsigned have)
{
	unsigned rd = BITS(i, 4, 0), op = BITS(i, 14, 12);
	if (op < 3)
		return have & FF_SHA ? f_sha1(c, i) : 0;
	if (op != 3)
		return 0;
	M d = vr(c, rd); /* SHA1SU0 */
	return fin(c, rd, _mm_xor_si128(_mm_xor_si128(d, vr(c, BITS(i, 20, 16))), _mm_alignr_epi8(vr(c, BITS(i, 9, 5)), d, 8)), 4);
}
NOINL int f_sha_two(C *c, u32 i)
{
	unsigned rd = BITS(i, 4, 0), op = BITS(i, 16, 12);
	M n = vr(c, BITS(i, 9, 5));
	if (op == 0) /* SHA1H */
		return fin(c, rd, _mm_or_si128(_mm_slli_epi32(n, 30), _mm_srli_epi32(n, 2)), 2);
	if (op != 1)
		return 0;
	M t = _mm_xor_si128(vr(c, rd), _mm_srli_si128(n, 4)); /* SHA1SU1 */
	M r = _mm_or_si128(_mm_slli_epi32(t, 1), _mm_srli_epi32(t, 31));
	t = _mm_slli_si128(t, 12); /* 4 つ目には、1 つ目を 2 ビット回したものも */
	return fin(c, rd, _mm_xor_si128(r, _mm_or_si128(_mm_slli_epi32(t, 2), _mm_srli_epi32(t, 30))), 4);
}
/*
 * SHA512H と H2 を、2 段をまとめて進める vsha512rnds2 で。H は a、b、c、d を 0 にすると、新しい b が 1 段目の T1、新しい e が 2 段目の T1 になる。
 * H2 は e〜h を 0、d を -(1 段目の T1) にすると、e が 0 のままなので、新しい a と b が 2 つの答えになる
 */
__attribute__((target("sha512"))) NOINL int f_sha512(C *c, u32 i)
{
	unsigned rd = BITS(i, 4, 0), op = BITS(i, 11, 10);
	M d = vr(c, rd), n = vr(c, BITS(i, 9, 5)), m = vr(c, BITS(i, 20, 16)), z = zero_();
	if (BITS(i, 23, 21) == 6) /* SHA512SU0 */
		return fin(c, rd, lo256(_mm256_sha512msg1_epi64(_mm256_inserti128_si256(_mm256_castsi128_si256(d), n, 1), z)), 4);
	if (op == 2) /* SHA512SU1 */
		return fin(c, rd, lo256(_mm256_sha512msg2_epi64(_mm256_castsi128_si256(_mm_add_epi64(d, m)), _mm256_inserti128_si256(_mm256_castsi128_si256(z), n, 1))), 4);
	/* x86 の並び (下のレーンから): cdgh は h g d c、abef は f e b a。足す値は 1 段目が下 */
	M wk = _mm_shuffle_epi32(d, 0x4e);
	MM cdgh, abef;
	if (op == 0) { /* n = {f, g}、m = {d, e}。2 段目の足す値には、もう g が入っているので引いておく */
		M g = _mm_blend_epi16(z, n, 0xf0);
		cdgh = _mm256_set_m128i(_mm_move_epi64(m), g);
		abef = _mm256_set_m128i(z, _mm_unpacklo_epi64(n, _mm_unpackhi_epi64(m, m)));
		MM r = _mm256_sha512rnds2_epi64(cdgh, abef, _mm_sub_epi64(wk, g));
		return fin(c, rd, _mm_unpackhi_epi64(lo256(r), _mm_unpacklo_epi64(hi256(r), hi256(r))), 4);
	}
	cdgh = _mm256_set_m128i(_mm_unpacklo_epi64(_mm_sub_epi64(z, _mm_unpackhi_epi64(d, d)), n), z);
	abef = _mm256_set_m128i(_mm_shuffle_epi32(m, 0x4e), z);
	return fin(c, rd, _mm_shuffle_epi32(hi256(_mm256_sha512rnds2_epi64(cdgh, abef, wk)), 0x4e), 4);
}
NOINL int f_crypto(C *c, u32 i, unsigned have)
{
	unsigned rd = BITS(i, 4, 0);
	M n = vr(c, BITS(i, 9, 5)), m = vr(c, BITS(i, 20, 16));
	const V *vn = &c->v[BITS(i, 9, 5)], *vm = &c->v[BITS(i, 20, 16)], *vd = &c->v[rd];
	u64 r0, r1;
	switch (BITS(i, 23, 21)) {
	case 4: { /* XAR */
		M t = _mm_xor_si128(n, m);
		unsigned s = BITS(i, 15, 10);
		return fin(c, rd, _mm_or_si128(_mm_srl_epi64(t, cnt(s)), _mm_sll_epi64(t, cnt(64 - s))), 4);
	}
	case 3:
		if (BITS(i, 15, 12) != 8)
			return 0;
		if (BITS(i, 11, 10) == 3) /* RAX1 */
			return fin(c, rd, _mm_xor_si128(n, _mm_or_si128(_mm_slli_epi64(m, 1), _mm_srli_epi64(m, 63))), 4);
		if (have & FF_SHA512)
			return f_sha512(c, i);
		switch (BITS(i, 11, 10)) {
		case 0: {
			u64 e = vm->d[1];
			r1 = ((e & (vn->d[0] ^ vn->d[1])) ^ vn->d[1]) + (ror64(e, 14) ^ ror64(e, 18) ^ ror64(e, 41)) + vd->d[1];
			u64 g = r1 + vm->d[0];
			r0 = ((g & (e ^ vn->d[0])) ^ vn->d[0]) + (ror64(g, 14) ^ ror64(g, 18) ^ ror64(g, 41)) + vd->d[0];
			break;
		}
		case 1: {
			u64 a = vm->d[0], b = vm->d[1];
			r1 = (((a ^ b) & (vn->d[0] ^ b)) ^ b) + (ror64(a, 28) ^ ror64(a, 34) ^ ror64(a, 39)) + vd->d[1];
			r0 = (((r1 ^ a) & (b ^ a)) ^ a) + (ror64(r1, 28) ^ ror64(r1, 34) ^ ror64(r1, 39)) + vd->d[0];
			break;
		}
		default:
			r0 = vd->d[0] + S1(vn->d[0]) + vm->d[0];
			r1 = vd->d[1] + S1(vn->d[1]) + vm->d[1];
		}
		break;
	case 6:
		if (BITS(i, 20, 10) != 0x20)
			return 0;
		if (have & FF_SHA512)
			return f_sha512(c, i);
		r0 = vd->d[0] + S0(vd->d[1]);
		r1 = vd->d[1] + S0(vn->d[0]);
		break;
	default: return 0;
	}
	return fin(c, rd, _mm_set_epi64x((i64)r1, (i64)r0), 4); /* 16 バイトで書く (JIT がすぐ 16 バイトで読む) */
}

/* --- スカラーの浮動小数点 --- */
/* 整数のレジスタへ。64 ビットの形で範囲の外なら渡す */
INL int f_toint_x(C *c, unsigned rd, unsigned rn, unsigned sz, unsigned mode, int uns, int sf, unsigned fb)
{
	M x = vr(c, rn);
	__m128d d = sz == 3 ? _mm_castsi128_pd(x) : _mm_cvtss_sd(_mm_setzero_pd(), sz == 2 ? _mm_castsi128_ps(x) : _mm_cvtph_ps(x));
	d = _mm_move_sd(_mm_setzero_pd(), d);
	if (fb)
		d = _mm_mul_sd(d, _mm_castsi128_pd(_mm_cvtsi64_si128((i64)((u64)(1023 + fb) << 52))));
	double r = _mm_cvtsd_f64(rint_pd(d, mode));
	if (sf) {
		if (!(r < 0x1p63 && r >= (uns ? 0.0 : -0x1p63)))
			return 0;
		wx(c, rd, (u64)_mm_cvttsd_si64(_mm_set_sd(r)));
		return 1;
	}
	double hi = uns ? 0x1p32 : 0x1p31, lo = uns ? 0.0 : -0x1p31;
	if (!(r < hi && r >= lo)) {
		if (r != r)
			return 0;
		c->fpsr |= FPSR_IOC;
		r = r < lo ? lo : hi - 1;
	}
	wx(c, rd, (u32)_mm_cvttsd_si64(_mm_set_sd(r)));
	return 1;
}
NOINL int f_scalar(C *c, u32 i)
{
	static const unsigned char szof[4] = {2, 3, 0, 1};
	unsigned rd = BITS(i, 4, 0), rn = BITS(i, 9, 5), rm = BITS(i, 20, 16), sz = szof[BITS(i, 23, 22)];
	int sf = BIT(i, 31);
	if (!sz)
		return 0;
	if (BIT(i, 24)) { /* 半精度の FMADD の仲間 */
		if (sf || sz != 1 || !mx_ok(c))
			return 0;
		M sg = _mm_cvtsi32_si128(0x8000), d = vrk(c, BITS(i, 14, 10), 1), x = vrk(c, rn, 1);
		if (BIT(i, 21))
			d = _mm_xor_si128(d, sg);
		if (BIT(i, 21) != BIT(i, 15))
			x = _mm_xor_si128(x, sg);
		return fp3(c, rd, FCODE(0x19, 0, 0), 1, x, vrk(c, rm, 1), d, 1);
	}
	if (!BIT(i, 21)) {
		unsigned op = BITS(i, 18, 16), fb = 64 - BITS(i, 15, 10);
		if (BITS(i, 20, 19) != 3 || op > 1 || (!sf && fb > 32) || !mx_ok(c))
			return 0;
		return f_toint_x(c, rd, rn, sz, RND_Z, (int)op, sf, fb);
	}
	if (BITS(i, 15, 10) == 0) {
		unsigned rmode = BITS(i, 20, 19), op = BITS(i, 18, 16);
		if ((op > 1 && op != 4 && op != 5) || (op >= 4 && rmode) || !mx_ok(c))
			return 0;
		return f_toint_x(c, rd, rn, sz, op >= 4 ? RND_A : rmode, op & 1, sf, 0);
	}
	if (sf)
		return 0;
	if (BITS(i, 14, 10) == 0x10) {
		unsigned op = BITS(i, 20, 15), mode;
		switch (op) {
		case 3:
			if (c->fpcr >> 24 & 1)
				return 0;
			mode = 7;
			break;
		case 4:
			return sz == 1 ? f_cvt_half(c, rd, vr(c, rn), 0, 1, 0) : 0;
		case 5: { /* 半精度 → 倍精度 */
			if (sz != 1)
				return 0;
			__m128 a = _mm_cvtph_ps(vrk(c, rn, 1));
			if (_mm_movemask_ps(_mm_cmp_ps(a, a, _CMP_UNORD_Q)))
				return 0;
			return fin(c, rd, _mm_castpd_si128(_mm_cvtps_pd(a)), 3);
		}
		case 7: /* 倍精度からは、単精度を通すと 2 回丸まるので渡す */
			return sz == 2 ? f_cvt_half(c, rd, vr(c, rn), 1, 1, 0) : 0;
		case 8: mode = RND_N; break;
		case 9: mode = RND_P; break;
		case 10: mode = RND_M; break;
		case 11: mode = RND_Z; break;
		case 12: mode = RND_A; break;
		case 14: case 15: mode = RND_CUR; break;
		default: return 0;
		}
		if (!mx_ok(c))
			return 0;
		M x = vrk(c, rn, sz);
		if (sz == 3) {
			__m128d a = _mm_castsi128_pd(x), r = mode == 7 ? _mm_sqrt_sd(a, a) : rint_pd(a, mode);
			return _mm_movemask_pd(_mm_cmp_pd(r, r, _CMP_UNORD_Q)) ? 0 : fin(c, rd, _mm_castpd_si128(r), 3);
		}
		__m128 a = sz == 2 ? _mm_castsi128_ps(x) : _mm_cvtph_ps(x), r = mode == 7 ? _mm_sqrt_ss(a) : rint_ps(a, mode);
		if (_mm_movemask_ps(_mm_cmp_ps(r, r, _CMP_UNORD_Q)))
			return 0;
		return fin(c, rd, sz == 2 ? _mm_castps_si128(r) : _mm_cvtps_ph(r, _MM_FROUND_CUR_DIRECTION), sz);
	}
	if (BITS(i, 11, 10) == 2) {
		static const u8 code[8] = {FCODE(0x1b, 1, 0), FCODE(0x1f, 1, 0), FCODE(0x1a, 0, 0), FCODE(0x1a, 0, 1), FCODE(0x1e, 0, 0), FCODE(0x1e, 0, 1), FCODE(0x18, 0, 0), FCODE(0x18, 0, 1)};
		unsigned op = BITS(i, 15, 12);
		if (op > 7)
			return 0;
		M x = vrk(c, rn, sz);
		return fp3(c, rd, code[op], sz, x, vrk(c, rm, sz), x, sz);
	}
	return 0;
}

#pragma GCC pop_options

/* 1 つの命令。答えを出したら 1 */
INL int fast(C *c, u32 i, unsigned have)
{
	int sc = BIT(i, 28);
	if ((i >> 25 & 0xf) == 0xf && !(i >> 29 & 3) && sc)
		return f_scalar(c, i);
	if (BIT(i, 31))
		return i >> 24 == 0xce ? f_crypto(c, i, have) : 0;
	if (sc && !BIT(i, 30))
		return 0;
	if (BIT(i, 24)) {
		if (!BIT(i, 10))
			return f_elem(c, i, sc, have);
		return BIT(i, 23) || !BITS(i, 22, 19) ? 0 : f_shift(c, i, sc);
	}
	unsigned sz = BITS(i, 23, 22), op;
	if (BIT(i, 21)) {
		if (BIT(i, 10)) {
			op = BITS(i, 15, 11);
			if (op < 0x18)
				return f_int3(c, i, sc);
			if (!sc && !(sz & 1) && ((op == 0x1d && !BIT(i, 29)) || (op == 0x19 && BIT(i, 29)))) /* FMLAL、FMLSL */
				return f_fmlal_v(c, i, (int)(sz >> 1));
			return f_fp3(c, i, op, (sz & 1) + 2, sz >> 1, sc);
		}
		if (!BIT(i, 11))
			return f_diff(c, i, sc);
		op = BITS(i, 16, 12);
		switch (BITS(i, 20, 17)) {
		case 0:
			if (op == 0x16 || op == 0x17) { /* FCVTN と FCVTL の、半精度と単精度の間 */
				return sc || BIT(i, 29) || sz ? 0 : f_cvt_half_v(c, i, op == 0x16);
			}
			if (op == 0x1c && sz == 2) /* URECPE、URSQRTE */
				return 0;
			return (op >= 0x0c && op <= 0x0f) || op >= 0x18 ? f_fpmisc(c, i, (sz & 1) + 2, sc) : f_misc(c, i, sc, have);
		case 8: return f_across(c, i, sc);
		case 4: return sc && !sz && !BIT(i, 29) ? f_sha_two(c, i) : 0;
		case 12: return BIT(i, 22) ? f_fpmisc(c, i, 1, sc) : 0;
		}
		return 0;
	}
	if (BIT(i, 10)) {
		if (BIT(i, 15))
			return f_extra(c, i, sc, have);
		return sz & 1 && !BIT(i, 14) ? f_fp3(c, i, 0x18 | BITS(i, 13, 11), 1, sz >> 1, sc) : 0;
	}
	if (BIT(i, 15))
		return 0;
	if (sc)
		return !BITS(i, 11, 10) && !sz && !BIT(i, 29) ? f_sha_three(c, i, have) : 0;
	return !BIT(i, 29) && !sz && BITS(i, 12, 10) == 4 ? f_tbx(c, i) : 0;
}
#endif

static __attribute__((noinline)) enum a64_stop simd_slow(struct a64_cpu *c, uint32_t i)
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
enum a64_stop a64_simd(struct a64_cpu *c, uint32_t i)
{
#ifndef A64_SLOW
	unsigned have = f_have();
	if (__builtin_expect(have & FF_BASE, 1) && fast(c, i, have)) {
#ifdef A64_FAST_TEST
		a64_fast_hits++;
#endif
		return A64_OK;
	}
#endif
	return simd_slow(c, i);
}
