/*
 * SPDX-License-Identifier: MIT
 *
 * arm64 のインタプリタ (src/a64) の答え合わせに使う関数。同じファイルを arm64 (clang、いくつかの最適化) と x86_64 (ネイティブ) で
 * ビルドし、a64test.c が同じ入力を入れて、戻り値と buf (512 バイト) を比べる。C の決まりに無い動き (未定義の動作) は使わない。
 * X(名前) の並びが試験の一覧。A64_NEON の中は、arm の側だけ NEON や暗号の組み込み関数を使い、x86 の側は素の C で同じ計算をする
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
#ifdef __aarch64__
#include <arm_neon.h>
#include <arm_acle.h>
#define ARM 1
#else
#define ARM 0
#endif
#define T(name) u64 name(u64 a, u64 b, u64 c, u8 *buf); u64 name(u64 a, u64 b, u64 c, u8 *buf)
#define NI __attribute__((noinline))

void *memcpy(void *d, const void *s, size_t n);
void *memset(void *d, int v, size_t n);
#if ARM
NI void *memcpy(void *restrict d, const void *restrict s, size_t n)
{
	u8 *p = d;
	const u8 *q = s;
	while (n--) {
		*p++ = *q++;
		__asm__ volatile("" : : : "memory");
	}
	return d;
}
NI void *memset(void *d, int v, size_t n)
{
	u8 *p = d;
	while (n--) {
		*p++ = (u8)v;
		__asm__ volatile("" : : : "memory");
	}
	return d;
}
#endif
static inline double dbl(u64 v) { double d; memcpy(&d, &v, 8); return d; }
static inline u64 undbl(double d) { u64 v; memcpy(&v, &d, 8); return v; }
static inline float flt(u32 v) { float d; memcpy(&d, &v, 4); return d; }
static inline u32 unflt(float d) { u32 v; memcpy(&v, &d, 4); return v; }
/* NaN の符号と中身は arm と x86 で違うので、ここでは 1 つの値にそろえる */
static inline u64 nd(double d) { return d != d ? 0x7ff8000000000000ull : undbl(d); }
static inline u32 nf(float f) { return f != f ? 0x7fc00000u : unflt(f); }

/* --- 整数 --- */
T(i_arith) { return (a + b) * c - (a ^ b) + (a & ~c) + (b | ~a); }
T(i_arith32) { u32 x = (u32)a, y = (u32)b, z = (u32)c; return (u32)((x + y) * z - (x ^ y) + (x & ~z)) + (u64)(u32)(y | ~x) * 3; }
T(i_flags)
{
	u64 r = 0;
	r = r * 3 + (a < b) + 2 * ((i64)a < (i64)b) + 4 * (a == c) + 8 * ((i64)b >= (i64)c);
	r = r * 31 + ((u32)a < (u32)b) + 2 * ((i32)a <= (i32)b) + 4 * ((u32)a > (u32)c) + 8 * ((i32)b > (i32)c);
	if ((i64)a > 5 && b < 100) r += 7;
	if ((i32)a < -3 || (u32)b > 0x80000000u) r ^= 0x55;
	if (a & b & 0xff00) r += 1000;
	return r;
}
T(i_overflow)
{
	i64 x, y, z; i32 p, q, s; u64 u, v;
	int o = __builtin_add_overflow((i64)a, (i64)b, &x) | __builtin_sub_overflow((i64)a, (i64)c, &y) << 1 | __builtin_mul_overflow((i64)a, (i64)b, &z) << 2;
	o |= __builtin_add_overflow((i32)a, (i32)b, &p) << 3 | __builtin_sub_overflow((i32)a, (i32)c, &q) << 4 | __builtin_mul_overflow((i32)a, (i32)b, &s) << 5;
	o |= __builtin_add_overflow(a, b, &u) << 6 | __builtin_sub_overflow(a, b, &v) << 7;
	return (u64)x + (u64)y * 3 + (u64)z * 5 + (u32)p + (u32)q + (u32)s + u + v + ((u64)o << 40);
}
T(i_div)
{
	u64 d = c | 1; i64 e = (i64)b | 1; u32 f = (u32)c | 1; i32 g = (i32)b | 1;
	u64 r = a / d + a % d * 3;
	if (!(e == -1 && (i64)a == INT64_MIN)) r += (u64)((i64)a / e) + (u64)((i64)a % e) * 5;
	r += (u32)a / f + (u32)a % f * 7;
	if (!(g == -1 && (i32)a == INT32_MIN)) r += (u64)(i64)((i32)a / g) + (u64)(i64)((i32)a % g) * 9;
	return r + a / 10 + (u64)((i64)b / 7) + (u32)c / 1000003;
}
T(i_mul128)
{
	unsigned __int128 p = (unsigned __int128)a * b + c; __int128 q = (__int128)(i64)a * (i64)b - (i64)c;
	p += (unsigned __int128)c << 64; q ^= (__int128)(i64)a << 3;
	return (u64)(p >> 64) ^ (u64)p ^ (u64)(q >> 64) * 3 ^ (u64)q * 5 ^ (u64)(p >> (c & 127));
}
T(i_mull) { return (u64)(u32)a * (u32)b + (u64)((i64)(i32)a * (i32)c) - (u64)(u32)b * (u32)c - (u64)((i64)(i32)b * (i32)a) + a * 45 - (u64)((i64)(i16)a * (i16)b); }
T(i_shift)
{
	unsigned n = c & 63, m = c & 31;
	u64 r = (a << n) ^ (b >> n) ^ (u64)((i64)a >> n) ^ (n ? a >> n | a << (64 - n) : a);
	u32 x = (u32)a, y = (u32)b;
	r += (u32)(x << m) ^ (y >> m) ^ (u32)((i32)x >> m) ^ (m ? y >> m | y << (32 - m) : y);
	return r + (a << 13 | b >> 51) + (u32)(x << 7 | y >> 25);
}
T(i_bitfield)
{
	struct { u64 p : 5, q : 13, r : 20, s : 26; } f; struct { i64 p : 7, q : 21, r : 36; } g;
	memcpy(&f, &a, 8); memcpy(&g, &b, 8);
	u64 t = f.p * 3 + f.q * 5 + f.r * 7 + f.s; t += (u64)(i64)g.p + (u64)(i64)g.q * 3 + (u64)(i64)g.r * 5;
	f.q = c; f.s = b; g.p = (i64)(c & 63); g.q = (i64)(a & 0xfffff);
	u64 x, y; memcpy(&x, &f, 8); memcpy(&y, &g, 8);
	return t ^ x ^ y * 3 ^ (a & 0xff00ff00ff00ff00ull) ^ (b | 0x3ffc000000000ull) ^ (c ^ 0x5555555555555555ull);
}
T(i_bits)
{
	u64 r = (u64)__builtin_clzll(a | 1) + (u64)__builtin_ctzll(b | 1ull << 63) * 3 + (u64)__builtin_clz((u32)c | 1) * 5 + (u64)__builtin_popcountll(a) * 7;
	return r + __builtin_bswap64(a) + __builtin_bswap32((u32)b) + __builtin_bswap16((u16)c) + (u64)(__builtin_clzll((a ^ (u64)((i64)a >> 63)) << 1 | 1));
}
T(i_ext) { return (u64)(i8)a + (u64)(i16)b * 3 + (u64)(i64)(i32)c * 5 + (u8)b * 7 + (u16)a * 9 + (a + (u64)(i64)(i8)b * 8) + (b - ((u64)(u32)c << 3)) + (c + ((u64)(u16)a << 2)); }
T(i_csel)
{
	u64 r = a < b ? c : c + 1; r += (i64)a > (i64)c ? ~b : b; r ^= a == b ? 0 - c : c; r += (i32)a != (i32)b; r -= a > c ? (u64)-1 : 0;
	return r + (b ? a : 17) + (i64)((i64)a < 0 ? 0 - a : a);
}
T(i_switch)
{
	u64 r = a;
	for (int k = 0; k < 8; k++)
		switch (r % 11) {
		case 0: r += b; break; case 1: r ^= c; break; case 2: r = r * 3 + 1; break; case 3: r -= 77; break; case 4: r = r >> 3 | r << 61; break;
		case 5: r = ~r; break; case 6: r += r << 5; break; case 7: r ^= r >> 7; break; case 8: r *= b | 1; break; case 9: r -= c; break; default: r++; break;
		}
	return r;
}
static NI u64 fib(u64 n) { return n < 2 ? n : fib(n - 1) + fib(n - 2); }
static NI u64 many(u64 a, u32 b, u16 c, u8 d, i64 e, i32 f, i16 g, i8 h, u64 i, u32 j, u8 k) { return a + b * 2u + c * 3u + d * 5u + (u64)e * 7 + (u64)(i64)f * 11 + (u64)(i64)g * 13 + (u64)(i64)h * 17 + i * 19 + j * 23u + k * 29u; }
T(i_call) { return fib(a % 15) + many(a, (u32)b, (u16)c, (u8)a, (i64)b, (i32)c, (i16)a, (i8)b, c, (u32)a, (u8)c); }
/* 深い呼び出し (JIT の戻り番地の置き場 2,048 段を超える)。BL と BLR を交互に。呼んだ後に volatile へ書くので、ループには直されない */
static NI u64 deep(u64 n, u64 x, volatile u64 *p)
{
	u64 (*volatile f)(u64, u64, volatile u64 *) = deep;
	if (!n)
		return x;
	u64 r = n & 1 ? f(n - 1, x * 31 + n, p) : deep(n - 1, x * 31 + n, p);
	*p += r ^ n;
	return r + (n << 3);
}
T(i_deep) { volatile u64 s = b; u64 r = deep(2500 + a % 2000, c, &s); return r ^ s; }
/* BL だけの深い呼び出し: 共有キャッシュの分のファイルの形では、積みすぎを呼ぶ側でなく呼ばれる入口で見る (jit.c の ras_check)。run.sh が、受けた数も見る */
static NI u64 deepbl(u64 n, u64 x, volatile u64 *p)
{
	if (!n)
		return x;
	u64 r = deepbl(n - 1, x * 31 + n, p);
	*p += r ^ n;
	return r + (n << 3);
}
T(i_deepbl) { volatile u64 s = b; u64 r = deepbl(2500 + a % 2000, c, &s); return r ^ s; }
/* 大域の変数を読む: adrp と、同じレジスタへの ldr の組 (基点から作る形では、番地をレジスタに作らずに基点から直に読む。jit.c の dp_imm) */
static volatile u64 g_one = 0x0123456789abcdefull;
static volatile u32 g_two = 0x89abcdefu;
T(i_global) { u64 x = g_one; u32 y = g_two; return (x ^ a) + (y ^ (u32)b) * c; }
static u64 op_add(u64 a, u64 b) { return a + b; }
static u64 op_xor(u64 a, u64 b) { return a ^ b * 3; }
static u64 op_rsb(u64 a, u64 b) { return b - a; }
typedef u64 (*opfn)(u64, u64);
T(i_fnptr) { opfn t[3]; t[0] = op_add; t[1] = op_xor; t[2] = op_rsb; opfn volatile *v = t; return v[a % 3](b, c) + v[b % 3](a, c) * 3; }
T(i_crc)
{
#if ARM && defined(__ARM_FEATURE_CRC32)
	u32 r = __crc32d((u32)c, a); r = __crc32w(r, (u32)b); r = __crc32h(r, (u16)a); r = __crc32b(r, (u8)b);
	u32 s = __crc32cd((u32)a, c); s = __crc32cw(s, (u32)a); s = __crc32ch(s, (u16)b); s = __crc32cb(s, (u8)c);
#else
	u32 r = (u32)c, s = (u32)a;
#define CR(x, v, n, p) for (int k = 0; k < (n); k++) { x ^= (u32)((v) >> k & 1); x = x & 1 ? x >> 1 ^ (p) : x >> 1; }
	CR(r, a, 64, 0xedb88320u) CR(r, (u32)b, 32, 0xedb88320u) CR(r, (u16)a, 16, 0xedb88320u) CR(r, (u8)b, 8, 0xedb88320u)
	CR(s, c, 64, 0x82f63b78u) CR(s, (u32)a, 32, 0x82f63b78u) CR(s, (u16)b, 16, 0x82f63b78u) CR(s, (u8)c, 8, 0x82f63b78u)
#endif
	return (u64)r << 32 | s;
}

/* --- メモリ --- */
T(m_sizes)
{
	u64 r = 0; i8 *p = (i8 *)buf; unsigned i = a & 63;
	r += (u64)p[i] + buf[i + 1]; r ^= (u64)((i16 *)buf)[i] * 3 + ((u16 *)buf)[i + 2]; r += (u64)((i32 *)buf)[i] * 5 + ((u32 *)buf)[i + 3];
	r ^= ((u64 *)buf)[i & 31]; buf[i + 70] = (u8)b; ((u16 *)buf)[i + 80] = (u16)c; ((u32 *)buf)[i + 40] = (u32)b; ((u64 *)buf)[(i & 15) + 44] = r;
	u64 t; memcpy(&t, buf + (b & 255), 8); memcpy(buf + (c & 255), &r, 8); return r + t;
}
struct big { u64 a, b; u32 c; u16 d; u8 e[11]; };
static NI struct big mk(u64 a, u64 b, u64 c) { struct big s = {a, b, (u32)c, (u16)a, {1, 2, 3, (u8)b}}; s.e[9] = (u8)c; return s; }
T(m_struct) { struct big s = mk(a, b, c), t = s; t.b += s.a; t.e[c % 11]++; memcpy(buf + 8, &t, 35); memcpy(buf + 64, &s, 35); return t.b + t.e[b % 11]; }
T(m_sort)
{
	u32 *v = (u32 *)buf; int n = 60;
	v[a % 60] ^= (u32)b; v[b % 60] += (u32)c;
	for (int i = 1; i < n; i++) { u32 t = v[i]; int j = i - 1; while (j >= 0 && v[j] > t) { v[j + 1] = v[j]; j--; } v[j + 1] = t; }
	return v[c % 60];
}
T(m_string)
{
	char *s = (char *)buf; size_t n = 0; buf[200 + a % 56] = 0; while (s[n]) n++;
	u64 h = 14695981039346656037ull; for (size_t i = 0; i < n; i++) h = (h ^ (u8)s[i]) * 1099511628211ull;
	for (size_t i = 0; i < n / 2; i++) { char t = s[i]; s[i] = s[n - 1 - i]; s[n - 1 - i] = t; }
	return h + n + b + c;
}
T(m_atomic)
{
	u64 *p = (u64 *)buf; u32 *q = (u32 *)(buf + 64); u16 *h = (u16 *)(buf + 96); u8 *o = buf + 120; u64 r = 0;
	r += __atomic_fetch_add(p, a, __ATOMIC_SEQ_CST); r ^= __atomic_fetch_and(p + 1, b, __ATOMIC_ACQ_REL); r += __atomic_fetch_or(p + 2, c, __ATOMIC_RELAXED); r ^= __atomic_fetch_xor(p + 3, a, __ATOMIC_ACQUIRE);
	r += __atomic_fetch_sub(q, (u32)b, __ATOMIC_SEQ_CST); r ^= __atomic_exchange_n(q + 1, (u32)c, __ATOMIC_RELEASE); r += __atomic_fetch_add(h, (u16)a, __ATOMIC_RELAXED); r ^= __atomic_fetch_or(o, (u8)b, __ATOMIC_SEQ_CST);
	u64 e = a & 1 ? p[4] : b; r += (u64)__atomic_compare_exchange_n(p + 4, &e, c, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST) * 3 + e;
	u32 f = b & 1 ? q[3] : (u32)a; r += (u64)__atomic_compare_exchange_n(q + 3, &f, (u32)b, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED) * 5 + f;
	u8 g = c & 1 ? o[3] : (u8)a; r += (u64)__atomic_compare_exchange_n(o + 3, &g, (u8)c, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST) * 7 + g;
	__atomic_store_n(p + 5, r, __ATOMIC_RELEASE); __atomic_thread_fence(__ATOMIC_SEQ_CST); return r + __atomic_load_n(p + 6, __ATOMIC_ACQUIRE) + __atomic_load_n(o + 5, __ATOMIC_SEQ_CST);
}
T(m_atomicmm)
{
	u64 *p = (u64 *)buf; i32 *q = (i32 *)(buf + 64); u64 r = 0;
#if ARM && defined(__ARM_FEATURE_ATOMICS)
	u64 t; u32 w;
#define LS(op, sx, o, v, reg) __asm__ volatile(op " %" sx "1, %" sx "0, [%2]" : "=r"(o) : "r"(v), "r"(reg) : "memory"); r = r * 3 + o;
	LS("ldsmaxal", "x", t, a, p) LS("ldumin", "x", t, b, p + 1) LS("ldsmina", "x", t, c, p + 2) LS("ldumaxl", "x", t, a, p + 3)
	LS("ldsmax", "w", w, (u32)a, q) LS("ldumin", "w", w, (u32)b, q + 1) LS("ldsminh", "w", w, (u32)c, q + 2) LS("ldumaxb", "w", w, (u32)a, q + 3) LS("ldclr", "x", t, b, p + 12) LS("swph", "w", w, (u32)c, q + 10)
	register u64 x0 __asm__("x0") = b & 1 ? p[14] : a, x1 __asm__("x1") = p[15]; register u64 x2 __asm__("x2") = a, x3 __asm__("x3") = c;
	__asm__ volatile("caspal x0, x1, x2, x3, [%4]" : "+r"(x0), "+r"(x1) : "r"(x2), "r"(x3), "r"(p + 14) : "memory"); r = r * 3 + x0; r = r * 3 + x1;
#else
#define MM(p, t, v, cmp) { t o = *(t *)(p), n = (t)(v); *(t *)(p) = o cmp n ? o : n; r = r * 3 + (sizeof(t) == 8 ? (u64)o : sizeof(t) == 4 ? (u32)o : sizeof(t) == 2 ? (u16)o : (u8)o); }
	MM(p, i64, a, >) MM(p + 1, u64, b, <) MM(p + 2, i64, c, <) MM(p + 3, u64, a, >) MM(q, i32, a, >) MM(q + 1, u32, b, <) MM(q + 2, i16, c, <) MM(q + 3, u8, a, >)
	r = r * 3 + p[12]; p[12] &= ~b; u16 *h = (u16 *)(q + 10); r = r * 3 + *h; *h = (u16)c;
	u64 e0 = b & 1 ? p[14] : a, e1 = p[15], o0 = p[14], o1 = p[15]; if (o0 == e0 && o1 == e1) { p[14] = a; p[15] = c; } r = r * 3 + o0; r = r * 3 + o1;
#endif
	return r;
}
T(m_wide) { unsigned __int128 *p = (unsigned __int128 *)buf; p[a & 7] += p[b & 7] * 3; p[(a >> 8 & 7) + 8] ^= p[c & 7]; return (u64)(p[a & 7] >> 64) + (u64)p[b & 15]; }

/* --- 自動でベクターになる輪 --- */
#define LOOP(name, t, n, expr) T(name) { t *restrict x = (t *)buf, *restrict y = (t *)(buf + 160), *restrict z = (t *)(buf + 320); t k = (t)a, l = (t)b; \
	(void)k; (void)l; for (int i = 0; i < (n); i++) z[i] = (t)(expr); return (u64)z[c % (n)]; }
LOOP(v_u8, u8, 150, (x[i] + y[i]) * 3 - (x[i] > y[i] ? x[i] : k) + (u8)(y[i] >> 3))
LOOP(v_i8, i8, 150, (x[i] < y[i] ? x[i] : y[i]) + (x[i] >> 2) - (x[i] < 0 ? -x[i] : x[i]) + l)
LOOP(v_u16, u16, 75, x[i] * y[i] + (x[i] ^ k) - (x[i] & ~y[i]) + (u16)(x[i] << 3))
LOOP(v_i16, i16, 75, (x[i] > y[i] ? x[i] - y[i] : y[i] - x[i]) + ((x[i] * y[i]) >> 15) + (x[i] == y[i] ? k : l))
LOOP(v_u32, u32, 37, x[i] * y[i] + (x[i] >> 7 | x[i] << 25) - (x[i] < y[i] ? k : l) + (y[i] >> (x[i] & 31)))
LOOP(v_i32, i32, 37, (i32)((u32)x[i] + (u32)y[i] * 5u) ^ (x[i] >> 3) ^ (x[i] >= y[i] ? k : y[i]))
LOOP(v_u64, u64, 18, x[i] + (y[i] << 5) - (x[i] > y[i] ? k : l) + (x[i] ^ (y[i] >> 9)) + x[i] * y[i])
LOOP(v_i64, i64, 18, (i64)((u64)x[i] - (u64)y[i]) ^ ((i64)x[i] >> 5) ^ (x[i] < y[i] ? k : l))
T(v_widen)
{
	u8 *x = buf; i16 *y = (i16 *)(buf + 160); u32 *z = (u32 *)(buf + 320); u64 s = 0; i64 t = 0; u32 w = 0;
	for (int i = 0; i < 40; i++) z[i] = (u32)(x[i] * 257 + y[i]);
	for (int i = 0; i < 150; i++) { s += x[i]; w += (u32)(x[i] * x[149 - i]); }
	for (int i = 0; i < 70; i++) t += (i64)y[i] * y[69 - i];
	return s * 3 + (u64)t + w + a + b + c;
}
T(v_narrow) { u32 *x = (u32 *)buf; u16 *y = (u16 *)(buf + 256); u8 *z = buf + 400; for (int i = 0; i < 48; i++) { y[i] = (u16)(x[i] >> (a & 15)); z[i] = (u8)(x[i] > 255 ? 255 : x[i]); } return y[b % 48] + z[c % 48]; }
T(v_shuffle) { u8 *restrict x = buf, *restrict z = buf + 256; for (int i = 0; i < 48; i++) { z[4 * i] = x[3 * i + 2]; z[4 * i + 1] = x[3 * i + 1]; z[4 * i + 2] = x[3 * i]; z[4 * i + 3] = (u8)a; } for (int i = 0; i < 64; i++) { x[2 * i] ^= z[i]; x[2 * i + 1] += z[127 - i]; } return z[b % 192] + x[c % 128]; }
T(v_minmax)
{
	i8 m1 = 127; u16 m2 = 0; i32 m3 = INT32_MIN; u32 o = 0, n = ~0u;
	for (int i = 0; i < 128; i++) m1 = (i8)buf[i] < m1 ? (i8)buf[i] : m1;
	for (int i = 0; i < 100; i++) m2 = ((u16 *)buf)[i] > m2 ? ((u16 *)buf)[i] : m2;
	for (int i = 0; i < 64; i++) { i32 v = ((i32 *)buf)[i]; m3 = v > m3 ? v : m3; o |= (u32)v; n &= (u32)v; }
	return (u64)m1 + m2 * 3u + (u64)(i64)m3 * 5 + o + n + a + b + c;
}

/* --- 浮動小数点 --- */
T(f_arith) { double x = dbl(a), y = dbl(b), z = dbl(c); u64 *r = (u64 *)buf; r[0] = nd(x + y); r[1] = nd(x - z); r[2] = nd(x * y); r[3] = nd(y / z); r[4] = nd(-x); r[5] = nd(__builtin_fabs(y)); r[6] = nd(__builtin_sqrt(__builtin_fabs(z))); r[7] = nd(__builtin_fma(x, y, z)); return nd(x * y - z) ^ nd(__builtin_fma(-x, y, -z)); }
T(f_arithf) { float x = flt((u32)a), y = flt((u32)b), z = flt((u32)c); u32 *r = (u32 *)buf; r[0] = nf(x + y); r[1] = nf(x - z); r[2] = nf(x * y); r[3] = nf(y / z); r[4] = nf(-x); r[5] = nf(__builtin_fabsf(y)); r[6] = nf(__builtin_sqrtf(__builtin_fabsf(z))); r[7] = nf(__builtin_fmaf(x, y, z)); return nf(x * y - z) ^ nf(__builtin_fmaf(-x, y, z)); }
T(f_cmp)
{
	double x = dbl(a), y = dbl(b); float p = flt((u32)a), q = flt((u32)c);
	return (u64)(x < y) | (u64)(x <= y) << 1 | (u64)(x == y) << 2 | (u64)(x > y) << 3 | (u64)(x >= y) << 4 | (u64)(x != y) << 5 | (u64)(x != x) << 6 | (u64)!(x < y) << 7 | (u64)(p < q) << 8 | (u64)(p == q) << 9 | (u64)(p >= q) << 10 |
	       (u64)__builtin_isunordered(x, y) << 11 | (u64)(x > 0) << 12 | (u64)(p <= 0) << 13 | (u64)(x < y && p > q) << 14 | (x > y ? a : b) << 20;
}
static i64 d2i(double d) { return d >= -0x1p63 && d < 0x1p63 ? (i64)d : 1; }
static u64 d2u(double d) { return d >= 0 && d < 0x1p64 ? (u64)d : 2; }
static i32 d2w(double d) { return d > -0x1p31 && d < 0x1p31 ? (i32)d : 3; }
T(f_conv)
{
	double x = dbl(a); float p = flt((u32)b); u64 *r = (u64 *)buf;
	r[0] = (u64)d2i(x); r[1] = d2u(x); r[2] = (u64)(i64)d2w(x); r[3] = (u64)d2i(p); r[4] = nf((float)x); r[5] = nd((double)p); r[6] = undbl((double)(i64)c); r[7] = undbl((double)c); r[8] = unflt((float)(i64)c); r[9] = unflt((float)c);
	r[10] = undbl((double)(i32)c); r[11] = undbl((double)(u32)c); r[12] = unflt((float)(i32)c); r[13] = unflt((float)(u32)c); r[14] = undbl((double)(i64)c / 65536.0); r[15] = (u64)d2i((double)(i32)b * 256.0);
	return r[a & 15];
}
T(f_round)
{
	double x = dbl(a), y = (double)(i64)b / 1024.0; float p = flt((u32)c); u64 *r = (u64 *)buf;
	r[0] = nd(__builtin_floor(x)); r[1] = nd(__builtin_ceil(x)); r[2] = nd(__builtin_trunc(x)); r[3] = nd(__builtin_floor(y)); r[4] = nd(__builtin_ceil(y)); r[5] = nd(__builtin_trunc(y)); r[6] = nf(__builtin_floorf(p)); r[7] = nf(__builtin_ceilf(p)); r[8] = nf(__builtin_truncf(p));
#if ARM
	double t; __asm__("frinta %d0, %d1" : "=w"(t) : "w"(y)); r[9] = nd(t); __asm__("frintn %d0, %d1" : "=w"(t) : "w"(y)); r[10] = nd(t); float s; __asm__("frintx %s0, %s1" : "=w"(s) : "w"(p)); r[11] = nf(s);
#else
	double t = __builtin_trunc(y); if (__builtin_fabs(y - t) >= 0.5) t += y < 0 ? -1.0 : 1.0; r[9] = nd(__builtin_copysign(t, y)); r[10] = nd(__builtin_rint(y)); r[11] = nf(__builtin_rintf(p));
#endif
	return r[b % 12];
}
T(f_minmax)
{
	double x = dbl(a), y = dbl(b); u64 *r = (u64 *)buf;
#if ARM
	double t; __asm__("fmax %d0, %d1, %d2" : "=w"(t) : "w"(x), "w"(y)); r[0] = nd(t); __asm__("fmin %d0, %d1, %d2" : "=w"(t) : "w"(x), "w"(y)); r[1] = nd(t);
	__asm__("fmaxnm %d0, %d1, %d2" : "=w"(t) : "w"(x), "w"(y)); r[2] = nd(t); __asm__("fminnm %d0, %d1, %d2" : "=w"(t) : "w"(x), "w"(y)); r[3] = nd(t);
#else
	int sn = (x != x && !(a >> 51 & 1)) || (y != y && !(b >> 51 & 1)), n = x != x || y != y; double nan = __builtin_nan("");
	double mx = x == y ? (a >> 63 ? y : x) : x > y ? x : y, mn = x == y ? (a >> 63 ? x : y) : x < y ? x : y;
	r[0] = nd(n ? nan : mx); r[1] = nd(n ? nan : mn); r[2] = nd(sn ? nan : x != x ? y : y != y ? x : mx); r[3] = nd(sn ? nan : x != x ? y : y != y ? x : mn);
#endif
	return r[c & 3];
}
T(f_loop)
{
	float *x = (float *)buf; double s = 0; float t = 0;
	for (int i = 0; i < 32; i++) x[i] = (float)(i32)((u32 *)buf)[i] * 0.001f;
	for (int i = 0; i < 32; i++) { x[i + 32] = x[i] * x[31 - i] + (float)(i32)a; s += (double)x[i] * 0.5; t = x[i] > t ? x[i] : t; }
	for (int i = 0; i < 32; i++) x[i + 64] = x[i] > x[i + 32] ? x[i] / (x[i + 32] + 3.25f) : __builtin_sqrtf(__builtin_fabsf(x[i]));
	for (int i = 0; i < 32; i++) ((i32 *)x)[i + 96] = (i32)(x[i] * 0.01f);
	return undbl(s) + unflt(t) + b + c;
}
T(f_loopd) { double *x = (double *)buf; for (int i = 0; i < 32; i++) x[i] = (double)(i64)((u64 *)buf)[i] * 0x1p-40; for (int i = 0; i < 31; i++) x[i + 32] = x[i] * 1.5 - x[i + 1] / 3.0 + (double)(i32)a; return undbl(x[b % 63]) + c; }
static NI double fmany(double a, float b, int i, double c, float d, double e, double f, double g, double h, double k, float l) { return a + b * 2 + i + c * 3 - d + e * 5 - f + g * 7 - h + k * 9 + l; }
struct hfa { double x, y, z; };
static NI struct hfa mkh(double a, double b) { struct hfa r = {a + b, a - b, a * b}; return r; }
T(f_call) { double p = (i32)a, q = (i32)b, r = (i32)c; struct hfa h = mkh(p, q); return undbl(fmany(p, (float)(i16)b, (int)(c & 0xffff), q, (float)(i16)a, r, p * 2, q * 3, r * 4, p - q, (float)(i8)c) + h.x * h.y - h.z); }

/* --- NEON と暗号 --- */
#define FOR(n, ...) for (int i = 0; i < (n); i++) { __VA_ARGS__; }
static inline i64 clampi(i64 v, i64 lo, i64 hi) { return v < lo ? lo : v > hi ? hi : v; }
#define X8 buf
#define Y8 (buf + 16)
#define Z8 (buf + 32)
#define SX ((i8 *)buf)
#define SY ((i8 *)buf + 16)
#define HX ((i16 *)buf)
#define HY ((i16 *)(buf + 16))
#define WX ((i32 *)buf)
#define WY ((i32 *)(buf + 16))
#define DX ((i64 *)buf)
#define DY ((i64 *)(buf + 16))
#define OUT(k) (buf + 64 + 16 * (k))
static inline i64 rshr(i64 v, int n) { return (v + (1ll << (n - 1))) >> n; }
T(n_sat8)
{
#if ARM
	{ int8x16_t x = vld1q_s8(SX), y = vld1q_s8(SY); uint8x16_t u = vld1q_u8(X8), v = vld1q_u8(Y8);
		vst1q_s8((i8 *)OUT(0), vqaddq_s8(x, y)); vst1q_s8((i8 *)OUT(1), vqsubq_s8(x, y)); vst1q_u8(OUT(2), vqaddq_u8(u, v)); vst1q_u8(OUT(3), vqsubq_u8(u, v)); vst1q_s8((i8 *)OUT(4), vhaddq_s8(x, y)); vst1q_u8(OUT(5), vrhaddq_u8(u, v));
		vst1q_s8((i8 *)OUT(6), vhsubq_s8(x, y)); vst1q_s8((i8 *)OUT(7), vqabsq_s8(x)); vst1q_s8((i8 *)OUT(8), vqnegq_s8(x)); vst1q_u8(OUT(9), vabdq_u8(u, v)); vst1q_s8((i8 *)OUT(10), vabaq_s8(x, x, y)); vst1q_u8(OUT(11), vsqaddq_u8(u, y)); vst1q_s8((i8 *)OUT(12), vuqaddq_s8(x, v)); }
#else
	{ FOR(16, i8 x = SX[i]; i8 y = SY[i]; u8 u = X8[i]; u8 v = Y8[i]; OUT(0)[i] = (u8)clampi(x + y, -128, 127); OUT(1)[i] = (u8)clampi(x - y, -128, 127); OUT(2)[i] = (u8)clampi(u + v, 0, 255); OUT(3)[i] = (u8)clampi(u - v, 0, 255); OUT(4)[i] = (u8)((x + y) >> 1); OUT(5)[i] = (u8)((u + v + 1) >> 1);
		OUT(6)[i] = (u8)((x - y) >> 1); OUT(7)[i] = (u8)clampi(x < 0 ? -x : x, -128, 127); OUT(8)[i] = (u8)clampi(-x, -128, 127); OUT(9)[i] = (u8)(u > v ? u - v : v - u); OUT(10)[i] = (u8)(x + (x > y ? x - y : y - x)); OUT(11)[i] = (u8)clampi(u + y, 0, 255); OUT(12)[i] = (u8)clampi(x + v, -128, 127)) }
#endif
	return a + b + c;
}
T(n_sat16)
{
#if ARM
	{ int16x8_t x = vld1q_s16(HX), y = vld1q_s16(HY); vst1q_s16((i16 *)OUT(0), vqdmulhq_s16(x, y)); vst1q_s16((i16 *)OUT(1), vqrdmulhq_s16(x, y)); vst1q_s32((i32 *)OUT(2), vqdmull_s16(vget_low_s16(x), vget_low_s16(y))); vst1q_s32((i32 *)OUT(3), vqdmull_high_s16(x, y));
		vst1q_s8((i8 *)OUT(4), vqmovn_high_s16(vqmovn_s16(x), y)); vst1q_u8(OUT(5), vqmovun_high_s16(vqmovun_s16(x), y)); vst1q_u8(OUT(6), vqrshrn_high_n_u16(vqrshrn_n_u16(vreinterpretq_u16_s16(x), 5), vreinterpretq_u16_s16(y), 3)); vst1q_s8((i8 *)OUT(7), vrshrn_high_n_s16(vshrn_n_s16(x, 4), y, 7));
		vst1q_u8(OUT(8), vqrshrun_high_n_s16(vqshrun_n_s16(x, 2), y, 6)); vst1q_s8((i8 *)OUT(9), vaddhn_high_s16(vraddhn_s16(x, y), x, x)); vst1q_s16((i16 *)OUT(10), vqrdmulhq_laneq_s16(x, y, 5)); vst1q_s8((i8 *)OUT(11), vsubhn_high_s16(vrsubhn_s16(x, y), y, x)); }
#else
	{ FOR(8, int x = HX[i]; int y = HY[i]; ((i16 *)OUT(0))[i] = (i16)clampi(2ll * x * y >> 16, -32768, 32767); ((i16 *)OUT(1))[i] = (i16)clampi((2ll * x * y + 32768) >> 16, -32768, 32767); OUT(4)[i] = (u8)clampi(x, -128, 127); OUT(4)[i + 8] = (u8)clampi(y, -128, 127); OUT(5)[i] = (u8)clampi(x, 0, 255); OUT(5)[i + 8] = (u8)clampi(y, 0, 255);
		OUT(6)[i] = (u8)clampi(rshr((u16)x, 5), 0, 255); OUT(6)[i + 8] = (u8)clampi(rshr((u16)y, 3), 0, 255); OUT(7)[i] = (u8)(x >> 4); OUT(7)[i + 8] = (u8)rshr(y, 7); OUT(8)[i] = (u8)clampi(x >> 2, 0, 255); OUT(8)[i + 8] = (u8)clampi(rshr(y, 6), 0, 255);
		OUT(9)[i] = (u8)((u16)(x + y + 128) >> 8); OUT(9)[i + 8] = (u8)((u16)(x + x) >> 8); ((i16 *)OUT(10))[i] = (i16)clampi((2ll * x * HY[5] + 32768) >> 16, -32768, 32767); OUT(11)[i] = (u8)((u16)(x - y + 128) >> 8); OUT(11)[i + 8] = (u8)((u16)(y - x) >> 8))
	       FOR(4, ((i32 *)OUT(2))[i] = (i32)clampi(2ll * HX[i] * HY[i], INT32_MIN, INT32_MAX); ((i32 *)OUT(3))[i] = (i32)clampi(2ll * HX[i + 4] * HY[i + 4], INT32_MIN, INT32_MAX)) }
#endif
	return a + b + c;
}
T(n_shift)
{
	FOR(16, buf[i + 16] = (u8)((buf[i + 16] & 31) - 16)) /* シフトの数を -16〜15 に */
#if ARM
	{ int8x16_t x = vld1q_s8(SX), y = vld1q_s8(SY); uint8x16_t u = vld1q_u8(X8); vst1q_s8((i8 *)OUT(0), vshlq_s8(x, y)); vst1q_u8(OUT(1), vshlq_u8(u, y)); vst1q_s8((i8 *)OUT(2), vrshlq_s8(x, y)); vst1q_u8(OUT(3), vrshlq_u8(u, y)); vst1q_s8((i8 *)OUT(4), vqshlq_s8(x, y)); vst1q_u8(OUT(5), vqshlq_u8(u, y));
		vst1q_s8((i8 *)OUT(6), vqrshlq_s8(x, y)); vst1q_u8(OUT(7), vqrshlq_u8(u, y)); vst1q_s8((i8 *)OUT(8), vsriq_n_s8(y, x, 3)); vst1q_s8((i8 *)OUT(9), vsliq_n_s8(y, x, 5)); vst1q_s8((i8 *)OUT(10), vrsraq_n_s8(y, x, 2)); vst1q_u8(OUT(11), vqshluq_n_s8(x, 1)); vst1q_s8((i8 *)OUT(12), vshrq_n_s8(x, 8)); }
#else
	{ FOR(16, int x = SX[i]; int n = SY[i]; int u = X8[i]; int r = n < 0 ? -n : 0; int l = n > 0 ? n : 0; OUT(0)[i] = (u8)(n >= 0 ? x * (1 << l) : x >> r); OUT(1)[i] = (u8)(n >= 0 ? u << l : u >> r); OUT(2)[i] = (u8)(n >= 0 ? x * (1 << l) : rshr(x, r)); OUT(3)[i] = (u8)(n >= 0 ? u << l : rshr(u, r));
		OUT(4)[i] = (u8)(n >= 0 ? clampi((i64)x * (1 << l), -128, 127) : x >> r); OUT(5)[i] = (u8)(n >= 0 ? clampi((i64)u << l, 0, 255) : u >> r); OUT(6)[i] = (u8)(n >= 0 ? clampi((i64)x * (1 << l), -128, 127) : rshr(x, r)); OUT(7)[i] = (u8)(n >= 0 ? clampi((i64)u << l, 0, 255) : rshr(u, r));
		OUT(8)[i] = (u8)((n & 0xe0) | u >> 3); OUT(9)[i] = (u8)((n & 0x1f) | u << 5); OUT(10)[i] = (u8)(n + rshr(x, 2)); OUT(11)[i] = (u8)clampi(x * 2, 0, 255); OUT(12)[i] = (u8)(x < 0 ? 255 : 0)) }
#endif
	return a + b + c;
}
T(n_widen)
{
#if ARM
	{ int32x4_t x = vld1q_s32(WX), y = vld1q_s32(WY); uint16x8_t u = vld1q_u16((u16 *)buf), v = vld1q_u16((u16 *)(buf + 16)); vst1q_s64((i64 *)OUT(0), vmull_s32(vget_low_s32(x), vget_low_s32(y))); vst1q_s64((i64 *)OUT(1), vmlal_high_s32(vreinterpretq_s64_s32(y), x, y)); vst1q_u32((u32 *)OUT(2), vabdl_high_u16(u, v));
		vst1q_u32((u32 *)OUT(3), vaddw_u16(vreinterpretq_u32_s32(x), vget_low_u16(v))); vst1q_u32((u32 *)OUT(4), vpaddlq_u16(u)); vst1q_s64((i64 *)OUT(5), vpadalq_s32(vreinterpretq_s64_s32(x), y)); vst1q_s32((i32 *)OUT(6), vpaddq_s32(x, y)); vst1q_u32((u32 *)OUT(7), vmlsl_laneq_u16(vreinterpretq_u32_s32(y), vget_low_u16(u), v, 7));
		vst1q_s64((i64 *)OUT(8), vshll_high_n_s32(x, 9)); vst1q_s32((i32 *)OUT(9), vmulq_laneq_s32(x, y, 2)); ((u64 *)OUT(10))[0] = vaddlvq_s32(x); ((u64 *)OUT(10))[1] = (u64)(vaddvq_u16(u) + vmaxvq_u16(v) * 3u + vminvq_u16(u)); vst1q_s32((i32 *)OUT(11), vpmaxq_s32(x, y)); }
#else
	{ FOR(2, ((i64 *)OUT(0))[i] = (i64)WX[i] * WY[i]; ((i64 *)OUT(1))[i] = (i64)((u64)DY[i] + (u64)((i64)WX[i + 2] * WY[i + 2])); ((i64 *)OUT(5))[i] = (i64)((u64)DX[i] + (u64)((i64)WY[2 * i] + WY[2 * i + 1])); ((i32 *)OUT(6))[i] = (i32)((u32)WX[2 * i] + (u32)WX[2 * i + 1]); ((i32 *)OUT(6))[i + 2] = (i32)((u32)WY[2 * i] + (u32)WY[2 * i + 1]);
		((i64 *)OUT(8))[i] = (i64)WX[i + 2] * 512; ((i32 *)OUT(11))[i] = WX[2 * i] > WX[2 * i + 1] ? WX[2 * i] : WX[2 * i + 1]; ((i32 *)OUT(11))[i + 2] = WY[2 * i] > WY[2 * i + 1] ? WY[2 * i] : WY[2 * i + 1])
	       u16 *u = (u16 *)buf, *v = u + 8; u64 s = 0; u32 t = 0, mx = 0, mn = 65535; FOR(8, t += u[i]; mx = v[i] > mx ? v[i] : mx; mn = u[i] < mn ? u[i] : mn)
	       FOR(4, ((u32 *)OUT(2))[i] = u[i + 4] > v[i + 4] ? (u32)(u[i + 4] - v[i + 4]) : (u32)(v[i + 4] - u[i + 4]); ((u32 *)OUT(3))[i] = (u32)WX[i] + v[i]; ((u32 *)OUT(4))[i] = (u32)u[2 * i] + u[2 * i + 1]; ((u32 *)OUT(7))[i] = (u32)WY[i] - (u32)u[i] * v[7]; ((u32 *)OUT(9))[i] = (u32)WX[i] * (u32)WY[2]; s += (u64)(i64)WX[i])
	       ((u64 *)OUT(10))[0] = s; ((u64 *)OUT(10))[1] = (u16)t + mx * 3u + mn; }
#endif
	return a + b + c;
}
T(n_perm)
{
#if ARM
	{ uint8x16_t x = vld1q_u8(X8), y = vld1q_u8(Y8), z = vld1q_u8(Z8); vst1q_u8(OUT(0), vzip1q_u8(x, y)); vst1q_u8(OUT(1), vzip2q_u8(x, y)); vst1q_u8(OUT(2), vuzp1q_u8(x, y)); vst1q_u8(OUT(3), vuzp2q_u8(x, y)); vst1q_u8(OUT(4), vtrn1q_u8(x, y)); vst1q_u8(OUT(5), vtrn2q_u8(x, y)); vst1q_u8(OUT(6), vextq_u8(x, y, 5));
		uint8x16x2_t t2 = {{x, y}}; vst1q_u8(OUT(7), vqtbl1q_u8(x, vandq_u8(z, vdupq_n_u8(31)))); vst1q_u8(OUT(8), vqtbx2q_u8(z, t2, vandq_u8(z, vdupq_n_u8(63)))); vst1q_u8(OUT(9), vrev64q_u8(x)); vst1q_u8(OUT(10), vreinterpretq_u8_u16(vrev32q_u16(vreinterpretq_u16_u8(x)))); vst1q_u8(OUT(11), vrbitq_u8(x)); vst1q_u8(OUT(12), vcntq_u8(x)); vst1q_u8(OUT(13), vclzq_u8(x)); vst1q_u8(OUT(14), vreinterpretq_u8_s8(vclsq_s8(vreinterpretq_s8_u8(x))));
		uint8x16x3_t t3 = vld3q_u8(buf); vst3q_u8(OUT(15), t3); uint16x8x4_t t4 = vld4q_u16((u16 *)buf); vst1q_u16((u16 *)OUT(18), t4.val[1]); uint32x4x2_t d = vld2q_dup_u32((u32 *)buf); vst1q_u32((u32 *)OUT(19), vbslq_u32(vreinterpretq_u32_u8(z), d.val[0], d.val[1])); uint8x16_t ln = vld1q_lane_u8(buf + 3, x, 9); vst1q_u8(OUT(20), ln); uint32x2x2_t l2 = {{vget_low_u32(d.val[0]), vget_low_u32(d.val[1])}}; vst2_lane_u32((u32 *)OUT(21), l2, 1); }
#else
	{ const u8 *x = X8, *y = Y8, *z = Z8; FOR(8, OUT(0)[2 * i] = x[i]; OUT(0)[2 * i + 1] = y[i]; OUT(1)[2 * i] = x[i + 8]; OUT(1)[2 * i + 1] = y[i + 8]; OUT(2)[i] = x[2 * i]; OUT(2)[i + 8] = y[2 * i]; OUT(3)[i] = x[2 * i + 1]; OUT(3)[i + 8] = y[2 * i + 1]; OUT(4)[2 * i] = x[2 * i]; OUT(4)[2 * i + 1] = y[2 * i]; OUT(5)[2 * i] = x[2 * i + 1]; OUT(5)[2 * i + 1] = y[2 * i + 1])
	       FOR(16, OUT(6)[i] = i < 11 ? x[i + 5] : y[i - 11]; int t = z[i] & 31; OUT(7)[i] = t < 16 ? x[t] : 0; t = z[i] & 63; OUT(8)[i] = t < 32 ? buf[t] : z[i]; OUT(9)[i] = x[i ^ 7]; OUT(10)[i] = x[i ^ 2]; u8 r = 0; for (int k = 0; k < 8; k++) r |= (u8)((x[i] >> k & 1) << (7 - k)); OUT(11)[i] = r; OUT(12)[i] = (u8)__builtin_popcount(x[i]); OUT(13)[i] = (u8)(x[i] ? __builtin_clz(x[i]) - 24 : 8); u8 q = (u8)(x[i] & 0x80 ? ~x[i] : x[i]); OUT(14)[i] = (u8)(q ? __builtin_clz(q) - 25 : 7))
	       u8 t3[48]; FOR(48, t3[i] = buf[i]) FOR(8, ((u16 *)OUT(18))[i] = ((u16 *)buf)[4 * i + 1]) FOR(48, OUT(15)[i] = t3[i]) u32 *w = (u32 *)buf; FOR(4, u32 m = ((u32 *)z)[i]; ((u32 *)OUT(19))[i] = (w[0] & m) | (w[1] & ~m)) FOR(16, OUT(20)[i] = i == 9 ? buf[3] : x[i]) ((u32 *)OUT(21))[0] = w[0]; ((u32 *)OUT(21))[1] = w[1]; }
#endif
	return a + b + c;
}
T(n_dot)
{
#if ARM
	{ int8x16_t x = vld1q_s8(SX), y = vld1q_s8(SY); int32x4_t d = vld1q_s32((i32 *)Z8); vst1q_s32((i32 *)OUT(0), vdotq_s32(d, x, y)); vst1q_u32((u32 *)OUT(1), vdotq_laneq_u32(vreinterpretq_u32_s32(d), vld1q_u8(X8), vld1q_u8(Y8), 3)); int16x8_t h = vld1q_s16((i16 *)Z8); vst1q_s16((i16 *)OUT(2), vqrdmlahq_s16(h, vld1q_s16(HX), vld1q_s16(HY))); vst1q_s16((i16 *)OUT(3), vqrdmlshq_s16(h, vld1q_s16(HX), vld1q_s16(HY)));
		poly64x2_t p = vld1q_p64((const poly64_t *)buf), q = vld1q_p64((const poly64_t *)(buf + 16)); vst1q_u8(OUT(4), vreinterpretq_u8_p128(vmull_p64(vgetq_lane_p64(p, 0), vgetq_lane_p64(q, 0)))); vst1q_u8(OUT(5), vreinterpretq_u8_p128(vmull_high_p64(p, q))); vst1q_p8((poly8_t *)OUT(6), vmulq_p8(vld1q_p8((poly8_t *)X8), vld1q_p8((poly8_t *)Y8))); vst1q_u64((u64 *)OUT(7), vtstq_s64(vld1q_s64(DX), vld1q_s64(DY))); vst1q_s64((i64 *)OUT(8), vqaddq_s64(vld1q_s64(DX), vld1q_s64(DY))); vst1q_u64((u64 *)OUT(9), vqsubq_u64(vld1q_u64((u64 *)DX), vld1q_u64((u64 *)DY))); }
#else
	{ FOR(4, i32 s = 0; u32 t = 0; for (int k = 0; k < 4; k++) { s += SX[4 * i + k] * SY[4 * i + k]; t += X8[4 * i + k] * (u32)Y8[12 + k]; } ((u32 *)OUT(0))[i] = ((u32 *)Z8)[i] + (u32)s; ((u32 *)OUT(1))[i] = ((u32 *)Z8)[i] + t)
	       FOR(8, i64 h = ((i16 *)Z8)[i]; i64 p = 2ll * HX[i] * HY[i]; ((i16 *)OUT(2))[i] = (i16)clampi((h * 65536 + p + 32768) >> 16, -32768, 32767); ((i16 *)OUT(3))[i] = (i16)clampi((h * 65536 - p + 32768) >> 16, -32768, 32767))
	       FOR(2, unsigned __int128 r = 0; for (int k = 0; k < 64; k++) if ((u64)DY[i] >> k & 1) r ^= (unsigned __int128)(u64)DX[i] << k; memcpy(OUT(4 + i), &r, 16); ((u64 *)OUT(7))[i] = DX[i] & DY[i] ? ~0ull : 0; i64 s; if (__builtin_add_overflow(DX[i], DY[i], &s)) s = DX[i] < 0 ? INT64_MIN : INT64_MAX; ((i64 *)OUT(8))[i] = s; ((u64 *)OUT(9))[i] = (u64)DX[i] > (u64)DY[i] ? (u64)DX[i] - (u64)DY[i] : 0)
	       FOR(16, unsigned r = 0; for (int k = 0; k < 8; k++) if (Y8[i] >> k & 1) r ^= (unsigned)X8[i] << k; OUT(6)[i] = (u8)r) }
#endif
	return a + b + c;
}
#if !ARM
static u8 sb(u8 v) { u8 p = 1, q = 1; if (!v) return 0x63; do { p = (u8)(p ^ p << 1 ^ (p & 0x80 ? 0x1b : 0)); q ^= (u8)(q << 1); q ^= (u8)(q << 2); q ^= (u8)(q << 4); if (q & 0x80) q ^= 9; if (p == v) break; } while (p != 1); u8 x = (u8)(q ^ (q << 1 | q >> 7) ^ (q << 2 | q >> 6) ^ (q << 3 | q >> 5) ^ (q << 4 | q >> 4)); return x ^ 0x63; }
static u8 xt(u8 v) { return (u8)(v << 1 ^ (v & 0x80 ? 0x1b : 0)); }
#endif
T(n_aes)
{ /* 鍵と中身から 1 段 (AESE + AESMC) と、その逆で元に戻ること */
#if ARM
	{ uint8x16_t x = vld1q_u8(X8), k = vld1q_u8(Y8); uint8x16_t e = vaeseq_u8(x, k), m = vaesmcq_u8(e); vst1q_u8(OUT(0), e); vst1q_u8(OUT(1), m); uint8x16_t z = vdupq_n_u8(0); vst1q_u8(OUT(2), vaesimcq_u8(m)); vst1q_u8(OUT(3), veorq_u8(vaesdq_u8(e, z), k)); }
#else
	{ u8 s[16], e[16]; FOR(16, s[i] = sb(X8[i] ^ Y8[i])) FOR(16, e[i] = s[(i + 4 * (i & 3)) & 15]) FOR(16, OUT(0)[i] = e[i]; OUT(2)[i] = e[i]; OUT(3)[i] = X8[i]) FOR(4, u8 *p = e + 4 * i; u8 t = p[0] ^ p[1] ^ p[2] ^ p[3]; for (int k = 0; k < 4; k++) OUT(1)[4 * i + k] = p[k] ^ t ^ xt(p[k] ^ p[(k + 1) & 3])) }
#endif
	return a + b + c;
}
static const u32 K256[64] = {
	0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5, 0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
	0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da, 0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
	0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
	0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};
static inline u32 rr(u32 v, int n) { return v >> n | v << (32 - n); }
static inline u64 rr6(u64 v, int n) { return v >> n | v << (64 - n); }
T(n_sha256)
{ /* buf の 64 バイトの塊を圧縮する */
	u32 h[8]; FOR(8, h[i] = ((u32 *)(buf + 64))[i])
#if ARM
	{ uint32x4_t ab = vld1q_u32(h), ef = vld1q_u32(h + 4), a0 = ab, e0 = ef, w[4]; FOR(4, w[i] = vld1q_u32((u32 *)buf + 4 * i))
		for (int t = 0; t < 16; t++) { uint32x4_t k = vaddq_u32(w[t & 3], vld1q_u32(K256 + 4 * t)), s = ab; ab = vsha256hq_u32(ab, ef, k); ef = vsha256h2q_u32(ef, s, k); w[t & 3] = vsha256su1q_u32(vsha256su0q_u32(w[t & 3], w[(t + 1) & 3]), w[(t + 2) & 3], w[(t + 3) & 3]); }
		vst1q_u32(h, vaddq_u32(ab, a0)); vst1q_u32(h + 4, vaddq_u32(ef, e0)); }
#else
	{ u32 w[64], s[8]; FOR(16, w[i] = ((u32 *)buf)[i]) for (int i = 16; i < 64; i++) w[i] = w[i - 16] + (rr(w[i - 15], 7) ^ rr(w[i - 15], 18) ^ w[i - 15] >> 3) + w[i - 7] + (rr(w[i - 2], 17) ^ rr(w[i - 2], 19) ^ w[i - 2] >> 10); FOR(8, s[i] = h[i])
	       FOR(64, u32 t1 = s[7] + (rr(s[4], 6) ^ rr(s[4], 11) ^ rr(s[4], 25)) + ((s[4] & s[5]) ^ (~s[4] & s[6])) + K256[i] + w[i]; u32 t2 = (rr(s[0], 2) ^ rr(s[0], 13) ^ rr(s[0], 22)) + ((s[0] & s[1]) ^ (s[0] & s[2]) ^ (s[1] & s[2])); for (int k = 7; k > 0; k--) s[k] = s[k - 1]; s[4] += t1; s[0] = t1 + t2) FOR(8, h[i] += s[i]) }
#endif
	FOR(8, ((u32 *)(buf + 128))[i] = h[i]) return h[a & 7] + b + c;
}
T(n_sha1)
{
	u32 h[5]; FOR(5, h[i] = ((u32 *)(buf + 64))[i])
#if ARM
	{ uint32x4_t ab = vld1q_u32(h), a0 = ab, w[4]; u32 e = h[4]; FOR(4, w[i] = vld1q_u32((u32 *)buf + 4 * i)) static const u32 K[4] = {0x5a827999, 0x6ed9eba1, 0x8f1bbcdc, 0xca62c1d6};
		for (int t = 0; t < 20; t++) { uint32x4_t k = vaddq_u32(w[t & 3], vdupq_n_u32(K[t / 5])); u32 n = vsha1h_u32(vgetq_lane_u32(ab, 0)); ab = t / 5 == 0 ? vsha1cq_u32(ab, e, k) : t / 5 == 2 ? vsha1mq_u32(ab, e, k) : vsha1pq_u32(ab, e, k); e = n; w[t & 3] = vsha1su1q_u32(vsha1su0q_u32(w[t & 3], w[(t + 1) & 3], w[(t + 2) & 3]), w[(t + 3) & 3]); }
		vst1q_u32(h, vaddq_u32(ab, a0)); h[4] += e; }
#else
	{ u32 w[80], s[5]; FOR(16, w[i] = ((u32 *)buf)[i]) for (int i = 16; i < 80; i++) w[i] = rr(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 31); FOR(5, s[i] = h[i]) static const u32 K[4] = {0x5a827999, 0x6ed9eba1, 0x8f1bbcdc, 0xca62c1d6};
	       FOR(80, int q = i / 20; u32 f = q == 0 ? (s[1] & s[2]) | (~s[1] & s[3]) : q == 2 ? (s[1] & s[2]) | (s[1] & s[3]) | (s[2] & s[3]) : s[1] ^ s[2] ^ s[3]; u32 t = rr(s[0], 27) + f + s[4] + K[q] + w[i]; s[4] = s[3]; s[3] = s[2]; s[2] = rr(s[1], 2); s[1] = s[0]; s[0] = t) FOR(5, h[i] += s[i]) }
#endif
	FOR(5, ((u32 *)(buf + 128))[i] = h[i]) return h[a % 5] + b + c;
}
T(n_sha512)
{ /* 2 段と、予定表の 2 語、SHA3 の 4 命令 */
	u64 *s = (u64 *)buf, *o = (u64 *)OUT(0);
#if ARM
	{ uint64x2_t ab = vld1q_u64(s), cd = vld1q_u64(s + 2), ef = vld1q_u64(s + 4), gh = vld1q_u64(s + 6); uint64x2_t in = vaddq_u64(vextq_u64(vdupq_n_u64(0), vdupq_n_u64(0), 1), vld1q_u64(s + 8)); uint64x2_t sum = vaddq_u64(vextq_u64(in, in, 1), gh), im = vsha512hq_u64(sum, vextq_u64(ef, gh, 1), vextq_u64(cd, ef, 1)); vst1q_u64(o, vsha512h2q_u64(im, cd, ab)); vst1q_u64(o + 2, vaddq_u64(cd, im));
		vst1q_u64(o + 4, vsha512su1q_u64(vsha512su0q_u64(ab, cd), ef, gh)); vst1q_u64(o + 6, veor3q_u64(ab, cd, ef)); vst1q_u64(o + 8, vbcaxq_u64(ab, cd, ef)); vst1q_u64(o + 10, vrax1q_u64(ab, cd)); vst1q_u64(o + 12, vxarq_u64(ab, cd, 23)); }
#else
	{ u64 v[8]; FOR(8, v[i] = s[i]) u64 d0 = v[2], d1 = v[3]; FOR(2, u64 t1 = v[7] + (rr6(v[4], 14) ^ rr6(v[4], 18) ^ rr6(v[4], 41)) + ((v[4] & v[5]) ^ (~v[4] & v[6])) + s[8 + i]; u64 t2 = (rr6(v[0], 28) ^ rr6(v[0], 34) ^ rr6(v[0], 39)) + ((v[0] & v[1]) ^ (v[0] & v[2]) ^ (v[1] & v[2])); for (int k = 7; k > 0; k--) v[k] = v[k - 1]; v[4] += t1; v[0] = t1 + t2)
	       (void)d0; (void)d1; o[0] = v[0]; o[1] = v[1]; o[2] = v[4]; o[3] = v[5]; FOR(2, u64 x = s[i + 1]; u64 y = s[4 + i]; o[4 + i] = s[i] + (rr6(x, 1) ^ rr6(x, 8) ^ x >> 7) + (rr6(y, 19) ^ rr6(y, 61) ^ y >> 6) + s[6 + i]; o[6 + i] = s[i] ^ s[2 + i] ^ s[4 + i]; o[8 + i] = s[i] ^ (s[2 + i] & ~s[4 + i]); o[10 + i] = s[i] ^ rr6(s[2 + i], 63); o[12 + i] = rr6(s[i] ^ s[2 + i], 23)) }
#endif
	return a + b + c;
}
T(n_fp)
{
	float *x = (float *)buf; float *y = x + 4; FOR(8, x[i] = (float)((i32 *)buf)[i] * 0.0001f)
#if ARM
	{ float32x4_t p = vld1q_f32(x), q = vld1q_f32(y); vst1q_f32((float *)OUT(0), vfmaq_f32(p, p, q)); vst1q_f32((float *)OUT(1), vfmsq_laneq_f32(q, p, q, 3)); vst1q_f32((float *)OUT(2), vabdq_f32(p, q)); vst1q_f32((float *)OUT(3), vpaddq_f32(p, q)); vst1q_u32((u32 *)OUT(4), vcageq_f32(p, q)); vst1q_u32((u32 *)OUT(5), vcltzq_f32(p)); vst1q_s32((i32 *)OUT(6), vcvtaq_s32_f32(p)); vst1q_s32((i32 *)OUT(7), vcvtnq_s32_f32(q)); vst1q_f32((float *)OUT(8), vmulxq_f32(p, q)); vst1q_f32((float *)OUT(9), vcmlaq_rot90_f32(p, p, q)); vst1q_f32((float *)OUT(10), vcaddq_rot270_f32(p, q)); ((float *)OUT(11))[0] = vmaxvq_f32(p); ((float *)OUT(11))[1] = vminvq_f32(q); ((float *)OUT(11))[2] = vaddvq_f32(p); ((float *)OUT(11))[3] = 0; vst1q_s32((i32 *)OUT(12), vcvtq_n_s32_f32(p, 4)); vst1q_f32((float *)OUT(13), vcvtq_n_f32_s32(vld1q_s32((i32 *)(buf + 32)), 12)); vst1q_f64((double *)OUT(14), vcvt_high_f64_f32(p)); vst1_f32((float *)OUT(15), vcvt_f32_f64(vld1q_f64((double *)OUT(14)))); }
#else
	{ FOR(4, float p = x[i]; float q = y[i]; float *O0 = (float *)OUT(0); O0[i] = __builtin_fmaf(p, q, p); ((float *)OUT(1))[i] = __builtin_fmaf(-p, y[3], q); ((float *)OUT(2))[i] = __builtin_fabsf(p - q); ((u32 *)OUT(4))[i] = __builtin_fabsf(p) >= __builtin_fabsf(q) ? ~0u : 0; ((u32 *)OUT(5))[i] = p < 0 ? ~0u : 0; double t = __builtin_trunc((double)p); if (__builtin_fabs((double)p - t) >= 0.5) t += p < 0 ? -1 : 1; ((i32 *)OUT(6))[i] = (i32)t; ((i32 *)OUT(7))[i] = (i32)__builtin_rint((double)q); ((float *)OUT(8))[i] = p * q; ((i32 *)OUT(12))[i] = (i32)((double)p * 16.0); ((float *)OUT(13))[i] = (float)((i32 *)(buf + 32))[i] / 4096.0f)
	       FOR(2, float *o = (float *)OUT(3); o[i] = x[2 * i] + x[2 * i + 1]; o[i + 2] = y[2 * i] + y[2 * i + 1]; o = (float *)OUT(9); o[2 * i] = __builtin_fmaf(x[2 * i + 1], -y[2 * i + 1], x[2 * i]); o[2 * i + 1] = __builtin_fmaf(x[2 * i + 1], y[2 * i], x[2 * i + 1]); o = (float *)OUT(10); o[2 * i] = x[2 * i] + y[2 * i + 1]; o[2 * i + 1] = x[2 * i + 1] - y[2 * i]; ((double *)OUT(14))[i] = x[i + 2]; ((float *)OUT(15))[i] = x[i + 2])
	       float *o = (float *)OUT(11), mx = x[0], mn = y[0]; FOR(4, mx = x[i] > mx ? x[i] : mx; mn = y[i] < mn ? y[i] : mn) o[0] = mx; o[1] = mn; o[2] = (x[0] + x[1]) + (x[2] + x[3]); o[3] = 0; }
#endif
	return a + b + c;
}
T(n_half)
{ /* 半精度: 単精度との変換と計算。x86 の側は倍精度で計算して、1 回だけ丸める */
	u16 *h = (u16 *)buf; FOR(16, if ((h[i] & 0x7c00) == 0x7c00) h[i] &= 0xbfff) /* NaN と無限大を避ける */
#if ARM
	{ float16x8_t x = vreinterpretq_f16_u16(vld1q_u16(h)), y = vreinterpretq_f16_u16(vld1q_u16(h + 8)); vst1q_f32((float *)OUT(0), vcvt_f32_f16(vget_low_f16(x))); vst1q_u16((u16 *)OUT(1), vreinterpretq_u16_f16(vaddq_f16(x, y))); vst1q_u16((u16 *)OUT(2), vreinterpretq_u16_f16(vmulq_f16(x, y))); vst1q_u16((u16 *)OUT(3), vreinterpretq_u16_f16(vfmaq_f16(x, x, y)));
		float32x4_t f = vld1q_f32((float *)(buf + 32)); vst1_u16((u16 *)OUT(4), vreinterpret_u16_f16(vcvt_f16_f32(f))); ((u64 *)OUT(4))[1] = 0; vst1q_u16((u16 *)OUT(5), vcltq_f16(x, y)); vst1q_f32((float *)OUT(6), vfmlalq_low_f16(vdupq_n_f32(1.5f), x, y)); vst1q_s16((i16 *)OUT(7), vcvtq_s16_f16(x)); vst1q_u16((u16 *)OUT(8), vreinterpretq_u16_f16(vcvtq_f16_s16(vld1q_s16(HY)))); }
#else
	{ double p[16]; FOR(16, int e = h[i] >> 10 & 31; double f = h[i] & 0x3ff; f = e ? (f + 1024) * 0x1p-25 : f * 0x1p-24; for (int k = 0; k < e; k++) f *= 2; p[i] = h[i] >> 15 ? -f : f)
#define TOH(d) ({ double t_ = (d); double u_ = __builtin_fabs(t_); u16 r_; if (u_ >= 65520.0) r_ = 0x7c00; else { int e_ = 0; double s_ = 0x1p-24; while (u_ >= s_ * 2048.0) { s_ *= 2; e_++; } r_ = (u16)((e_ << 10) + (int)__builtin_rint(u_ / s_)); } (u16)(r_ | (__builtin_signbit(t_) ? 0x8000 : 0)); })
	       FOR(8, ((u16 *)OUT(1))[i] = TOH(p[i] + p[i + 8]); ((u16 *)OUT(2))[i] = TOH(p[i] * p[i + 8]); long double q = (long double)p[i] * p[i + 8]; long double s = q + p[i]; double sd = (double)s; if ((long double)sd != s) { u64 v = undbl(sd); if (!(v & 1)) v += ((long double)sd < s) == !(v >> 63) ? 1 : -1ull; sd = dbl(v); } ((u16 *)OUT(3))[i] = TOH(sd); ((u16 *)OUT(5))[i] = p[i] < p[i + 8] ? 0xffff : 0; double t = __builtin_trunc(p[i]); ((i16 *)OUT(7))[i] = (i16)clampi((i64)t, -32768, 32767); ((u16 *)OUT(8))[i] = TOH((double)HY[i]))
	       FOR(4, ((float *)OUT(0))[i] = (float)p[i]; float f = ((float *)(buf + 32))[i]; u32 fb = unflt(f); ((u16 *)OUT(4))[i] = f != f ? (u16)((fb >> 16 & 0x8000) | 0x7e00 | (fb >> 13 & 0x1ff)) : TOH((double)f); ((float *)OUT(6))[i] = __builtin_fmaf((float)p[i], (float)p[i + 8], 1.5f)) ((u64 *)OUT(4))[1] = 0; }
#endif
	return a + b + c;
}

#define CASES(X) \
	X(i_arith) X(i_arith32) X(i_flags) X(i_overflow) X(i_div) X(i_mul128) X(i_mull) X(i_shift) X(i_bitfield) X(i_bits) X(i_ext) X(i_csel) X(i_switch) X(i_call) X(i_deep) X(i_deepbl) X(i_global) X(i_fnptr) X(i_crc) \
	X(m_sizes) X(m_struct) X(m_sort) X(m_string) X(m_atomic) X(m_atomicmm) X(m_wide) \
	X(v_u8) X(v_i8) X(v_u16) X(v_i16) X(v_u32) X(v_i32) X(v_u64) X(v_i64) X(v_widen) X(v_narrow) X(v_shuffle) X(v_minmax) \
	X(f_arith) X(f_arithf) X(f_cmp) X(f_conv) X(f_round) X(f_minmax) X(f_loop) X(f_loopd) X(f_call) \
	X(n_sat8) X(n_sat16) X(n_shift) X(n_widen) X(n_perm) X(n_dot) X(n_aes) X(n_sha256) X(n_sha1) X(n_sha512) X(n_fp) X(n_half)
typedef u64 (*casefn)(u64, u64, u64, u8 *);
#define PTR(n) n,
#define STR(n) #n,
extern const casefn a64_cases[];
const casefn a64_cases[] = {CASES(PTR) 0};
#if !ARM
extern const char *const a64_names[];
const char *const a64_names[] = {CASES(STR) 0};
#endif
