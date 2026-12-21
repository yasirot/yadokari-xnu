/*
 * SPDX-License-Identifier: MIT
 *
 * 命令ごとの答え合わせ (cases.c の続き)。C からはほとんど出てこない命令を arm の側はアセンブリで 1 つずつ走らせ、x86 の側は手引きの
 * 定義を素の C で書いたものと比べる。NaN はビットまで比べる。src/a64 のコードは使わない (同じ間違いをしないように別に書く)。
 *
 * V(k, "命令", 型, 数, 式): v1 = buf、v2 = buf + 16、v0 = buf + 32 を入れて命令を走らせ、v0 を OUT(k) に。式は要素 i の値で、
 *   入力は b1 h1 w1 d1 (符号なし)、B1 H1 W1 D1 (符号あり) など。数に足りない上の要素は 0
 * G(k, "命令", 式): x9 = a、x10 = b、x11 = c から x8 を作る命令。式は 64 ビットの値。結果は o[k]
 */
#include <stdint.h>
#include <stddef.h>
typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
typedef int8_t i8;
typedef int16_t i16;
typedef int32_t i32;
typedef int64_t i64;
typedef __int128 i128;
void *memcpy(void *d, const void *s, size_t n);
#define T(name) u64 name(u64 a, u64 b, u64 c, u8 *buf); u64 name(u64 a, u64 b, u64 c, u8 *buf)
#define OUTOFF(k) (64 + 16 * (k))

#ifdef __aarch64__
#define V(k, op, rt, n, ...)                                                                                                                  \
	__asm__ volatile("ldr q1, [%0]\n ldr q2, [%0, #16]\n ldr q0, [%0, #32]\n " op "\n str q0, [%0, %1]" : : "r"(buf), "i"(OUTOFF(k)) \
			 : "v0", "v1", "v2", "v3", "v4", "memory");
#define G(k, op, ...)                                                                                                                         \
	{                                                                                                                                     \
		register u64 r8 __asm__("x8") = 0;                                                                                            \
		register u64 r9 __asm__("x9") = a;                                                                                            \
		register u64 r10 __asm__("x10") = b;                                                                                          \
		register u64 r11 __asm__("x11") = c;                                                                                          \
		__asm__ volatile(op : "+r"(r8), "+r"(r9), "+r"(r10), "+r"(r11) : "r"(buf) : "x12", "x13", "x14", "x15", "v0", "v1", "v2", "v3", "cc", "memory"); \
		o[k] = r8;                                                                                                                    \
	}
#define MODEL(...)
#define FINISH return a + b + c;
#else
#include <fenv.h>
#include <math.h>
#define V(k, op, rt, n, ...)                                          \
	{                                                             \
		rt r_[16 / sizeof(rt)] = {0};                         \
		for (int i = 0; i < (n); i++)                         \
			r_[i] = (rt)(__VA_ARGS__);                    \
		memcpy(buf + OUTOFF(k), r_, 16);                      \
	}
#define G(k, op, ...) o[k] = (u64)(__VA_ARGS__);
#define MODEL(...) __VA_ARGS__
#define FINISH return a + b + c;
#endif
#define SRC                                                                                                                                                  \
	u8 *b1 = buf, *b2 = buf + 16, *b0 = buf + 32; i8 *B1 = (i8 *)b1, *B2 = (i8 *)b2, *B0 = (i8 *)b0; u16 *h1 = (u16 *)b1, *h2 = (u16 *)b2, *h0 = (u16 *)b0; \
	i16 *H1 = (i16 *)b1, *H2 = (i16 *)b2, *H0 = (i16 *)b0; u32 *w1 = (u32 *)b1, *w2 = (u32 *)b2, *w0 = (u32 *)b0; i32 *W1 = (i32 *)b1, *W2 = (i32 *)b2, *W0 = (i32 *)b0; \
	u64 *d1 = (u64 *)b1, *d2 = (u64 *)b2, *d0 = (u64 *)b0; i64 *D1 = (i64 *)b1, *D2 = (i64 *)b2, *D0 = (i64 *)b0;

#ifndef __aarch64__
static i64 cl(i128 v, int bits, int uns)
{
	i128 hi = uns ? ((i128)1 << bits) - 1 : ((i128)1 << (bits - 1)) - 1, lo = uns ? 0 : -((i128)1 << (bits - 1));
	return (i64)(v > hi ? hi : v < lo ? lo : v);
}
static double dbl(u64 v) { double d; memcpy(&d, &v, 8); return d; }
static u64 un(double d) { u64 v; memcpy(&v, &d, 8); return v; }
static float flt(u32 v) { float d; memcpy(&d, &v, 4); return d; }
static u32 unf(float d) { u32 v; memcpy(&v, &d, 4); return v; }
#define DNAN 0x7ff8000000000000ull
#define SNAN 0x7fc00000u
static int isn(u64 v) { return (v << 1) > 0xffe0000000000000ull; }
static int isnf(u32 v) { return (u32)(v << 1) > 0xff000000u; }
static int sn(u64 v) { return isn(v) && !(v >> 51 & 1); }
static int snf(u32 v) { return isnf(v) && !(v >> 22 & 1); }
/* NaN の伝わり方: signaling を左から、次に quiet を左から。quiet にして返す */
static int nn(u64 x, u64 y, u64 *r) { if (!isn(x) && !isn(y)) return 0; *r = (sn(x) ? x : sn(y) ? y : isn(x) ? x : y) | 1ull << 51; return 1; }
static int nnf(u32 x, u32 y, u32 *r) { if (!isnf(x) && !isnf(y)) return 0; *r = (snf(x) ? x : snf(y) ? y : isnf(x) ? x : y) | 1u << 22; return 1; }
static u64 fx(double d) { return d != d ? DNAN : un(d); }
static u32 fxf(float d) { return d != d ? SNAN : unf(d); }
#define OP2(name, e) static u64 name(u64 x, u64 y) { u64 r; if (nn(x, y, &r)) return r; volatile double p = dbl(x), q = dbl(y); return fx(e); } \
	static u32 name##f(u32 x, u32 y) { u32 r; if (nnf(x, y, &r)) return r; volatile float p = flt(x), q = flt(y); return fxf(e); }
OP2(add, p + q) OP2(sub, p - q) OP2(mul, p * q) OP2(dvd, p / q)
static u64 mx(u64 x, u64 y, int min) { u64 r; if (nn(x, y, &r)) return r; double p = dbl(x), q = dbl(y); if (p == 0 && q == 0) return min ? x | y : x & y; return (min ? p < q : p > q) ? x : y; }
static u32 mxf(u32 x, u32 y, int min) { u32 r; if (nnf(x, y, &r)) return r; float p = flt(x), q = flt(y); if (p == 0 && q == 0) return min ? x | y : x & y; return (min ? p < q : p > q) ? x : y; }
static u64 nm(u64 x, u64 y, int min) { if (isn(x) && !sn(x) && !isn(y)) return y; if (isn(y) && !sn(y) && !isn(x)) return x; return mx(x, y, min); }
static u32 nmf(u32 x, u32 y, int min) { if (isnf(x) && !snf(x) && !isnf(y)) return y; if (isnf(y) && !snf(y) && !isnf(x)) return x; return mxf(x, y, min); }
static int inf_(u64 v) { return (v << 1) == 0xffe0000000000000ull; }
static int zr(u64 v) { return (v << 1) == 0; }
/* z + x * y */
static u64 ma(u64 z, u64 x, u64 y)
{
	int bad = (inf_(x) && zr(y)) || (zr(x) && inf_(y));
	if (sn(z)) return z | 1ull << 51; if (sn(x)) return x | 1ull << 51; if (sn(y)) return y | 1ull << 51;
	if (isn(z)) return bad ? DNAN : z; if (isn(x)) return x; if (isn(y)) return y;
	return bad ? DNAN : fx(__builtin_fma(dbl(x), dbl(y), dbl(z)));
}
static double rnd_to(double d, int m)
{
	double f = floor(d), g = ceil(d);
	switch (m) {
	case 0: { double t = d - f; return t < 0.5 ? f : t > 0.5 ? g : fmod(f, 2.0) == 0 ? f : g; }
	case 1: return g; case 2: return f; case 3: return trunc(d); default: return d < 0 ? -floor(-d + 0.5 == -d + 1 ? -d : -d + 0.5) : floor(d + 0.5 == d + 1 ? d : d + 0.5);
	}
}
static double rna(double d) { double t = trunc(d); return fabs(d - t) >= 0.5 ? t + (d < 0 ? -1 : 1) : t; }
/* 整数へ: 丸めてから飽和。NaN は 0 */
static u64 toi(double d, int m, int bits, int uns)
{
	if (d != d) return 0;
	d = m == 4 ? rna(d) : rnd_to(d, m);
	double hi = ldexp(1, uns ? bits : bits - 1), lo = uns ? 0 : -hi;
	u64 mask = bits == 64 ? ~0ull : (1ull << bits) - 1;
	if (d >= hi) return uns ? mask : mask >> 1;
	if (d <= lo) return uns ? 0 : 1ull << (bits - 1);
	return (uns && d >= 0x1p63 ? (u64)(d - 0x1p63) + (1ull << 63) : (u64)(i64)d) & mask;
}
static u64 fr(u64 v, int m) { if (isn(v)) return v | 1ull << 51; double d = dbl(v); return un(copysign(m == 4 ? rna(d) : rnd_to(d, m), d)); }
static u32 frf(u32 v, int m) { if (isnf(v)) return v | 1u << 22; double d = flt(v); return unf((float)copysign(m == 4 ? rna(d) : rnd_to(d, m), d)); }
static u64 fr_lim(u64 v, int m, double lim) { double d = dbl(v); if (d != d || isinf(d)) return un(-lim); double r = rnd_to(d, m); return r >= lim || r < -lim ? un(-lim) : un(copysign(r, d)); }
static u32 flags(u64 x, u64 y, int cin, int bits)
{
	u64 m = bits == 64 ? ~0ull : (1ull << bits) - 1; x &= m; y &= m;
	unsigned __int128 s = (unsigned __int128)x + y + (unsigned)cin; u64 r = (u64)s & m;
	i128 sx = (i128)((i64)(x << (64 - bits)) >> (64 - bits)) + ((i64)(y << (64 - bits)) >> (64 - bits)) + cin;
	int n = (int)(r >> (bits - 1)), z = r == 0, cy = s != r, v = sx != (i128)((i64)(r << (64 - bits)) >> (64 - bits));
	return (u32)(n << 3 | z << 2 | cy << 1 | v) << 28;
}
static int cond(u32 f, int cc)
{
	int n = f >> 31, z = f >> 30 & 1, cy = f >> 29 & 1, v = f >> 28 & 1;
	int t[16] = {z, !z, cy, !cy, n, !n, v, !v, cy && !z, !(cy && !z), n == v, n != v, !z && n == v, !(!z && n == v), 1, 1};
	return t[cc];
}
static u64 rorx(u64 v, int n) { return n ? v >> n | v << (64 - n) : v; }
static u64 rbits(u64 v, int n) { u64 r = 0; for (int k = 0; k < n; k++) r |= (v >> k & 1) << (n - 1 - k); return r; }
#endif
#define o ((u64 *)(buf + 64))

T(o_int)
{
	G(0, "udiv x8, x9, x10", b ? a / b : 0)
	G(1, "udiv x8, x9, xzr", 0)
	G(2, "sdiv w8, w9, w10", (u32)((i32)b == 0 ? 0 : (i32)b == -1 ? 0u - (u32)a : (u32)((i32)a / (i32)b)))
	G(3, "mov x12, #-1\n movz x13, #0x8000, lsl #48\n sdiv x8, x13, x12", 1ull << 63)
	G(4, "sdiv x8, x9, xzr", 0)
	G(5, "rbit x8, x9", rbits(a, 64))
	G(6, "rbit w8, w9", rbits(a, 32))
	G(7, "rev16 x8, x9", (a >> 8 & 0x00ff00ff00ff00ffull) | (a & 0x00ff00ff00ff00ffull) << 8)
	G(8, "rev32 x8, x9", (u64)__builtin_bswap32((u32)(a >> 32)) << 32 | __builtin_bswap32((u32)a))
	G(9, "cls x8, x9", ({ int n_ = 0; while (n_ < 63 && (a >> (62 - n_) & 1) == a >> 63) n_++; n_; }))
	G(10, "cls w8, w9", ({ int n_ = 0; while (n_ < 31 && (a >> (30 - n_) & 1) == (a >> 31 & 1)) n_++; n_; }))
	G(11, "clz x8, xzr", 64)
	G(12, "clz w8, wzr", 32)
	G(13, "lsl x8, x9, x10", a << (b & 63))
	G(14, "asr w8, w9, w10", (u32)((i32)a >> (b & 31)))
	G(15, "ror w8, w9, w10", (u32)((u32)a >> (b & 31) | (u64)(u32)a << (32 - (b & 31))))
	G(16, "extr x8, x9, x10, #17", a << 47 | b >> 17)
	G(17, "extr w8, w9, w10, #0", (u32)b)
	G(18, "add x8, x9, #0xabc, lsl #12", a + 0xabc000)
	G(19, "add x8, x9, w10, sxth #3", a + (u64)((i64)(i16)b * 8))
	G(20, "sub w8, w9, w10, uxtb #4", (u32)(a - ((b & 0xff) << 4)))
	G(21, "smsubl x8, w9, w10, x11", c - (u64)((i64)(i32)a * (i32)b))
	G(22, "umulh x8, x9, x10", (u64)((unsigned __int128)a * b >> 64))
	G(23, "adr x12, 1f\n ldr x8, [x12]\n b 2f\n .p2align 3\n1: .quad 0x1122334455667788\n2:", 0x1122334455667788ull)
	G(24, "ldr x8, 1f\n ldrsw x12, 1f\n ldr w13, 1f\n add x8, x8, x12\n add x8, x8, x13\n ldr d0, 1f\n ldr s1, 1f\n ldr q2, 1f\n fmov x12, d0\n fmov w13, s1\n add x8, x8, x12\n add x8, x8, x13\n umov x12, v2.d[1]\n add x8, x8, x12\n b 2f\n .p2align 4\n1: .quad 0x11223344d5667788, 0x99\n2:",
	  0x11223344d5667788ull * 2 + 0xffffffffd5667788ull + 2 * 0xd5667788ull + 0x99)
	G(25, "mov x12, x9\n pacia x12, x10\n autia x12, x10\n pacdza x12\n autdza x12\n pacib1716\n mov x8, x12", a)
	G(26, "and x8, x9, #0x7fffffffffff\n orr x8, x8, #0x7f800000000000\n xpaci x8", a & 0x7fffffffffffull)
	G(27, "orr x8, x9, #0x80000000000000\n xpaci x8", a | 0xffff800000000000ull)
	G(28, "and x8, x9, #0xff7fffffffffffff\n xpacd x8", a & 0xff007fffffffffffull)
	G(29, "orr x8, x9, #0x80000000000000\n xpacd x8", a | 0x00ff800000000000ull)
	G(30, "mrs x13, tpidr_el0\n msr tpidr_el0, x9\n mrs x8, tpidr_el0\n msr tpidr_el0, x13", a)
	G(31, "mrs x8, dczid_el0\n mrs x12, cntvct_el0\n isb\n mrs x13, cntvct_el0\n cmp x13, x12\n cinc x8, x8, lo\n mrs x12, ctr_el0\n and x12, x12, #15\n add x8, x8, x12, lsl #8", 4 | 4 << 8)
	G(32, "mov x15, x30\n adr x12, 1f\n paciza x12\n blraaz x12\n b 2f\n1: mov x8, #77\n ret\n2: adr x12, 3f\n braa x12, x9\n brk #1\n3: add x8, x8, #1\n mov x30, x15", 78)
	FINISH
}
T(o_flag)
{
#define FL(k, op, ...) G(k, op "\n mrs x8, nzcv", __VA_ARGS__)
	FL(0, "adds x12, x9, x10", flags(a, b, 0, 64))
	FL(1, "adds w12, w9, w10", flags(a, b, 0, 32))
	FL(2, "subs x12, x9, x10", flags(a, ~b, 1, 64))
	FL(3, "subs w12, w9, w10, lsl #3", flags(a, ~(b << 3), 1, 32))
	FL(4, "subs x12, x9, x9", 6u << 28)
	FL(5, "cmp x9, x10\n adcs x12, x10, x11", flags(b, c, a >= b, 64))
	FL(6, "cmp w9, w10\n sbcs w12, w10, w11", flags(b, ~c, (u32)a >= (u32)b, 32))
	FL(7, "ands x12, x9, x10", (u32)((a & b) >> 63) << 31 | (u32)((a & b) == 0) << 30)
	FL(8, "bics w12, w9, w10", (u32)((a & ~b) >> 31 & 1) << 31 | (u32)((u32)(a & ~b) == 0) << 30)
	FL(9, "ands w12, w9, #0x80000001", (u32)(a >> 31 & 1) << 31 | (u32)((a & 0x80000001) == 0) << 30)
#define CC(k, n, name) FL(k, "cmp x9, x10\n ccmp x10, x11, #" #n ", " name, cond(flags(a, ~b, 1, 64), n) ? flags(b, ~c, 1, 64) : (u32)n << 28)
	CC(10, 0, "eq") CC(11, 1, "ne") CC(12, 2, "hs") CC(13, 3, "lo") CC(14, 4, "mi") CC(15, 5, "pl") CC(16, 6, "vs") CC(17, 7, "vc") CC(18, 8, "hi") CC(19, 9, "ls") CC(20, 10, "ge") CC(21, 11, "lt") CC(22, 12, "gt") CC(23, 13, "le") CC(24, 14, "al")
	FL(25, "cmp w9, w10\n ccmn w10, #21, #9, ge", (i32)a >= (i32)b ? flags(b, 21, 0, 32) : 9u << 28)
	FL(26, "msr nzcv, x9\n cfinv", (a & 0xf0000000u) ^ 0x20000000u)
	FL(27, "msr nzcv, x9\n rmif x10, #13, #5", ((a >> 28 & 10) | (rorx(b, 13) & 5)) << 28)
	FL(28, "msr nzcv, x9\n setf8 w10", (a & 0x20000000u) | (u32)(b >> 7 & 1) << 31 | (u32)((b & 0xff) == 0) << 30 | (u32)((b >> 8 ^ b >> 7) & 1) << 28)
	FL(29, "msr nzcv, x9\n setf16 w10", (a & 0x20000000u) | (u32)(b >> 15 & 1) << 31 | (u32)((b & 0xffff) == 0) << 30 | (u32)((b >> 16 ^ b >> 15) & 1) << 28)
#define A_N (a >> 31 & 1)
#define A_Z (a >> 30 & 1)
#define A_C (a >> 29 & 1)
#define A_V (a >> 28 & 1)
	FL(30, "msr nzcv, x9\n axflag", (A_Z | A_V) << 30 | (A_C & !A_V) << 29)
	FL(31, "msr nzcv, x9\n xaflag", (u64)(!A_C && !A_Z) << 31 | (A_Z & A_C) << 30 | (A_C | A_Z) << 29 | (u64)(!A_C && A_Z) << 28)
	G(32, "cmp x9, x10\n csneg x8, x10, x11, le\n csinv w12, w9, w11, mi\n add x8, x8, x12\n cset x12, vs\n add x8, x8, x12", ((i64)a <= (i64)b ? b : 0 - c) + ((i64)(a - b) < 0 ? (u32)a : (u32)~c) + (flags(a, ~b, 1, 64) >> 28 & 1))
	G(33, "cmp x9, x10\n adc x8, x9, x11\n sbc w12, w10, w11\n add x8, x8, x12", a + c + (a >= b) + (u32)(b - c - !(a >= b)))
	FINISH
}
T(o_mem)
{
	u8 *p = buf + 448; (void)p; /* ここは o の外 (48 個目から) */
	u64 x0 = ((u64 *)buf)[56], x1 = ((u64 *)buf)[57]; (void)x0; (void)x1;
	G(0, "add x12, %4, #448\n ldxp x13, x14, [x12]\n stxp w8, x14, x13, [x12]\n ldr x13, [x12]\n add x8, x8, x13", x1)
	G(1, "add x12, %4, #448\n ldaxp w13, w14, [x12]\n stlxp w8, w14, w13, [x12]\n ldr x13, [x12]\n add x8, x8, x13", x1 << 32 | x1 >> 32)
	G(2, "add x12, %4, #448\n ldxr x13, [x12]\n clrex\n stxr w8, x9, [x12]", 1)
	G(3, "add x12, %4, #448\n ldxr x13, [x12]\n str x9, [x12]\n str x13, [x12, #8]\n mov x8, #0\n stxr w14, x10, [x12]\n ldr x8, [x12]", a == (x1 << 32 | x1 >> 32) ? b : a)
	G(4, "add x12, %4, #464\n stlrb w9, [x12]\n add x13, x12, #2\n stlrh w10, [x13]\n add x13, x12, #4\n stlr w11, [x13]\n ldarb w8, [x12]\n add x13, x12, #2\n ldarh w14, [x13]\n add x8, x8, x14\n add x13, x12, #4\n ldaprb w14, [x13]\n add x8, x8, x14\n ldapr w14, [x13]\n add x8, x8, x14", (u8)a + (u64)(u16)b + (u8)c + (u32)c)
	G(5, "add x12, %4, #480\n stlurh w9, [x12, #3]\n stlur x10, [x12, #-9]\n ldapursb x8, [x12, #3]\n ldapursw x13, [x12, #-8]\n ldapurh w14, [x12, #-3]\n add x8, x8, x13\n add x8, x8, x14\n ldapursh w14, [x12, #3]\n add x8, x8, x14", (u64)(i64)(i8)a + (u64)(i64)(i32)(b >> 8) + (u16)(b >> 48) + (u32)(i32)(i16)a)
	G(6, "add x12, %4, #448\n mov x13, x12\n stp w9, w10, [x13], #8\n stp x10, x11, [x13, #8]!\n ldpsw x8, x14, [x13, #-16]\n add x8, x8, x14, lsl #1\n sub x13, x13, x12\n add x8, x8, x13\n ldnp x14, x15, [x12, #16]\n add x8, x8, x14\n add x8, x8, x15, lsl #1", (u64)(i64)(i32)a + (u64)(i64)(i32)b * 2 + 16 + b + c * 2)
	G(7, "add x12, %4, #448\n ldrsb w8, [x12, #1]!\n ldrsh x13, [x12], #3\n ldtr w14, [x12]\n sttrb w9, [x12, #7]\n ldtrsb x15, [x12, #7]\n add x8, x8, x13\n add x8, x8, x14\n add x8, x8, x15\n prfm pldl1keep, [x12]\n prfm pldl1keep, [x12, x9]\n prfum pldl1keep, [x12, #-3]",
	  (u32)(i32)(i8)(a >> 8) + (u64)(i64)(i16)(a >> 8) + (u32)b + (u64)(i64)(i8)a)
	G(8, "add x12, %4, #448\n mov x13, #-2\n str x9, [x12, #16]\n add x14, x12, #18\n ldrb w8, [x14, w13, sxtw]\n mov w13, #2\n ldrh w15, [x12, w13, uxtw #1]\n add x8, x8, x15\n add x12, x12, #16\n ldrsw x15, [x12, xzr, lsl #2]\n add x8, x8, x15", (u8)a + (u64)(u16)b + (u64)(i64)(i32)a)
	G(9, "add x12, %4, #448\n str x9, [x12]\n mov x14, x10\n mov x15, x11\n mov x10, x9\n lsr x11, x9, #32\n casp w10, w11, w14, w15, [x12]\n ldr x13, [x12]\n add x8, x10, x11\n add x8, x8, x13\n mov x10, x14\n mov x11, x15", (u32)a + (a >> 32) + ((u32)b | c << 32))
	G(10, "add x12, %4, #448\n str x9, [x12, #8]\n ldraa x8, [x12, #8]\n ldrab x13, [x12, #8]!\n add x8, x8, x13\n ldr x13, [x12]\n add x8, x8, x13", a * 3)
	G(11, "add x12, %4, #448\n stp x9, x9, [x12]\n dc zva, x12\n ldp x8, x13, [x12, #48]\n orr x8, x8, x13\n dc cvau, x12\n ic ivau, x12\n dsb ish\n isb", 0)
	G(12, "add x12, %4, #448\n stp x9, x10, [x12]\n stp x11, x9, [x12, #16]\n ld1 {v0.4h, v1.4h, v2.4h, v3.4h}, [x12], #32\n add v0.4h, v0.4h, v1.4h\n eor v2.8b, v2.8b, v3.8b\n fmov x8, d0\n fmov x13, d2\n add x8, x8, x13\n sub x13, x12, %4\n add x8, x8, x13",
	  ({ u64 s_ = 0; for (int k = 0; k < 4; k++) s_ |= (u64)(u16)((a >> 16 * k) + (b >> 16 * k)) << 16 * k; s_ + (c ^ a) + 480; }))
	G(13, "add x12, %4, #448\n stp x9, x10, [x12]\n stp x11, x9, [x12, #16]\n mov x13, #5\n ld1 {v0.2d}, [x12], x13\n sub x13, x12, %4\n ldr x14, [%4, #448]\n ld1 {v0.16b, v1.16b}, [%4]\n ld1 {v1.8b, v2.8b, v3.8b}, [%4]\n add x8, x13, x14", a + 453)
	G(14, "add x12, %4, #448\n stp x9, x10, [x12]\n movi v0.16b, #0\n ld1 {v0.h}[6], [x12]\n ld1 {v0.s}[1], [x12]\n ld1 {v0.d}[0], [x12], #8\n ld1r {v1.8h}, [x12]\n ld3 {v1.b, v2.b, v3.b}[11], [x12]\n umov w13, v3.b[11]\n umov x8, v0.d[1]\n add x8, x8, x13\n umov x13, v0.d[0]\n add x8, x8, x13\n st1 {v0.h}[6], [x12]\n ldrh w13, [x12]\n add x8, x8, x13", (u64)(u16)a * 0x100000001ull - (u64)(u16)a + (u8)(b >> 16) + a + (u16)a)
	G(15, "add x12, %4, #448\n stp x9, x10, [x12]\n ld1r {v1.8b}, [x12]\n fmov x8, d1\n umov x13, v1.d[1]\n add x8, x8, x13\n ld1r {v1.1d}, [x12]\n fmov x13, d1\n add x8, x8, x13\n ld2 {v0.8b, v1.8b}, [x12]\n fmov x13, d1\n add x8, x8, x13", (a & 255) * 0x0101010101010101ull + a + ({ u64 s_ = 0; for (int k = 0; k < 4; k++) s_ |= (a >> (16 * k + 8) & 255) << 8 * k | (b >> (16 * k + 8) & 255) << (8 * k + 32); s_; }))
	G(16, "add x13, %4, #448\n stp x9, x10, [x13]\n stp x11, x9, [x13, #16]\n orr x13, x13, #0x8000000000000000\n orr x13, x13, #3\n and x12, x13, #-4\n cmp x9, x10\n ldr x8, [x12]\n cset x15, hs\n ldr x14, [x12, #16]!\n add x8, x8, x14\n add x8, x8, x15\n lsr x14, x12, #56\n add x8, x8, x14", a + c + (a >= b) + 0x80)
	G(17, "add x12, %4, #448\n stp x9, x10, [x12]\n orr x12, x12, #0x8000000000000000\n autda x12, x11\n xpacd x12\n ldr w8, [x12]\n tbnz x12, #63, 1f\n b 2f\n1: ldr w14, [x12, #4]\n add x8, x8, x14\n2:", (u64)(u32)a + (u64)(u32)(a >> 32))
	G(18, "add x13, %4, #448\n orr x13, x13, #0x7c00000000000000\n orr x13, x13, #1\n and x12, x13, #-4\n stp x9, x10, [x12], #16\n ldp x8, x14, [x12, #-16]\n add x8, x8, x14\n lsr x14, x12, #56\n add x8, x8, x14", a + b + 0x7c)
	G(19, "add x13, %4, #448\n str x9, [x13]\n orr x13, x13, #0x8000000000000000\n and x12, x13, #-4\n ldxr x8, [x12]\n stxr w14, x10, [x12]\n ldr x15, [x12]\n add x8, x8, x14\n add x8, x8, x15", a + b)
	MODEL(for (int k = 448; k < 512; k++) buf[k] = 0;)
#ifdef __aarch64__
	for (int k = 448; k < 512; k++) buf[k] = 0;
#endif
	FINISH
}
/* スカラーの浮動小数点。d0 = a、d1 = b、d2 = c */
#define FD(k, op, ...) G(k, "fmov d0, x9\n fmov d1, x10\n fmov d2, x11\n " op "\n fmov x8, d0", __VA_ARGS__)
#define FW(k, op, ...) G(k, "fmov s0, w9\n fmov s1, w10\n fmov s2, w11\n " op "\n fmov w8, s0", __VA_ARGS__)
#define NEG (1ull << 63)
T(o_fp)
{
	FD(0, "fadd d0, d0, d1", add(a, b)) FD(1, "fsub d0, d0, d1", sub(a, b)) FD(2, "fmul d0, d0, d1", mul(a, b)) FD(3, "fdiv d0, d0, d1", dvd(a, b)) FD(4, "fnmul d0, d0, d1", mul(a, b) ^ NEG)
	FD(5, "fmax d0, d0, d1", mx(a, b, 0)) FD(6, "fmin d0, d0, d1", mx(a, b, 1)) FD(7, "fmaxnm d0, d0, d1", nm(a, b, 0)) FD(8, "fminnm d0, d0, d1", nm(a, b, 1))
	FD(9, "fmadd d0, d0, d1, d2", ma(c, a, b)) FD(10, "fmsub d0, d0, d1, d2", ma(c, a ^ NEG, b)) FD(11, "fnmadd d0, d0, d1, d2", ma(c ^ NEG, a ^ NEG, b)) FD(12, "fnmsub d0, d0, d1, d2", ma(c ^ NEG, a, b))
	FD(13, "fsqrt d0, d0", isn(a) ? a | 1ull << 51 : a == NEG ? a : a >> 63 ? DNAN : un(sqrt(dbl(a)))) FD(14, "fabs d0, d0\n fneg d0, d0", a | NEG)
	FD(15, "fcvt s0, d0\n fmov w12, s0\n fmov d0, x12", isn(a) ? (u32)(a >> 63) << 31 | SNAN | (u32)(a >> 29 & 0x3fffff) : unf((float)dbl(a)))
	FW(16, "fadd s0, s0, s1", addf((u32)a, (u32)b)) FW(17, "fsub s0, s0, s1", subf((u32)a, (u32)b)) FW(18, "fmul s0, s0, s1", mulf((u32)a, (u32)b)) FW(19, "fdiv s0, s0, s1", dvdf((u32)a, (u32)b)) FW(20, "fmax s0, s0, s1", mxf((u32)a, (u32)b, 0)) FW(21, "fminnm s0, s0, s1", nmf((u32)a, (u32)b, 1))
	G(22, "fmov s0, w9\n fcvt d0, s0\n fmov x8, d0", isnf((u32)a) ? (a >> 31 & 1) << 63 | DNAN | (a & 0x3fffff) << 29 : un(flt((u32)a)))
	FD(23, "fmov x12, d1\n orr x12, x12, #0x8000000000000000\n and x13, x9, #0x8000000000000000\n fmov d0, x13\n movi d1, #0\n fmax d0, d0, d1", 0)
	FD(24, "and x13, x9, #0x8000000000000000\n fmov d0, x13\n movi d1, #0\n fminnm d0, d1, d0", a & NEG)
	FD(25, "fmulx d0, d0, d1", (inf_(a) && zr(b)) || (zr(a) && inf_(b)) ? ((a ^ b) & NEG) | un(2.0) : mul(a, b)) FD(26, "fabd d0, d0, d1", sub(a, b) & ~NEG)
	FD(27, "frecps d0, d0, d1", (inf_(a) && zr(b)) || (zr(a) && inf_(b)) ? un(2.0) : ma(un(2.0), a ^ NEG, b)) FD(28, "fmov d0, #-0.40625", un(-0.40625)) FD(29, "fmov d1, x11\n fcsel d0, d0, d1, al", a)
	FD(30, "movi v0.2d, #0\n fmov v0.d[1], x9\n fmov x8, v0.d[1]\n fmov d0, x8", a)
	FD(31, "fcmp d0, #0.0\n cset w12, eq\n cset w13, vs\n bfi w12, w13, #1, #1\n cset w13, mi\n bfi w12, w13, #2, #1\n fcmpe d0, d1\n cset w13, gt\n bfi w12, w13, #3, #1\n fccmp d1, d2, #5, ls\n mrs x13, nzcv\n orr x12, x12, x13\n fmov d0, x12",
	   (u64)(dbl(a) == 0) | (u64)isn(a) << 1 | (u64)(dbl(a) < 0) << 2 | (u64)(dbl(a) > dbl(b)) << 3 | (u64)(dbl(a) <= dbl(b) ? (isn(b) || isn(c) ? 3 : dbl(b) == dbl(c) ? 6 : dbl(b) < dbl(c) ? 8 : 2) : 5) << 28)
	FINISH
}
/* 特別な値どうしの組 */
T(o_fpsp)
{
	static const u64 t[14] = {0, 1ull << 63, 0x3ff0000000000000ull, 0xbff0000000000000ull, 0x7ff0000000000000ull, 0xfff0000000000000ull, 0x7ff8000000000123ull, 0xfff8000000000456ull, 0x7ff0000000000789ull, 0xfff4000000000abcull, 1, 0x7fefffffffffffffull, 0x0010000000000000ull, 0x4008000000000000ull};
	static const u32 s[14] = {0, 1u << 31, 0x3f800000, 0xbf800000, 0x7f800000, 0xff800000, 0x7fc00123, 0xffc00456, 0x7f800789, 0xffa00abc, 1, 0x7f7fffff, 0x00800000, 0x40400000};
	u64 h = 0, r = a ^ b * 31 ^ c * 977;
	for (int n = 0; n < 40; n++) { /* 組を 40 通り。o の全部を 1 つの値にまとめて返す */
		r = r * 0x5851f42d4c957f2dull + 0x14057b7ef767814full;
		unsigned i = (u32)(r >> 40) % 14, j = (u32)(r >> 45) % 14, k = (u32)(r >> 50) % 14;
		h = h * 31 + (n & 1 ? o_fp(s[i], s[j], s[k], buf) : o_fp(t[i], t[j], t[k], buf));
		for (int q = 0; q < 32; q++)
			h = (h << 7 | h >> 57) + o[q];
	}
	return h;
}
T(o_qc)
{ /* 飽和の印 (FPSR.QC) */
#define QC(k, op, ...) G(k, "msr fpsr, xzr\n fmov d1, x9\n fmov d2, x10\n " op "\n mrs x8, fpsr\n ubfx x8, x8, #27, #1", __VA_ARGS__)
	QC(0, "sqadd d0, d1, d2", ({ i64 t_; __builtin_add_overflow((i64)a, (i64)b, &t_); })) QC(1, "uqsub v0.8b, v1.8b, v2.8b", ({ int r_ = 0; for (int k = 0; k < 64; k += 8) r_ |= (a >> k & 255) < (b >> k & 255); r_; })) QC(2, "sqxtn s0, d1", (i64)a != (i32)a) QC(3, "sqrdmulh v0.2s, v1.2s, v2.2s", ((u32)a == 0x80000000u && (u32)b == 0x80000000u) || (a >> 32 == 0x80000000u && b >> 32 == 0x80000000u)) QC(4, "add d0, d1, d2", 0)
	FINISH
}
T(o_fcvt)
{
#define D_ dbl(a)
#define S_ (double)flt((u32)b)
#define CV(k, m, n) G(k, "fmov d0, x9\n fcvt" n "s x8, d0", toi(D_, m, 64, 0)) G(k + 1, "fmov d0, x9\n fcvt" n "u x8, d0", toi(D_, m, 64, 1)) G(k + 2, "fmov s0, w10\n fcvt" n "s w8, s0", toi(S_, m, 32, 0)) G(k + 3, "fmov s0, w10\n fcvt" n "u w8, s0", toi(S_, m, 32, 1))
	CV(0, 0, "n") CV(4, 1, "p") CV(8, 2, "m") CV(12, 3, "z") CV(16, 4, "a")
	G(20, "fmov d0, x9\n fcvtzs w8, d0", toi(D_, 3, 32, 0)) G(21, "fmov d0, x9\n fcvtzs x8, d0, #7", toi(D_ * 128, 3, 64, 0)) G(22, "fmov d0, x9\n fcvtzu w8, d0, #32", toi(D_ * 0x1p32, 3, 32, 1))
	FD(23, "scvtf d0, x9, #64", un((double)(i64)a * 0x1p-64)) FD(24, "ucvtf d0, w9, #3", un((u32)a / 8.0)) FW(25, "ucvtf s0, x9, #20", unf((float)a * 0x1p-20f)) FW(26, "scvtf s0, w9, #1", unf((float)(i32)a * 0.5f))
	G(27, "fmov d0, x9\n fjcvtzs w8, d0\n cset w12, eq\n bfi x8, x12, #32, #1", ({ double d_ = D_, t_ = trunc(d_); u32 v_ = 0; int z_ = 0; if (isfinite(d_)) { double m_ = fmod(t_, 0x1p32); if (m_ < 0) m_ += 0x1p32; v_ = (u32)(u64)m_; z_ = t_ == d_ && d_ >= -0x1p31 && d_ < 0x1p31 && a != NEG; } v_ | (u64)z_ << 32; }))
	FD(28, "frintn d0, d0", fr(a, 0)) FD(29, "frintp d0, d0", fr(a, 1)) FD(30, "frintm d0, d0", fr(a, 2)) FD(31, "frintz d0, d0", fr(a, 3)) FD(32, "frinta d0, d0", fr(a, 4)) FD(33, "frintx d0, d0\n frinti d0, d0", fr(a, 0))
	FD(34, "frint32z d0, d0", fr_lim(a, 3, 0x1p31)) FD(35, "frint32x d0, d0", fr_lim(a, 0, 0x1p31)) FD(36, "frint64z d0, d0", fr_lim(a, 3, 0x1p63)) FD(37, "frint64x d0, d0", fr_lim(a, 0, 0x1p63))
	FINISH
}
T(o_round)
{ /* FPCR の丸めの向き。x86 の側も同じ向きにして計算する */
#ifdef __aarch64__
#define RM "mrs x15, fpcr\n and x14, x11, #3\n lsl x14, x14, #22\n msr fpcr, x14\n "
#define RE "\n msr fpcr, x15"
#else
	static const int md[4] = {FE_TONEAREST, FE_UPWARD, FE_DOWNWARD, FE_TOWARDZERO};
	volatile double vx = dbl(a), vy = dbl(b); volatile float vf = flt((u32)a), vg = flt((u32)b); volatile i64 vi = (i64)b; volatile u64 vu = b;
	if (isn(a)) vx = 1.1; if (isn(b)) vy = 0.3; if (isnf((u32)a)) vf = 1.1f; if (isnf((u32)b)) vg = 0.3f;
	fesetround(md[c & 3]);
#define RM
#define RE
#endif
#define RI "fmov d0, x9\n fcmp d0, d0\n ldr d2, 8f\n fcsel d0, d2, d0, vs\n fmov d1, x10\n fcmp d1, d1\n ldr d2, 9f\n fcsel d1, d2, d1, vs\n b 7f\n .p2align 3\n8: .double 1.1\n9: .double 0.3\n7:\n "
#define RG "fmov s0, w9\n fcmp s0, s0\n ldr s2, 8f\n fcsel s0, s2, s0, vs\n fmov s1, w10\n fcmp s1, s1\n ldr s2, 9f\n fcsel s1, s2, s1, vs\n b 7f\n .p2align 3\n8: .single 1.1\n9: .single 0.3\n7:\n "
	G(0, RI RM "fadd d0, d0, d1" RE "\n fmov x8, d0", fx(vx + vy)) G(1, RI RM "fmul d0, d0, d1" RE "\n fmov x8, d0", fx(vx * vy)) G(2, RI RM "fdiv d0, d0, d1" RE "\n fmov x8, d0", fx(vx / vy))
	G(3, RG RM "fadd s0, s0, s1" RE "\n fmov w8, s0", fxf(vf + vg)) G(4, RG RM "fdiv s0, s0, s1" RE "\n fmov w8, s0", fxf(vf / vg)) G(5, RI RM "fcvt s0, d0" RE "\n fmov w8, s0", fxf((float)vx))
	G(6, RM "scvtf d0, x10" RE "\n fmov x8, d0", un((double)vi)) G(7, RM "scvtf s0, x10" RE "\n fmov w8, s0", unf((float)vi)) G(8, RI RM "frinti d0, d0" RE "\n fmov x8, d0", un(copysign(rnd_to(vx, (int)(c & 3)), vx)))
	G(9, RI RM "fcvtzs x8, d0\n fcvtas x12, d1\n add x8, x8, x12" RE, toi(vx, 3, 64, 0) + toi(vy, 4, 64, 0))
	G(10, "mrs x12, fpcr\n mov x13, #0x3000000\n msr fpcr, x13\n mrs x8, fpcr\n msr fpcr, x12\n msr fpsr, xzr\n fmov d0, xzr\n fmov d1, #1.0\n fdiv d1, d1, d0\n mrs x13, fpsr\n add x8, x8, x13\n mrs x14, tpidrro_el0\n add x8, x8, x14\n mrs x14, cntfrq_el0\n cmp x14, #0\n cinc x8, x8, eq", 0x3000002)
#ifndef __aarch64__
	fesetround(FE_TONEAREST);
#endif
	FINISH
}
T(o_vfp)
{
	SRC (void)B0; (void)H0; (void)W0; (void)D0; (void)b0; (void)h0; (void)h1; (void)h2; (void)B1; (void)B2; (void)H1; (void)H2; (void)W1; (void)W2; (void)D1; (void)D2; (void)b1; (void)b2; (void)w0; (void)w1; (void)w2; (void)d0; (void)d1; (void)d2;
	V(0, "fadd v0.2d, v1.2d, v2.2d", u64, 2, add(d1[i], d2[i])) V(1, "fmaxnm v0.4s, v1.4s, v2.4s", u32, 4, nmf(w1[i], w2[i], 0)) V(2, "fminp v0.4s, v1.4s, v2.4s", u32, 4, i < 2 ? mxf(w1[2 * i], w1[2 * i + 1], 1) : mxf(w2[2 * i - 4], w2[2 * i - 3], 1)) V(3, "fmla v0.2d, v1.2d, v2.2d", u64, 2, ma(d0[i], d1[i], d2[i]))
	V(4, "fmls v0.2d, v1.2d, v2.d[1]", u64, 2, ma(d0[i], d1[i] ^ NEG, d2[1])) V(5, "fmul v0.2s, v1.2s, v2.s[3]", u32, 2, mulf(w1[i], w2[3])) V(6, "fmulx s0, s1, v2.s[2]", u32, 1, ({ u32 x_ = w1[0], y_ = w2[2]; float p_ = flt(x_), q_ = flt(y_); (isinf(p_) && q_ == 0) || (p_ == 0 && isinf(q_)) ? ((x_ ^ y_) & 0x80000000u) | 0x40000000u : mulf(x_, y_); }))
	V(7, "fcmge v0.4s, v1.4s, v2.4s", u32, 4, flt(w1[i]) >= flt(w2[i]) ? ~0u : 0) V(8, "fcmgt v0.2d, v1.2d, v2.2d", u64, 2, dbl(d1[i]) > dbl(d2[i]) ? ~0ull : 0) V(9, "facgt v0.2d, v1.2d, v2.2d", u64, 2, fabs(dbl(d1[i])) > fabs(dbl(d2[i])) ? ~0ull : 0) V(10, "fcmge v0.4s, v1.4s, #0.0", u32, 4, flt(w1[i]) >= 0 ? ~0u : 0)
	V(11, "fcmle v0.4s, v1.4s, #0.0", u32, 4, flt(w1[i]) <= 0 ? ~0u : 0) V(12, "fcmgt v0.2d, v1.2d, #0.0", u64, 2, dbl(d1[i]) > 0 ? ~0ull : 0) V(13, "fcmeq v0.4s, v1.4s, #0.0", u32, 4, flt(w1[i]) == 0 ? ~0u : 0) V(14, "frintn v0.4s, v1.4s", u32, 4, frf(w1[i], 0)) V(15, "frintm v0.2d, v1.2d", u64, 2, fr(d1[i], 2)) V(16, "frintp v0.4s, v1.4s", u32, 4, frf(w1[i], 1))
	V(17, "frinta v0.4s, v1.4s", u32, 4, frf(w1[i], 4)) V(18, "frintx v0.2d, v1.2d\n frinti v0.2d, v0.2d\n frintz v0.2d, v0.2d", u64, 2, fr(d1[i], 0)) V(19, "fcvtms v0.4s, v1.4s", u32, 4, toi(flt(w1[i]), 2, 32, 0)) V(20, "fcvtpu v0.2d, v1.2d", u64, 2, toi(dbl(d1[i]), 1, 64, 1)) V(21, "fcvtn2 v0.4s, v1.2d", u32, 4, i < 2 ? w0[i] : isn(d1[i - 2]) ? (u32)(d1[i - 2] >> 63) << 31 | SNAN | (u32)(d1[i - 2] >> 29 & 0x3fffff) : unf((float)dbl(d1[i - 2])))
	V(22, "fcvtxn v0.2s, v1.2d", u32, 2, ({ u64 v_ = d1[i]; u32 q_; if (isn(v_)) q_ = (u32)(v_ >> 63) << 31 | SNAN | (u32)(v_ >> 29 & 0x3fffff); else { double d_ = dbl(v_); float f_ = (float)d_; q_ = unf(f_); if ((double)f_ != d_) { if (fabs((double)f_) > fabs(d_)) q_--; q_ |= 1; } } q_; }))
	V(23, "faddp d0, v1.2d", u64, 1, add(d1[0], d1[1])) V(24, "fmaxnmp s0, v1.2s", u32, 1, nmf(w1[0], w1[1], 0)) V(25, "fminnmv s0, v1.4s", u32, 1, nmf(nmf(w1[0], w1[1], 1), nmf(w1[2], w1[3], 1), 1)) V(26, "fneg v0.2d, v1.2d\n fabs v0.2d, v0.2d\n fsqrt v0.2d, v0.2d", u64, 2, isn(d1[i]) ? (d1[i] & ~NEG) | 1ull << 51 : un(sqrt(fabs(dbl(d1[i])))))
	V(27, "frsqrts v0.2d, v1.2d, v2.2d", u64, 2, (inf_(d1[i]) && zr(d2[i])) || (zr(d1[i]) && inf_(d2[i])) ? un(1.5) : ({ u64 t_ = ma(un(3.0), d1[i] ^ NEG, d2[i]); isn(t_) ? t_ : un(dbl(t_) / 2); }))
	FINISH
}
/* 近似の命令: 8 ビットの精度と、決まった値 */
T(o_est)
{
	G(0, "fmov s0, #1.0\n frecpe s0, s0\n fmov w8, s0\n fmov s0, #1.0\n frsqrte s0, s0\n fmov w12, s0\n add x8, x8, x12, lsl #32", 0x3f7f80003f7f8000ull)
	G(1, "and x12, x9, #0xfffffffffffff\n orr x12, x12, #0x3ff0000000000000\n fmov d0, x12\n frecpe d1, d0\n fmul d2, d0, d1\n fmov d3, #1.0\n fabd d2, d2, d3\n ldr d3, 8f\n fcmp d2, d3\n cset x8, lt\n fmov x12, d1\n tst x12, #0xfffffffffff\n cinc x8, x8, eq\n b 7f\n .p2align 3\n8: .double 0.00390625\n7:", 2)
	G(2, "and x12, x9, #0x1fffffffffffff\n orr x12, x12, #0x4000000000000000\n fmov d0, x12\n frsqrte d1, d0\n fmul d2, d1, d1\n fmul d2, d2, d0\n fmov d3, #1.0\n fabd d2, d2, d3\n ldr d3, 8f\n fcmp d2, d3\n cset x8, lt\n fmov x12, d1\n tst x12, #0xfffffffffff\n cinc x8, x8, eq\n b 7f\n .p2align 3\n8: .double 0.0078125\n7:", 2)
	G(3, "orr w12, w9, #0x80000000\n fmov s0, w12\n urecpe v0.2s, v0.2s\n fmov w8, s0\n umull x8, w8, w12\n lsr x8, x8, #54\n sub x8, x8, #510\n cmp x8, #5\n cset x8, lo\n fmov d0, xzr\n ursqrte v0.2s, v0.2s\n fmov w12, s0\n cmn w12, #1\n cinc x8, x8, eq", 2)
	G(4, "movi d0, #0\n frecpe d0, d0\n fmov x8, d0\n fmov d0, #-1.0\n frsqrte d0, d0\n fmov x12, d0\n add x8, x8, x12, lsr #8\n ldr s0, 8f\n frecpx s0, s0\n fmov w12, s0\n add x8, x8, x12\n b 7f\n .p2align 3\n8: .single 1.5\n7:", 0x7ff0000000000000ull + (0x7ff8000000000000ull >> 8) + 0x40000000)
	/* 非正規化数と、逆数が表せない数 */
	G(5, "mov w12, #0x00400000\n fmov s0, w12\n frecpe s0, s0\n fmov w8, s0\n mov w12, #0x00200000\n fmov s0, w12\n frecpe s0, s0\n fmov w12, s0\n add x8, x8, x12, lsl #32\n mov w12, #0x7f000000\n fmov s0, w12\n frecpe s0, s0\n fmov w12, s0\n eor x8, x8, x12", (0x7eff8000ull + (0x7f7f8000ull << 32)) ^ 0x003fe000ull)
	FINISH
}
T(o_vint)
{
	SRC (void)B0; (void)H0; (void)W0; (void)D0; (void)b0; (void)h0; (void)w0; (void)d0; (void)b1; (void)b2; (void)h1; (void)h2; (void)w1; (void)w2; (void)d1; (void)d2; (void)B1; (void)B2; (void)H1; (void)H2; (void)W1; (void)W2; (void)D1; (void)D2;
	V(0, "orn v0.16b, v1.16b, v2.16b", u64, 2, d1[i] | ~d2[i]) V(1, "cmhs v0.8h, v1.8h, v2.8h", u16, 8, h1[i] >= h2[i] ? 0xffff : 0) V(2, "cmge v0.2d, v1.2d, v2.2d", u64, 2, D1[i] >= D2[i] ? ~0ull : 0) V(3, "cmge v0.16b, v1.16b, #0", u8, 16, B1[i] >= 0 ? 255 : 0) V(4, "cmle v0.4s, v1.4s, #0", u32, 4, W1[i] <= 0 ? ~0u : 0) V(5, "cmgt d0, d1, #0", u64, 1, D1[0] > 0 ? ~0ull : 0)
	V(6, "mls v0.4s, v1.4s, v2.4s", u32, 4, w0[i] - w1[i] * w2[i]) V(7, "mla v0.8h, v1.8h, v2.h[7]", u16, 8, h0[i] + h1[i] * h2[7]) V(8, "mls v0.2s, v1.2s, v2.s[1]", u32, 2, w0[i] - w1[i] * w2[1]) V(9, "sabal v0.8h, v1.8b, v2.8b", u16, 8, h0[i] + (B1[i] > B2[i] ? B1[i] - B2[i] : B2[i] - B1[i])) V(10, "umlsl2 v0.4s, v1.8h, v2.8h", u32, 4, w0[i] - (u32)h1[i + 4] * h2[i + 4])
	V(11, "sqdmlal v0.2d, v1.2s, v2.2s", i64, 2, cl((i128)D0[i] + cl((i128)2 * W1[i] * W2[i], 64, 0), 64, 0)) V(12, "sqdmlsl2 v0.4s, v1.8h, v2.h[3]", i32, 4, cl((i128)W0[i] - cl((i128)2 * H1[i + 4] * H2[3], 32, 0), 32, 0)) V(13, "sqdmull d0, s1, s2", i64, 1, cl((i128)2 * W1[0] * W2[0], 64, 0)) V(14, "sqdmlal s0, h1, v2.h[5]", i32, 1, cl((i128)W0[0] + cl((i128)2 * H1[0] * H2[5], 32, 0), 32, 0))
	V(15, "sqrdmlah v0.4s, v1.4s, v2.s[2]", i32, 4, cl((((i128)W0[i] << 32) + (i128)2 * W1[i] * W2[2] + (1ll << 31)) >> 32, 32, 0)) V(16, "sqrdmlsh h0, h1, h2", i16, 1, cl((((i128)H0[0] << 16) - (i128)2 * H1[0] * H2[0] + (1 << 15)) >> 16, 16, 0)) V(17, "smull2 v0.2d, v1.4s, v2.s[3]", i64, 2, (i64)W1[i + 2] * W2[3]) V(18, "saddlv d0, v1.4s", i64, 1, (i64)W1[0] + W1[1] + W1[2] + W1[3])
	V(19, "sminv b0, v1.16b", i8, 1, ({ i8 m_ = 127; for (int k = 0; k < 16; k++) m_ = B1[k] < m_ ? B1[k] : m_; m_; })) V(20, "umaxv h0, v1.4h", u16, 1, ({ u16 m_ = 0; for (int k = 0; k < 4; k++) m_ = h1[k] > m_ ? h1[k] : m_; m_; })) V(21, "shll v0.4s, v1.4h, #16", u32, 4, (u32)h1[i] << 16) V(22, "rev64 v0.4s, v1.4s", u32, 4, w1[i ^ 1]) V(23, "rev16 v0.8b, v1.8b", u8, 8, b1[i ^ 1])
	V(24, "cls v0.4h, v1.4h", u16, 4, ({ int n_ = 0; while (n_ < 15 && (h1[i] >> (14 - n_) & 1) == h1[i] >> 15) n_++; n_; })) V(25, "not v0.8b, v1.8b", u8, 8, ~b1[i]) V(26, "ushl d0, d1, d2", u64, 1, ({ int s_ = B2[0]; s_ >= 64 || s_ <= -64 ? 0 : s_ >= 0 ? d1[0] << s_ : d1[0] >> -s_; })) V(27, "srshl v0.2d, v1.2d, v2.2d", i64, 2, ({ int s_ = B2[8 * i]; s_ >= 64 ? 0 : s_ >= 0 ? (i64)(d1[i] << s_) : s_ < -64 ? 0 : (i64)(((i128)D1[i] + ((i128)1 << (-s_ - 1))) >> -s_); }))
	FINISH
}
T(o_vshift)
{
	SRC (void)B0; (void)H0; (void)W0; (void)D0; (void)b0; (void)h0; (void)w0; (void)d0; (void)b1; (void)b2; (void)h1; (void)h2; (void)w1; (void)w2; (void)d1; (void)d2; (void)B1; (void)B2; (void)H1; (void)H2; (void)W1; (void)W2; (void)D1; (void)D2;
	V(0, "srshr v0.2d, v1.2d, #64", i64, 2, (i64)(((i128)D1[i] + ((i128)1 << 63)) >> 64)) V(1, "ursra v0.4h, v1.4h, #16", u16, 4, h0[i] + (u16)(((u32)h1[i] + 0x8000) >> 16)) V(2, "ssra d0, d1, #9", i64, 1, (u64)D0[0] + (u64)(D1[0] >> 9)) V(3, "sri v0.2d, v1.2d, #64", u64, 2, d0[i]) V(4, "sri v0.8h, v1.8h, #5", u16, 8, (h0[i] & 0xf800) | h1[i] >> 5) V(5, "sli d0, d1, #63", u64, 1, (d0[0] & ~NEG) | d1[0] << 63)
	V(6, "sqshl v0.4s, v1.4s, #7", i32, 4, cl((i128)W1[i] << 7, 32, 0)) V(7, "uqshl b0, b1, #3", u8, 1, cl((i128)b1[0] << 3, 8, 1)) V(8, "sqshlu v0.2d, v1.2d, #2", u64, 2, D1[i] < 0 ? 0 : D1[i] >> 62 ? ~0ull : d1[i] << 2) V(9, "sqshrn s0, d1, #20", i32, 1, cl(D1[0] >> 20, 32, 0)) V(10, "uqrshrn2 v0.16b, v1.8h, #3", u8, 16, i < 8 ? b0[i] : cl(((u32)h1[i - 8] + 4) >> 3, 8, 1)) V(11, "sqrshrun h0, s1, #9", u16, 1, cl(((i64)W1[0] + 256) >> 9, 16, 1))
	V(12, "sshll2 v0.2d, v1.4s, #13", i64, 2, (i64)W1[i + 2] * 8192) V(13, "scvtf v0.2d, v1.2d, #10", u64, 2, un((double)D1[i] / 1024)) V(14, "ucvtf s0, s1, #32", u32, 1, unf((float)w1[0] * 0x1p-32f)) V(15, "fcvtzs v0.2d, v1.2d, #5", u64, 2, toi(dbl(d1[i]) * 32, 3, 64, 0)) V(16, "fcvtzu s0, s1, #16", u32, 1, toi((double)flt(w1[0]) * 65536, 3, 32, 1))
	V(17, "uqxtn b0, h1", u8, 1, h1[0] > 255 ? 255 : h1[0]) V(18, "sqxtun2 v0.4s, v1.2d", u32, 4, i < 2 ? w0[i] : cl(D1[i - 2], 32, 1)) V(19, "suqadd v0.4s, v1.4s", i32, 4, cl((i128)W0[i] + w1[i], 32, 0)) V(20, "usqadd d0, d1", u64, 1, cl((i128)d0[0] + D1[0] > (((i128)1 << 64) - 1) ? ((i128)1 << 64) - 1 : (i128)d0[0] + D1[0], 64, 1)) V(21, "sqabs v0.2d, v1.2d", i64, 2, cl(D1[i] < 0 ? -(i128)D1[i] : D1[i], 64, 0)) V(22, "sqneg h0, h1", i16, 1, cl(-(int)H1[0], 16, 0))
	V(23, "addp d0, v1.2d", u64, 1, d1[0] + d1[1]) V(24, "abs d0, d1", u64, 1, D1[0] < 0 ? 0 - d1[0] : d1[0]) V(25, "uqsub s0, s1, s2", u32, 1, w1[0] > w2[0] ? w1[0] - w2[0] : 0) V(26, "sqrshl d0, d1, d2", i64, 1, ({ int s_ = B2[0]; s_ >= 64 ? (D1[0] == 0 ? 0 : D1[0] < 0 ? INT64_MIN : INT64_MAX) : s_ >= 0 ? cl((i128)D1[0] * ((i128)1 << s_), 64, 0) : s_ < -64 ? 0 : (i64)(((i128)D1[0] + ((i128)1 << (-s_ - 1))) >> -s_); })) V(27, "sqdmulh s0, s1, v2.s[1]", i32, 1, cl((i128)2 * W1[0] * W2[1] >> 32, 32, 0))
	FINISH
}
T(o_vmisc)
{
	SRC (void)B0; (void)H0; (void)W0; (void)D0; (void)b0; (void)h0; (void)w0; (void)d0; (void)b1; (void)b2; (void)h1; (void)h2; (void)w1; (void)w2; (void)d1; (void)d2; (void)B1; (void)B2; (void)H1; (void)H2; (void)W1; (void)W2; (void)D1; (void)D2;
	V(0, "movi v0.4s, #0xab, msl #16", u32, 4, 0xabffff) V(1, "mvni v0.4s, #0x12, msl #8", u32, 4, ~0x12ffu) V(2, "movi v0.2d, #0xff00ffff00ff00ff", u64, 2, 0xff00ffff00ff00ffull) V(3, "bic v0.8h, #0x5a, lsl #8", u16, 8, h0[i] & ~0x5a00) V(4, "orr v0.2s, #0x3c, lsl #24", u32, 2, w0[i] | 0x3c000000) V(5, "mvni v0.4h, #0x81", u16, 4, ~0x81) V(6, "fmov v0.2d, #-3.5", u64, 2, un(-3.5)) V(7, "fmov v0.4s, #0.125", u32, 4, unf(0.125f)) V(8, "movi d0, #0xff0000000000ff00", u64, 1, 0xff0000000000ff00ull) V(9, "movi v0.8b, #0x77", u8, 8, 0x77)
	V(10, "tbl v0.8b, {v1.16b, v2.16b}, v0.8b", u8, 8, b0[i] < 32 ? buf[b0[i]] : 0) V(11, "ext v0.8b, v1.8b, v2.8b, #3", u8, 8, i < 5 ? b1[i + 3] : b2[i - 5]) V(12, "ins v0.h[5], v1.h[2]", u16, 8, i == 5 ? h1[2] : h0[i]) V(13, "dup b0, v1.b[13]", u8, 1, b1[13]) V(14, "zip2 v0.2d, v1.2d, v2.2d", u64, 2, i ? d2[1] : d1[1]) V(15, "uzp2 v0.4h, v1.4h, v2.4h", u16, 4, i < 2 ? h1[2 * i + 1] : h2[2 * i - 3]) V(16, "trn2 v0.4s, v1.4s, v2.4s", u32, 4, i & 1 ? w2[i] : w1[i + 1])
	V(17, "pmull2 v0.8h, v1.16b, v2.16b", u16, 8, ({ unsigned r_ = 0; for (int k = 0; k < 8; k++) if (b2[i + 8] >> k & 1) r_ ^= (unsigned)b1[i + 8] << k; r_; })) V(18, "bif v0.16b, v1.16b, v2.16b", u64, 2, (d0[i] & d2[i]) | (d1[i] & ~d2[i])) V(19, "bit v0.8b, v1.8b, v2.8b", u64, 1, (d1[0] & d2[0]) | (d0[0] & ~d2[0])) V(20, "xar v0.2d, v1.2d, v2.2d, #0", u64, 2, d1[i] ^ d2[i])
	V(21, "smov x12, v1.s[3]\n smov w13, v1.b[7]\n umov w14, v1.h[6]\n add x12, x12, x13\n add x12, x12, x14\n fmov d0, x12", u64, 1, (u64)(i64)W1[3] + (u32)(i32)B1[7] + h1[6]) V(22, "ins v0.b[9], w12\n ins v0.b[9], wzr", u8, 16, i == 9 ? 0 : b0[i])
	FINISH
}
/* 複素数の積和 (FCMLA) と、半精度の 2 つ・3 つ・縮約。ほどよい大きさの値だけを入れる */
T(o_cplx)
{
	float *f = (float *)buf; for (int k = 0; k < 12; k++) f[k] = (float)((i32 *)buf)[k] * 0x1p-20f;
#define RS(name, ...) V(name, __VA_ARGS__)
	MODEL(float *n = f; float *m = f + 4; float *d = f + 8;)
#define CM(k, rot, r, j) V(k, "fcmla v0.4s, v1.4s, v2.4s, #" #rot, float, 4, ({ int e = i & ~1; i & 1 ? (r) : (j); }))
	V(0, "fcmla v0.4s, v1.4s, v2.4s, #0", float, 4, __builtin_fmaf(n[i & ~1], m[i], d[i])) V(1, "fcmla v0.4s, v1.4s, v2.4s, #90", float, 4, i & 1 ? __builtin_fmaf(n[i], m[i - 1], d[i]) : __builtin_fmaf(n[i + 1], -m[i + 1], d[i])) V(2, "fcmla v0.4s, v1.4s, v2.4s, #180", float, 4, __builtin_fmaf(n[i & ~1], -m[i], d[i])) V(3, "fcmla v0.4s, v1.4s, v2.4s, #270", float, 4, i & 1 ? __builtin_fmaf(n[i], -m[i - 1], d[i]) : __builtin_fmaf(n[i + 1], m[i + 1], d[i]))
	V(4, "fcmla v0.4s, v1.4s, v2.s[1], #90", float, 4, i & 1 ? __builtin_fmaf(n[i], m[2], d[i]) : __builtin_fmaf(n[i + 1], -m[3], d[i])) V(5, "fcadd v0.4s, v1.4s, v2.4s, #90", float, 4, i & 1 ? n[i] + m[i - 1] : n[i] - m[i + 1]) V(6, "fcadd v0.2d, v1.2d, v2.2d, #270\n fcmeq v0.2d, v0.2d, v0.2d\n movi v0.2d, #0", u64, 2, 0)
	V(7, "fcvtn v1.4h, v1.4s\n fcvtn2 v1.8h, v2.4s\n fcvtl v0.4s, v1.4h\n fcvtl2 v3.4s, v1.8h\n fadd v0.4s, v0.4s, v3.4s\n fmov v3.4h, #1.0\n fmaxv h3, v1.8h\n movi v3.2d, #0", float, 4, ({ _Float16 p_ = (_Float16)n[i], q_ = (_Float16)m[i]; (float)p_ + (float)q_; }))
	V(8, "fcvtn v1.4h, v1.4s\n fcvtn2 v1.8h, v2.4s\n fminv h0, v1.8h\n fcvt s0, h0", float, 1, ({ float v_ = INFINITY; for (int k = 0; k < 8; k++) { float t_ = (float)(_Float16)f[k]; v_ = t_ < v_ ? t_ : v_; } v_; }))
	V(9, "fcvtn v1.4h, v1.4s\n fcvtn v2.4h, v2.4s\n frintm v1.4h, v1.4h\n fneg v1.4h, v1.4h\n fmul v1.4h, v1.4h, v2.h[1]\n fcvtl v0.4s, v1.4h", float, 4, (float)(_Float16)(-floorf((float)(_Float16)n[i]) * (float)(_Float16)m[1]))
	V(10, "fcvt h1, s1\n fcvt h2, s2\n fadd h0, h1, h2\n fsqrt h0, h0\n fmul h0, h0, h0\n movi v0.2d, #0", u64, 2, 0)
	V(11, "fcvtn v1.4h, v1.4s\n fcvtn v2.4h, v2.4s\n fmlsl v0.4s, v1.4h, v2.h[2]", float, 4, __builtin_fmaf(-(float)(_Float16)n[i], (float)(_Float16)m[2], d[i]))
	FINISH
}
/* 半精度の積和の、1 回で丸める端: (1 + 2^-10) * x + (とても小さい数) */
T(o_hfma)
{
	/* 積の落ちる 10 ビットがちょうど半分 (0x200) になる組にして、足す小さな数が丸めの向きを決めるようにする */
	G(0, "mov x15, #10\n udiv x14, x9, x15\n msub x14, x14, x15, x9\n mov x13, #1\n lsl x12, x13, x14\n mov x15, #9\n sub x15, x15, x14\n lsl x13, x13, x15\n orr w12, w12, #0x3c00\n fmov h0, w12\n mov w15, #0x7400\n orr w13, w13, w15\n fmov h1, w13\n mov w15, #0x83ff\n and w14, w11, w15\n fmov h2, w14\n fmadd h0, h0, h1, h2\n fmov w8, h0",
	  ({ /* 整数で正確に。単位は 2^-24 */ i128 p_ = (i128)(0x400 | 1 << a % 10) * (0x400 | 1 << (9 - a % 10)) << 18, s_ = c & 0x3ff; p_ += c >> 15 & 1 ? -s_ : s_; int e_ = 0; i128 t_ = p_; while (t_ >> 11) { t_ >>= 1; e_++; } i128 h_ = (i128)1 << (e_ - 1), r_ = p_ & (((i128)1 << e_) - 1); t_ += r_ > h_ || (r_ == h_ && (t_ & 1)); ((u64)e_ << 10) + (u64)t_; }))
	FINISH
}

#define CASES(X) X(o_int) X(o_flag) X(o_mem) X(o_fp) X(o_fpsp) X(o_qc) X(o_fcvt) X(o_round) X(o_vfp) X(o_est) X(o_vint) X(o_vshift) X(o_vmisc) X(o_cplx) X(o_hfma)
typedef u64 (*casefn)(u64, u64, u64, u8 *);
#define PTR(n) n,
#define STR(n) #n,
extern const casefn a64_ops[];
const casefn a64_ops[] = {CASES(PTR) 0};
#ifndef __aarch64__
extern const char *const a64_opnames[];
const char *const a64_opnames[] = {CASES(STR) 0};
#endif
