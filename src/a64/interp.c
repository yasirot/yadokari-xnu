/*
 * SPDX-License-Identifier: MIT
 *
 * arm64 のインタプリタ: 整数、分岐、メモリ、システムの命令 (a64.h)。動作の基準で、速さは狙わない。
 * 命令の形は Arm Architecture Reference Manual (A-profile) の A64 の符号化の表の順。PAC は署名も検証もせずに値を通す
 * (arm64.md の「PAC」)。どの命令も、メモリを触り終えてからレジスタを書く (フォルトでやり直せるように)。
 */
#include "a64.h"
#include <string.h>
#ifdef A64_KERNEL
/* カーネル (src/xnu-arch/a64k_interp.c が arm64 の kext のために取り込む)。XNU は標準の見出しを使えない (-nostdinc) */
#define __rdtsc() __builtin_ia32_rdtsc()
#else
#include <x86intrin.h>
#endif

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
typedef int32_t i32;
typedef int64_t i64;
typedef unsigned __int128 u128;
typedef __int128 i128;

#define BITS(v, hi, lo) (((v) >> (lo)) & ((1u << ((hi) - (lo) + 1)) - 1))
#define BIT(v, n) (((v) >> (n)) & 1u)

static inline i64 sext(u64 v, unsigned bits)
{
	return (i64)(v << (64 - bits)) >> (64 - bits);
}
static inline u64 ones(unsigned n)
{
	return n >= 64 ? ~0ull : (1ull << n) - 1;
}
/* 31 番は 0 (XZR) */
static inline u64 rx(const struct a64_cpu *c, unsigned n)
{
	return n == 31 ? 0 : c->x[n];
}
static inline void wx(struct a64_cpu *c, unsigned n, u64 v)
{
	if (n != 31)
		c->x[n] = v;
}
/* 31 番は SP */
static inline u64 rsp_(const struct a64_cpu *c, unsigned n)
{
	return n == 31 ? c->sp : c->x[n];
}
static inline void wsp_(struct a64_cpu *c, unsigned n, u64 v)
{
	if (n == 31)
		c->sp = v;
	else
		c->x[n] = v;
}
/* sf が 0 なら下 32 ビット */
static inline u64 w(u64 v, int sf)
{
	return sf ? v : (u32)v;
}
static inline u64 ror(u64 v, unsigned n, unsigned bits)
{
	v &= ones(bits);
	n %= bits;
	return n ? ((v >> n) | (v << (bits - n))) & ones(bits) : v;
}

void a64_init(struct a64_cpu *c)
{
	memset(c, 0, sizeof *c);
	c->counter_freq = 1000000000;
}

int a64_cond(const struct a64_cpu *c, unsigned cond)
{
	u32 f = c->nzcv;
	int n = !!(f & A64_N), z = !!(f & A64_Z), cy = !!(f & A64_C), v = !!(f & A64_V), r;
	switch (cond >> 1) {
	case 0: r = z; break;
	case 1: r = cy; break;
	case 2: r = n; break;
	case 3: r = v; break;
	case 4: r = cy && !z; break;
	case 5: r = n == v; break;
	case 6: r = n == v && !z; break;
	default: return 1; /* AL と NV */
	}
	return (cond & 1) ? !r : r;
}

/* a + b + carry。flags なら NZCV も */
static u64 addc(struct a64_cpu *c, u64 a, u64 b, unsigned carry, int sf, int flags)
{
	u64 r;
	unsigned cy, v, n;
	if (sf) {
		u128 t = (u128)a + b + carry;
		r = (u64)t;
		cy = (unsigned)(t >> 64);
		v = (unsigned)(((a ^ r) & (b ^ r)) >> 63);
		n = (unsigned)(r >> 63);
	} else {
		a = (u32)a;
		b = (u32)b;
		u64 t = a + b + carry;
		r = (u32)t;
		cy = (unsigned)(t >> 32);
		v = (unsigned)(((a ^ r) & (b ^ r)) >> 31) & 1;
		n = (unsigned)(r >> 31);
	}
	if (flags)
		c->nzcv = n << 31 | (u32)(r == 0) << 30 | cy << 29 | v << 28;
	return r;
}
static void logic_flags(struct a64_cpu *c, u64 r, int sf)
{
	c->nzcv = (u32)(sf ? r >> 63 : (r >> 31) & 1) << 31 | (u32)(w(r, sf) == 0) << 30;
}

int a64_bitmask(unsigned n, unsigned imms, unsigned immr, int logical, u64 *wmask, u64 *tmask)
{
	unsigned v = n << 6 | (~imms & 63);
	if (v < 2)
		return 0;
	unsigned len = 31 - (unsigned)__builtin_clz(v), levels = (1u << len) - 1, esize = 1u << len;
	if (logical && (imms & levels) == levels)
		return 0;
	unsigned s = imms & levels, r = immr & levels, d = (s - r) & levels;
	u64 we = ror(ones(s + 1), r, esize), te = ones(d + 1);
	for (unsigned k = esize; k < 64; k *= 2) {
		we |= we << k;
		te |= te << k;
	}
	*wmask = we;
	if (tmask)
		*tmask = te;
	return 1;
}

/* --- 即値のデータ処理 --- */
static enum a64_stop dp_imm(struct a64_cpu *c, u32 i)
{
	unsigned rd = BITS(i, 4, 0), rn = BITS(i, 9, 5);
	int sf = BIT(i, 31);
	switch (BITS(i, 25, 23)) {
	case 0:
	case 1: { /* ADR、ADRP */
		i64 imm = sext((u64)BITS(i, 23, 5) << 2 | BITS(i, 30, 29), 21);
		wx(c, rd, sf ? (c->pc & ~0xfffull) + ((u64)imm << 12) : c->pc + (u64)imm);
		return A64_OK;
	}
	case 2: { /* ADD / SUB (即値) */
		u64 imm = (u64)BITS(i, 21, 10) << (BIT(i, 22) ? 12 : 0);
		int sub = BIT(i, 30), s = BIT(i, 29);
		u64 r = addc(c, rsp_(c, rn), sub ? ~imm : imm, sub, sf, s);
		if (s)
			wx(c, rd, r);
		else
			wsp_(c, rd, r);
		return A64_OK;
	}
	case 4: { /* 論理 (即値) */
		u64 m;
		if ((!sf && BIT(i, 22)) || !a64_bitmask(BIT(i, 22), BITS(i, 15, 10), BITS(i, 21, 16), 1, &m, NULL))
			return A64_UNDEF;
		u64 a = rx(c, rn), r;
		switch (BITS(i, 30, 29)) {
		case 0: r = a & m; break;
		case 1: r = a | m; break;
		case 2: r = a ^ m; break;
		default:
			r = w(a & m, sf);
			logic_flags(c, r, sf);
			wx(c, rd, r);
			return A64_OK;
		}
		wsp_(c, rd, w(r, sf));
		return A64_OK;
	}
	case 5: { /* MOVN、MOVZ、MOVK */
		unsigned hw = BITS(i, 22, 21), opc = BITS(i, 30, 29);
		if (opc == 1 || (!sf && hw > 1))
			return A64_UNDEF;
		u64 v = (u64)BITS(i, 20, 5) << (hw * 16);
		if (opc == 0)
			v = ~v;
		else if (opc == 3)
			v |= rx(c, rd) & ~(0xffffull << (hw * 16));
		wx(c, rd, w(v, sf));
		return A64_OK;
	}
	case 6: { /* SBFM、BFM、UBFM */
		unsigned opc = BITS(i, 30, 29), r = BITS(i, 21, 16), s = BITS(i, 15, 10), bits = sf ? 64 : 32;
		u64 wm, tm;
		if (opc == 3 || BIT(i, 22) != (u32)sf || r >= bits || s >= bits || !a64_bitmask((unsigned)sf, s, r, 0, &wm, &tm))
			return A64_UNDEF;
		u64 src = w(rx(c, rn), sf), dst = opc == 1 ? rx(c, rd) : 0;
		u64 bot = (dst & ~wm) | (ror(src, r, bits) & wm);
		u64 top = opc == 0 ? ((src >> s) & 1 ? ~0ull : 0) : dst;
		wx(c, rd, w((top & ~tm) | (bot & tm), sf));
		return A64_OK;
	}
	case 7: { /* EXTR */
		unsigned lsb = BITS(i, 15, 10), bits = sf ? 64 : 32;
		if (BITS(i, 30, 29) || BIT(i, 21) || BIT(i, 22) != (u32)sf || lsb >= bits)
			return A64_UNDEF;
		u64 hi = w(rx(c, rn), sf), lo = w(rx(c, BITS(i, 20, 16)), sf);
		wx(c, rd, lsb ? w(lo >> lsb | hi << (bits - lsb), sf) : lo);
		return A64_OK;
	}
	}
	return A64_UNDEF;
}

/* --- レジスタのデータ処理 --- */
static u64 shift_reg(u64 v, unsigned type, unsigned n, int sf)
{
	unsigned bits = sf ? 64 : 32;
	v = w(v, sf);
	switch (type) {
	case 0: return w(v << n, sf);
	case 1: return v >> n;
	case 2: return w((u64)(sext(v, bits) >> n), sf);
	default: return ror(v, n, bits);
	}
}
static u64 extend_reg(u64 v, unsigned opt, unsigned shift)
{
	unsigned bits = 8u << (opt & 3);
	if (bits < 64)
		v = opt & 4 ? (u64)sext(v, bits) : v & ones(bits);
	return v << shift;
}
static u32 crc32(u32 crc, u64 v, unsigned bytes, u32 poly)
{
	for (unsigned k = 0; k < bytes; k++) {
		crc ^= (u8)(v >> (8 * k));
		for (int b = 0; b < 8; b++)
			crc = crc & 1 ? crc >> 1 ^ poly : crc >> 1;
	}
	return crc;
}
/* PACGA: 鍵付きのハッシュ (本物の値とは違う。上の 32 ビットに入れる) */
static u64 pacga(const struct a64_cpu *c, u64 a, u64 b)
{
	u64 h = a ^ c->pacga_key[0] ^ 0x9e3779b97f4a7c15ull;
	h = (h ^ h >> 30) * 0xbf58476d1ce4e5b9ull;
	h ^= b + c->pacga_key[1];
	h = (h ^ h >> 27) * 0x94d049bb133111ebull;
	h ^= h >> 31;
	return h & 0xffffffff00000000ull;
}
static enum a64_stop dp_1src(struct a64_cpu *c, u32 i)
{
	unsigned rd = BITS(i, 4, 0), rn = BITS(i, 9, 5), op = BITS(i, 15, 10);
	int sf = BIT(i, 31);
	u64 v = w(rx(c, rn), sf), r = 0;
	if (BITS(i, 20, 16) == 1 && sf) {
		/* PACIA 〜 AUTDB (0〜7)、Z の付く形 (8〜15)、XPACI (16)、XPACD (17) */
		if (op < 8) {
			if (c->pac_hook && (op == 2 || op == 6))
				wx(c, rd, c->pac_hook(c, op, rx(c, rd), rsp_(c, rn)));
			return A64_OK;
		}
		if (op < 18 && rn == 31) {
			if (op >= 16) {
				/* 署名のビットを番地のビット 55 で埋める。データの番地は上の 1 バイトを残す (TBI) */
				v = rx(c, rd);
				u64 m = op == 16 ? 0xffff800000000000ull : 0x00ff800000000000ull;
				wx(c, rd, v & (1ull << 55) ? v | m : v & ~m);
			}
			return A64_OK;
		}
		return A64_UNDEF;
	}
	if (BITS(i, 20, 16))
		return A64_UNDEF;
	switch (op) {
	case 0:
		for (unsigned k = 0; k < (sf ? 64u : 32u); k++)
			r = r << 1 | ((v >> k) & 1);
		break;
	case 1:
		r = (v & 0x00ff00ff00ff00ffull) << 8 | (v >> 8 & 0x00ff00ff00ff00ffull);
		break;
	case 2:
		r = sf ? (u64)__builtin_bswap32((u32)(v >> 32)) << 32 | __builtin_bswap32((u32)v) : __builtin_bswap32((u32)v);
		break;
	case 3:
		if (!sf)
			return A64_UNDEF;
		r = __builtin_bswap64(v);
		break;
	case 4:
		r = v ? (u64)__builtin_clzll(v) - (sf ? 0 : 32) : (sf ? 64 : 32);
		break;
	case 5: {
		u64 s = (u64)sext(v, sf ? 64 : 32);
		s ^= (u64)((i64)s >> 63);
		r = (s ? (u64)__builtin_clzll(s) : 64) - 1 - (sf ? 0 : 32);
		break;
	}
	default:
		return A64_UNDEF;
	}
	wx(c, rd, r);
	return A64_OK;
}
static enum a64_stop dp_2src(struct a64_cpu *c, u32 i)
{
	unsigned rd = BITS(i, 4, 0), op = BITS(i, 15, 10);
	int sf = BIT(i, 31);
	u64 a = w(rx(c, BITS(i, 9, 5)), sf), b = w(rx(c, BITS(i, 20, 16)), sf), r;
	unsigned bits = sf ? 64 : 32;
	switch (op) {
	case 2:
		r = b ? a / b : 0;
		break;
	case 3: {
		i64 x = sext(a, bits), y = sext(b, bits);
		r = y == 0 ? 0 : y == -1 ? 0 - (u64)x : (u64)(x / y); /* 最小値 / -1 は最小値のまま */
		break;
	}
	case 8: case 9: case 10: case 11:
		r = shift_reg(a, op - 8, (unsigned)(b % bits), sf);
		break;
	case 12:
		if (!sf)
			return A64_UNDEF;
		r = pacga(c, a, rsp_(c, BITS(i, 20, 16)));
		break;
	case 16: case 17: case 18: case 19: case 20: case 21: case 22: case 23: {
		unsigned sz = op & 3;
		if ((sz == 3) != sf)
			return A64_UNDEF;
		r = crc32((u32)a, rx(c, BITS(i, 20, 16)), 1u << sz, op & 4 ? 0x82f63b78u : 0xedb88320u);
		break;
	}
	default:
		return A64_UNDEF;
	}
	wx(c, rd, w(r, sf));
	return A64_OK;
}
static enum a64_stop dp_reg(struct a64_cpu *c, u32 i)
{
	unsigned rd = BITS(i, 4, 0), rn = BITS(i, 9, 5), rm = BITS(i, 20, 16);
	int sf = BIT(i, 31);
	if (BITS(i, 28, 24) == 0x0a) { /* 論理 (シフト付き) */
		unsigned n = BITS(i, 15, 10);
		if (!sf && n > 31)
			return A64_UNDEF;
		u64 b = shift_reg(rx(c, rm), BITS(i, 23, 22), n, sf), a = rx(c, rn), r;
		if (BIT(i, 21))
			b = ~b;
		switch (BITS(i, 30, 29)) {
		case 1: r = a | b; break;
		case 2: r = a ^ b; break;
		default: r = a & b; break;
		}
		r = w(r, sf);
		if (BITS(i, 30, 29) == 3)
			logic_flags(c, r, sf);
		wx(c, rd, r);
		return A64_OK;
	}
	if (BITS(i, 28, 24) == 0x0b) { /* ADD / SUB (シフト付き、伸ばし付き) */
		int sub = BIT(i, 30), s = BIT(i, 29);
		u64 a, b;
		if (BIT(i, 21)) {
			unsigned sh = BITS(i, 12, 10);
			if (BITS(i, 23, 22) || sh > 4)
				return A64_UNDEF;
			a = rsp_(c, rn);
			b = extend_reg(rx(c, rm), BITS(i, 15, 13), sh);
		} else {
			unsigned n = BITS(i, 15, 10), t = BITS(i, 23, 22);
			if (t == 3 || (!sf && n > 31))
				return A64_UNDEF;
			a = rx(c, rn);
			b = shift_reg(rx(c, rm), t, n, sf);
		}
		u64 r = addc(c, a, sub ? ~b : b, (unsigned)sub, sf, s);
		if (BIT(i, 21) && !s)
			wsp_(c, rd, r);
		else
			wx(c, rd, r);
		return A64_OK;
	}
	if (BITS(i, 28, 24) == 0x1b) { /* 3 つのレジスタ */
		unsigned ra = BITS(i, 14, 10), op = BITS(i, 23, 21), o0 = BIT(i, 15);
		u64 n = rx(c, rn), m = rx(c, rm), a = rx(c, ra), p;
		if (BITS(i, 30, 29) || (op && !sf))
			return A64_UNDEF;
		switch (op) {
		case 0: p = n * m; break;
		case 1: p = (u64)((i64)(i32)n * (i32)m); break;
		case 5: p = (u64)(u32)n * (u32)m; break;
		case 2:
		case 6:
			if (o0)
				return A64_UNDEF;
			wx(c, rd, op == 2 ? (u64)(((i128)(i64)n * (i64)m) >> 64) : (u64)(((u128)n * m) >> 64));
			return A64_OK;
		default:
			return A64_UNDEF;
		}
		wx(c, rd, w(o0 ? a - p : a + p, sf));
		return A64_OK;
	}
	/* 0x1a */
	switch (BITS(i, 23, 21)) {
	case 0: {
		unsigned op2 = BITS(i, 15, 10);
		if (op2 == 0) { /* ADC、SBC */
			u64 b = rx(c, rm);
			wx(c, rd, addc(c, rx(c, rn), BIT(i, 30) ? ~b : b, !!(c->nzcv & A64_C), sf, BIT(i, 29)));
			return A64_OK;
		}
		if ((op2 & 0x1f) == 1 && sf && !BIT(i, 30) && BIT(i, 29) && !BIT(i, 4)) { /* RMIF */
			u32 v = (u32)ror(rx(c, rn), BITS(i, 20, 15), 64) & 15, m = BITS(i, 3, 0);
			c->nzcv = ((c->nzcv >> 28 & ~m) | (v & m)) << 28;
			return A64_OK;
		}
		if ((op2 & 0xf) == 2 && !sf && !BIT(i, 30) && BIT(i, 29) && !BITS(i, 20, 15) && BITS(i, 4, 0) == 13) { /* SETF8、SETF16 */
			unsigned top = BIT(i, 14) ? 15 : 7;
			u64 v = rx(c, rn);
			c->nzcv = (c->nzcv & A64_C) | (u32)((v >> top) & 1) << 31 | (u32)((v & ones(top + 1)) == 0) << 30 |
				  (u32)(((v >> (top + 1)) ^ (v >> top)) & 1) << 28;
			return A64_OK;
		}
		return A64_UNDEF;
	}
	case 2: { /* CCMN、CCMP */
		if (!BIT(i, 29) || BIT(i, 10) || BIT(i, 4))
			return A64_UNDEF;
		if (!a64_cond(c, BITS(i, 15, 12))) {
			c->nzcv = BITS(i, 3, 0) << 28;
			return A64_OK;
		}
		u64 b = BIT(i, 11) ? rm : rx(c, rm);
		int sub = BIT(i, 30);
		(void)addc(c, rx(c, rn), sub ? ~b : b, (unsigned)sub, sf, 1);
		return A64_OK;
	}
	case 4: { /* CSEL、CSINC、CSINV、CSNEG */
		if (BIT(i, 29) || BIT(i, 11))
			return A64_UNDEF;
		u64 r;
		if (a64_cond(c, BITS(i, 15, 12))) {
			r = rx(c, rn);
		} else {
			r = rx(c, rm);
			if (BIT(i, 30))
				r = ~r;
			if (BIT(i, 10))
				r++;
		}
		wx(c, rd, w(r, sf));
		return A64_OK;
	}
	case 6:
		if (BIT(i, 29))
			return A64_UNDEF;
		return BIT(i, 30) ? dp_1src(c, i) : dp_2src(c, i);
	}
	return A64_UNDEF;
}

/* --- 分岐とシステム --- */
#define SYSREG(op0, op1, n, m, op2) ((op0) << 14 | (op1) << 11 | (n) << 7 | (m) << 3 | (op2))
static enum a64_stop sysreg(struct a64_cpu *c, u32 i)
{
	unsigned rt = BITS(i, 4, 0), key = BITS(i, 20, 5);
	int read = BIT(i, 21);
	u64 v = rx(c, rt);
	switch (key) {
	case SYSREG(3, 3, 4, 2, 0): /* NZCV */
		if (read)
			v = c->nzcv;
		else
			c->nzcv = (u32)v & 0xf0000000u;
		break;
	case SYSREG(3, 3, 4, 4, 0): /* FPCR */
		if (read)
			v = c->fpcr;
		else
			c->fpcr = (u32)v & 0x07f79f00u;
		break;
	case SYSREG(3, 3, 4, 4, 1): /* FPSR */
		if (read)
			v = c->fpsr;
		else
			c->fpsr = (u32)v & 0xf800009fu;
		break;
	case SYSREG(3, 3, 13, 0, 2): /* TPIDR_EL0 */
		if (read)
			v = c->tpidr_el0;
		else
			c->tpidr_el0 = v;
		break;
	case SYSREG(3, 3, 13, 0, 3): /* TPIDRRO_EL0 */
		if (!read)
			return A64_UNDEF;
		v = c->tpidrro_el0;
		break;
	case SYSREG(3, 3, 14, 0, 0): /* CNTFRQ_EL0 */
		if (!read)
			return A64_UNDEF;
		v = c->counter_freq;
		break;
	case SYSREG(3, 3, 14, 0, 2): /* CNTVCT_EL0 */
	case SYSREG(3, 3, 14, 0, 6): /* CNTVCTSS_EL0 */
		if (!read)
			return A64_UNDEF;
		v = c->counter ? c->counter() : __rdtsc();
		break;
	case SYSREG(3, 3, 0, 0, 1): /* CTR_EL0: 命令とデータのキャッシュの行は 64 バイト。IC IVAU が要る */
		if (!read)
			return A64_UNDEF;
		v = 0x8444c004u;
		break;
	case SYSREG(3, 3, 0, 0, 7): /* DCZID_EL0: DC ZVA は 64 バイト */
		if (!read)
			return A64_UNDEF;
		v = 4;
		break;
	case SYSREG(3, 3, 4, 2, 5): /* DIT */
	case SYSREG(3, 3, 4, 2, 6): /* SSBS */
		v = 0;
		break;
	default:
		return A64_UNDEF;
	}
	if (read)
		wx(c, rt, v);
	return A64_OK;
}
static enum a64_stop sys_insn(struct a64_cpu *c, u32 i)
{
	unsigned op0 = BITS(i, 20, 19), op1 = BITS(i, 18, 16), crn = BITS(i, 15, 12), crm = BITS(i, 11, 8), op2 = BITS(i, 7, 5),
		 rt = BITS(i, 4, 0);
	if (op0 >= 2)
		return sysreg(c, i);
	if (BIT(i, 21))
		return A64_UNDEF;
	if (op0 == 0) {
		if (rt != 31)
			return A64_UNDEF;
		if (op1 == 3 && crn == 2) /* HINT。PACIASP、AUTIBSP、XPACLRI、BTI も (PAC は値を変えない) */
			return A64_OK;
		if (op1 == 3 && crn == 3) {
			switch (op2) {
			case 2: /* CLREX */
				c->ex_size = 0;
				return A64_OK;
			case 4: /* DSB */
			case 5: /* DMB */
				if ((crm & 3) == 3 || crm == 0)
					__atomic_thread_fence(__ATOMIC_SEQ_CST);
				else
					__atomic_signal_fence(__ATOMIC_SEQ_CST); /* LD だけ、ST だけ: x86 の順番で足りる */
				return A64_OK;
			case 6: /* ISB */
			case 7: /* SB */
				return A64_OK;
			}
			return A64_UNDEF;
		}
		if (crn == 4) {
			if (op1 == 0 && op2 == 0) { /* CFINV */
				c->nzcv ^= A64_C;
				return A64_OK;
			}
			if (op1 == 0 && (op2 == 1 || op2 == 2)) {
				int n = !!(c->nzcv & A64_N), z = !!(c->nzcv & A64_Z), cy = !!(c->nzcv & A64_C), v = !!(c->nzcv & A64_V);
				if (op2 == 1) /* XAFLAG */
					c->nzcv = (u32)(!cy && !z) << 31 | (u32)(z && cy) << 30 | (u32)(cy || z) << 29 | (u32)(!cy && z) << 28;
				else /* AXFLAG */
					c->nzcv = (u32)(z || v) << 30 | (u32)(cy && !v) << 29;
				(void)n;
				return A64_OK;
			}
			if (op1 == 3 && (op2 == 1 || op2 == 2)) /* SSBS、DIT */
				return A64_OK;
		}
		return A64_UNDEF;
	}
	/* SYS: ユーザーから使えるキャッシュの操作 */
	if (op1 == 3 && crn == 7 && op2 == 1) {
		u64 va = rx(c, rt);
		switch (crm) {
		case 4: /* DC ZVA */
			memset((void *)((uintptr_t)((i64)(va << 8) >> 8) & ~(uintptr_t)63), 0, 64); /* 上の 8 ビットは見ない (下の UA) */
			return A64_OK;
		case 5: /* IC IVAU */
			if (c->icache_inval)
				c->icache_inval(c, va & ~63ull);
			return A64_OK;
		case 10: case 11: case 12: case 13: case 14: /* DC CVAC、CVAU、CVAP、CVADP、CIVAC */
			return A64_OK;
		}
	}
	return A64_UNDEF;
}
/* 飛び先は *next に */
static enum a64_stop branch(struct a64_cpu *c, u32 i, u64 *next)
{
	if (BITS(i, 30, 26) == 5) { /* B、BL */
		if (BIT(i, 31))
			c->x[30] = c->pc + 4;
		*next = c->pc + (u64)sext((u64)BITS(i, 25, 0) << 2, 28);
		return A64_OK;
	}
	if (BITS(i, 30, 25) == 0x1a) { /* CBZ、CBNZ */
		if ((w(rx(c, BITS(i, 4, 0)), BIT(i, 31)) == 0) != BIT(i, 24))
			*next = c->pc + (u64)sext((u64)BITS(i, 23, 5) << 2, 21);
		return A64_OK;
	}
	if (BITS(i, 30, 25) == 0x1b) { /* TBZ、TBNZ */
		unsigned b = BIT(i, 31) << 5 | BITS(i, 23, 19);
		if (((rx(c, BITS(i, 4, 0)) >> b) & 1) == BIT(i, 24))
			*next = c->pc + (u64)sext((u64)BITS(i, 18, 5) << 2, 16);
		return A64_OK;
	}
	switch (i >> 24) {
	case 0x54:
		if (BIT(i, 4))
			return A64_UNDEF;
		if (a64_cond(c, BITS(i, 3, 0)))
			*next = c->pc + (u64)sext((u64)BITS(i, 23, 5) << 2, 21);
		return A64_OK;
	case 0xd4:
		if (BITS(i, 23, 21) == 0 && BITS(i, 4, 0) == 1)
			return A64_SVC;
		if (BITS(i, 23, 21) == 1 && BITS(i, 4, 0) == 0)
			return A64_BRK;
		return A64_UNDEF;
	case 0xd5:
		return BITS(i, 23, 22) ? A64_UNDEF : sys_insn(c, i);
	}
	if (i >> 25 == 0x6b && BITS(i, 20, 16) == 31) { /* BR、BLR、RET と PAC の付く形 */
		unsigned opc = BITS(i, 24, 21), op3 = BITS(i, 15, 10), op4 = BITS(i, 4, 0), rn = BITS(i, 9, 5);
		u64 t;
		if (opc <= 2 && op3 == 0 && op4 == 0) {
			t = rx(c, rn);
		} else if (opc <= 1 && (op3 & 0x3e) == 2 && op4 == 31) { /* BRAAZ、BLRAAZ など */
			t = rx(c, rn);
		} else if (opc == 2 && (op3 & 0x3e) == 2 && op4 == 31 && rn == 31) { /* RETAA、RETAB */
			t = c->x[30];
		} else if ((opc == 8 || opc == 9) && (op3 & 0x3e) == 2) { /* BRAA、BLRAA など */
			t = rx(c, rn);
		} else {
			return A64_UNDEF;
		}
		if ((opc & 7) == 1)
			c->x[30] = c->pc + 4;
		*next = t;
		return A64_OK;
	}
	return A64_UNDEF;
}

/* --- メモリ --- */
/*
 * データの番地の上の 8 ビットは目印に使ってよく、読み書きでは見ない (TBI。macOS のユーザーモードは有効。libobjc はメソッドの表の番地のビット 63 に印を
 * 付けたまま書き込む)。書き戻しと LDXR の覚えには、印の付いたままの値を使う
 */
#ifdef A64_KERNEL
/*
 * カーネル: 番地は窓の形 (下 44 ビット。src/xnu-arch/include/ydk_xnu/window.h)。arm64 の kext は案 A のパスを通っていない
 * ので、本物の形 (上位 20 ビットが 1) の番地をここで窓の形にする。PAC の印は付けないので、それを外すことは要らない
 */
extern void a64k_bad_addr(u64 va);
static inline u64 a64k_ua(u64 va)
{
	va &= 0x00000FFFFFFFFFFFull;
	/* 0 の近くと、解けなかった記号の印の番地 (4 GB から 16 MB。a64k_ydk.c): arm64 の pc や記号の名前を名指しして止める */
	if (__builtin_expect(va < 0x4000 || (va >= 0x100000000ull && va < 0x101000000ull), 0))
		a64k_bad_addr(va);
	return va;
}
#define UA(va) ((uintptr_t)a64k_ua((u64)(va)))
#else
#define UA(va) ((uintptr_t)((i64)((u64)(va) << 8) >> 8))
#endif
static inline u64 ld(u64 va, unsigned sz)
{
	const volatile void *p = (const volatile void *)UA(va);
	switch (sz) {
	case 0: return *(const volatile u8 *)p;
	case 1: return *(const volatile u16 *)p;
	case 2: return *(const volatile u32 *)p;
	default: return *(const volatile u64 *)p;
	}
}
static inline void st(u64 va, unsigned sz, u64 v)
{
	volatile void *p = (volatile void *)UA(va);
	switch (sz) {
	case 0: *(volatile u8 *)p = (u8)v; break;
	case 1: *(volatile u16 *)p = (u16)v; break;
	case 2: *(volatile u32 *)p = (u32)v; break;
	default: *(volatile u64 *)p = v; break;
	}
}
/* STLR: 後の LDAR に追い越されないように、ロックの付く命令で書く */
static inline void st_rel(u64 va, unsigned sz, u64 v)
{
	void *p = (void *)UA(va);
	switch (sz) {
	case 0: __atomic_store_n((u8 *)p, (u8)v, __ATOMIC_SEQ_CST); break;
	case 1: __atomic_store_n((u16 *)p, (u16)v, __ATOMIC_SEQ_CST); break;
	case 2: __atomic_store_n((u32 *)p, (u32)v, __ATOMIC_SEQ_CST); break;
	default: __atomic_store_n((u64 *)p, v, __ATOMIC_SEQ_CST); break;
	}
}
/* 比べて入れ替える。元の中身を返す */
static u64 cas(u64 va, unsigned sz, u64 old, u64 new)
{
	void *p = (void *)UA(va);
	switch (sz) {
	case 0: { u8 o = (u8)old; __atomic_compare_exchange_n((u8 *)p, &o, (u8)new, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST); return o; }
	case 1: { u16 o = (u16)old; __atomic_compare_exchange_n((u16 *)p, &o, (u16)new, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST); return o; }
	case 2: { u32 o = (u32)old; __atomic_compare_exchange_n((u32 *)p, &o, (u32)new, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST); return o; }
	default: { u64 o = old; __atomic_compare_exchange_n((u64 *)p, &o, new, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST); return o; }
	}
}
/* 16 バイト (揃っていること)。val[2] は元の中身になる。入れ替えたら 1 */
static int cas16(u64 va, u64 val[2], u64 n0, u64 n1)
{
	u8 ok;
	__asm__ volatile("lock cmpxchg16b %1" : "=@ccz"(ok), "+m"(*(volatile u128 *)UA(va)), "+a"(val[0]), "+d"(val[1])
			 : "b"(n0), "c"(n1) : "memory");
	return ok;
}

/*
 * 2 つ組の読み書き (sz は 1 つの大きさ、2 か 3)。揃っていれば、全体を 1 回で (FEAT_LSE2。訳は jit.c の pair_x)
 */
static void ld_pair(u64 va, unsigned sz, u64 v[2])
{
	u64 p = UA(va);
	if (sz == 3 && !(p & 15)) {
		__asm__ volatile("movdqa %1, %%xmm0\n\tmovdqu %%xmm0, %0" : "=m"(*(u128 *)v) : "m"(*(const volatile u128 *)p) : "xmm0");
	} else if (sz == 2 && !(p & 7)) {
		u64 x = ld(va, 3);
		v[0] = (u32)x;
		v[1] = x >> 32;
	} else {
		v[0] = ld(va, sz);
		v[1] = ld(va + (1u << sz), sz);
	}
}
static void st_pair(u64 va, unsigned sz, u64 a, u64 b)
{
	u64 p = UA(va), v[2] = {a, b};
	if (sz == 3 && !(p & 15)) {
		__asm__ volatile("movdqu %1, %%xmm0\n\tmovdqa %%xmm0, %0" : "=m"(*(volatile u128 *)p) : "m"(*(const u128 *)v) : "xmm0");
	} else if (sz == 2 && !(p & 7)) {
		st(va, 3, (u32)a | b << 32);
	} else {
		st(va, sz, a);
		st(va + (1u << sz), sz, b);
	}
}

static enum a64_stop ldst_excl(struct a64_cpu *c, u32 i)
{
	unsigned sz = BITS(i, 31, 30), rs = BITS(i, 20, 16), rt2 = BITS(i, 14, 10), rn = BITS(i, 9, 5), rt = BITS(i, 4, 0);
	int o2 = BIT(i, 23), load = BIT(i, 22), o1 = BIT(i, 21), o0 = BIT(i, 15);
	u64 va = rsp_(c, rn);
	if (o2 && !o1) { /* LDAR、STLR (o0 が 0 は LDLAR、STLLR) */
		if (load)
			wx(c, rt, ld(va, sz));
		else
			st_rel(va, sz, rx(c, rt));
		return A64_OK;
	}
	if (o2 && o1) { /* CAS */
		if (rt2 != 31)
			return A64_UNDEF;
		u64 old = rx(c, rs) & ones(8u << sz);
		wx(c, rs, cas(va, sz, old, rx(c, rt)));
		return A64_OK;
	}
	if (o1 && !(sz & 2)) { /* CASP */
		if (rt2 != 31 || (rs & 1) || (rt & 1))
			return A64_UNDEF;
		if (sz & 1) {
			u64 v[2] = {c->x[rs], rx(c, rs + 1)};
			(void)cas16(va, v, c->x[rt], rx(c, rt + 1));
			c->x[rs] = v[0];
			wx(c, rs + 1, v[1]);
		} else {
			u64 o = cas(va, 3, (u32)c->x[rs] | rx(c, rs + 1) << 32, (u32)c->x[rt] | rx(c, rt + 1) << 32);
			c->x[rs] = (u32)o;
			wx(c, rs + 1, o >> 32);
		}
		return A64_OK;
	}
	(void)o0; /* A / L の付く形も、x86 のロックの付く命令と強い順番で足りる */
	unsigned bytes = (1u << sz) << o1;
	if (load) {
		u64 v0, v1 = 0;
		if (o1 && sz == 3) {
			u64 v[2];
			ld_pair(va, 3, v);
			v0 = v[0];
			v1 = v[1];
		} else if (o1) {
			u64 v = ld(va, 3);
			v0 = (u32)v;
			v1 = v >> 32;
		} else {
			v0 = ld(va, sz);
		}
		c->ex_addr = va;
		c->ex_size = bytes;
		c->ex_val[0] = v0;
		c->ex_val[1] = v1;
		wx(c, rt, v0);
		if (o1)
			wx(c, rt2, v1);
		return A64_OK;
	}
	int ok = 0;
	if (c->ex_size == bytes && c->ex_addr == va) {
		if (o1 && sz == 3) {
			u64 v[2] = {c->ex_val[0], c->ex_val[1]};
			ok = cas16(va, v, rx(c, rt), rx(c, rt2));
		} else if (o1) {
			u64 old = c->ex_val[0] | c->ex_val[1] << 32;
			ok = cas(va, 3, old, (u32)rx(c, rt) | rx(c, rt2) << 32) == old;
		} else {
			ok = cas(va, sz, c->ex_val[0], rx(c, rt)) == c->ex_val[0];
		}
	}
	c->ex_size = 0;
	wx(c, rs, !ok);
	return A64_OK;
}

/* V のレジスタの下 2^sz バイト (sz 0〜4) */
static void vld(u64 va, unsigned sz, union a64_v *v)
{
	union a64_v t = {{0}};
	if (sz == 4)
		memcpy(&t, (const void *)UA(va), 16);
	else
		t.d[0] = ld(va, sz);
	*v = t;
}
static void vst(u64 va, unsigned sz, const union a64_v *v)
{
	if (sz == 4)
		memcpy((void *)UA(va), v, 16);
	else
		st(va, sz, v->d[0]);
}

static enum a64_stop ldst_pair(struct a64_cpu *c, u32 i)
{
	unsigned opc = BITS(i, 31, 30), type = BITS(i, 24, 23), rt2 = BITS(i, 14, 10), rn = BITS(i, 9, 5), rt = BITS(i, 4, 0);
	int v = BIT(i, 26), load = BIT(i, 22);
	unsigned sz = v ? 2 + opc : opc == 2 ? 3 : 2;
	if (opc == 3 || (!v && opc == 1 && (!load || type == 0)))
		return A64_UNDEF;
	i64 off = sext(BITS(i, 21, 15), 7) * (1 << sz);
	u64 base = rsp_(c, rn), va = type == 1 ? base : base + (u64)off;
	if (v) {
		if (load) {
			union a64_v a, b;
			vld(va, sz, &a);
			vld(va + (1u << sz), sz, &b);
			c->v[rt] = a;
			c->v[rt2] = b;
		} else {
			vst(va, sz, &c->v[rt]);
			vst(va + (1u << sz), sz, &c->v[rt2]);
		}
	} else if (load) {
		u64 q[2];
		ld_pair(va, sz, q);
		u64 a = q[0], b = q[1];
		if (opc == 1) {
			a = (u64)(i64)(i32)a;
			b = (u64)(i64)(i32)b;
		}
		if (type & 1)
			wsp_(c, rn, base + (u64)off);
		wx(c, rt, a);
		wx(c, rt2, b);
		return A64_OK;
	} else {
		st_pair(va, sz, rx(c, rt), rx(c, rt2));
	}
	if (type & 1)
		wsp_(c, rn, base + (u64)off);
	return A64_OK;
}

static enum a64_stop atomic_op(struct a64_cpu *c, u32 i)
{
	unsigned sz = BITS(i, 31, 30), rs = BITS(i, 20, 16), op = BITS(i, 14, 12), rn = BITS(i, 9, 5), rt = BITS(i, 4, 0);
	u64 va = rsp_(c, rn), m = ones(8u << sz), s = rx(c, rs) & m;
	if (BIT(i, 15)) {
		if (op == 4 && rs == 31 && BIT(i, 23) && !BIT(i, 22)) { /* LDAPR */
			wx(c, rt, ld(va, sz));
			return A64_OK;
		}
		if (op != 0)
			return A64_UNDEF;
	}
	u64 old = ld(va, sz);
	for (;;) {
		u64 n;
		i64 a = sext(old, 8u << sz), b = sext(s, 8u << sz);
		if (BIT(i, 15)) {
			n = s; /* SWP */
		} else {
			switch (op) {
			case 0: n = old + s; break;
			case 1: n = old & ~s; break;
			case 2: n = old ^ s; break;
			case 3: n = old | s; break;
			case 4: n = a > b ? old : s; break;
			case 5: n = a < b ? old : s; break;
			case 6: n = old > s ? old : s; break;
			default: n = old < s ? old : s; break;
			}
		}
		u64 was = cas(va, sz, old, n & m);
		if (was == old)
			break;
		old = was;
	}
	wx(c, rt, old);
	return A64_OK;
}

/* 1 つのレジスタの読み書き。opc は命令の 23:22 */
static enum a64_stop ldst_one(struct a64_cpu *c, u32 i, u64 va, int wback, u64 newbase)
{
	unsigned sz = BITS(i, 31, 30), opc = BITS(i, 23, 22), rn = BITS(i, 9, 5), rt = BITS(i, 4, 0);
	if (BIT(i, 26)) {
		if (opc & 2)
			sz = 4; /* size 0 だけ (呼ぶ前に見てある) */
		if (opc & 1)
			vld(va, sz, &c->v[rt]);
		else
			vst(va, sz, &c->v[rt]);
		if (wback)
			wsp_(c, rn, newbase);
		return A64_OK;
	}
	if (opc == 0) {
		st(va, sz, rx(c, rt));
		if (wback)
			wsp_(c, rn, newbase);
		return A64_OK;
	}
	u64 v = ld(va, sz);
	if (opc == 2)
		v = (u64)sext(v, 8u << sz);
	else if (opc == 3)
		v = (u32)sext(v, 8u << sz);
	if (wback)
		wsp_(c, rn, newbase);
	wx(c, rt, v);
	return A64_OK;
}
static enum a64_stop ldst_reg(struct a64_cpu *c, u32 i)
{
	unsigned sz = BITS(i, 31, 30), opc = BITS(i, 23, 22), rn = BITS(i, 9, 5);
	int v = BIT(i, 26);
	u64 base = rsp_(c, rn);
	if (!BIT(i, 24) && BIT(i, 21)) {
		if (BITS(i, 11, 10) == 0)
			return v ? A64_UNDEF : atomic_op(c, i);
		if (BIT(i, 10)) { /* LDRAA、LDRAB */
			if (v || sz != 3)
				return A64_UNDEF;
			u64 va = base + (u64)(sext(BIT(i, 22) << 9 | BITS(i, 20, 12), 10) * 8), r = ld(va, 3);
			if (BIT(i, 11))
				wsp_(c, rn, va);
			wx(c, BITS(i, 4, 0), r);
			return A64_OK;
		}
	}
	/* 形の無い組と PRFM */
	int prfm = 0;
	if (v) {
		if ((opc & 2) && sz)
			return A64_UNDEF;
	} else if (sz == 3 && opc == 2) {
		prfm = 1;
	} else if (opc == 3 && sz >= 2) {
		return A64_UNDEF;
	}
	unsigned scale = v && (opc & 2) ? 4 : sz;
	if (BIT(i, 24)) /* 符号なしの即値 */
		return prfm ? A64_OK : ldst_one(c, i, base + ((u64)BITS(i, 21, 10) << scale), 0, 0);
	if (BIT(i, 21)) { /* レジスタのずれ */
		unsigned opt = BITS(i, 15, 13);
		if (!(opt & 2))
			return A64_UNDEF;
		return prfm ? A64_OK : ldst_one(c, i, base + extend_reg(rx(c, BITS(i, 20, 16)), opt, BIT(i, 12) ? scale : 0), 0, 0);
	}
	u64 off = (u64)sext(BITS(i, 20, 12), 9);
	switch (BITS(i, 11, 10)) {
	case 0: /* LDUR など */
		return prfm ? A64_OK : ldst_one(c, i, base + off, 0, 0);
	case 2: /* LDTR など (EL0 ではふつうと同じ) */
		return v || prfm ? A64_UNDEF : ldst_one(c, i, base + off, 0, 0);
	case 1: /* 後で足す */
		return prfm ? A64_UNDEF : ldst_one(c, i, base, 1, base + off);
	default: /* 先に足す */
		return prfm ? A64_UNDEF : ldst_one(c, i, base + off, 1, base + off);
	}
}

/* LD1〜LD4、ST1〜ST4 (まとめて、1 レーン、全レーンへ) */
static enum a64_stop ldst_struct(struct a64_cpu *c, u32 i)
{
	unsigned q = BIT(i, 30), load = BIT(i, 22), rm = BITS(i, 20, 16), rn = BITS(i, 9, 5), rt = BITS(i, 4, 0), sz = BITS(i, 11, 10);
	int post = BIT(i, 23);
	u64 base = rsp_(c, rn), va = base;
	union a64_v t[4];
	unsigned total;
	if (!post && rm)
		return A64_UNDEF;
	if (!BIT(i, 24)) { /* まとめて */
		unsigned rpt, sel;
		if (BIT(i, 21))
			return A64_UNDEF;
		switch (BITS(i, 15, 12)) {
		case 0: rpt = 1; sel = 4; break;
		case 2: rpt = 4; sel = 1; break;
		case 4: rpt = 1; sel = 3; break;
		case 6: rpt = 3; sel = 1; break;
		case 7: rpt = 1; sel = 1; break;
		case 8: rpt = 1; sel = 2; break;
		case 10: rpt = 2; sel = 1; break;
		default: return A64_UNDEF;
		}
		if (sz == 3 && !q && sel != 1)
			return A64_UNDEF;
		unsigned bytes = q ? 16 : 8, n = bytes >> sz, regs = rpt * sel;
		for (unsigned k = 0; k < regs; k++)
			t[k] = c->v[(rt + k) & 31];
		if (load)
			for (unsigned k = 0; k < regs; k++)
				t[k].d[0] = t[k].d[1] = 0;
		for (unsigned r = 0; r < rpt; r++)
			for (unsigned e = 0; e < n; e++)
				for (unsigned s = 0; s < sel; s++, va += 1u << sz) {
					u8 *p = &t[r + s].b[e << sz];
					if (load)
						memcpy(p, (const void *)UA(va), 1u << sz);
					else
						memcpy((void *)UA(va), p, 1u << sz);
				}
		if (load)
			for (unsigned k = 0; k < regs; k++)
				c->v[(rt + k) & 31] = t[k];
		total = bytes * regs;
	} else {
		unsigned op = BITS(i, 15, 13), s = BIT(i, 12), sel = ((op & 1) << 1 | BIT(i, 21)) + 1, scale = op >> 1, idx = 0;
		int rep = 0;
		switch (scale) {
		case 3:
			if (!load || s)
				return A64_UNDEF;
			scale = sz;
			rep = 1;
			break;
		case 0: idx = q << 3 | s << 2 | sz; break;
		case 1:
			if (sz & 1)
				return A64_UNDEF;
			idx = q << 2 | s << 1 | sz >> 1;
			break;
		default:
			if (sz & 2)
				return A64_UNDEF;
			if (sz & 1) {
				if (s)
					return A64_UNDEF;
				idx = q;
				scale = 3;
			} else {
				idx = q << 1 | s;
			}
		}
		for (unsigned k = 0; k < sel; k++, va += 1u << scale) {
			t[k] = c->v[(rt + k) & 31];
			if (rep) {
				u64 v = ld(va, scale);
				for (unsigned b = 8u << scale; b < 64; b *= 2)
					v |= v << b;
				t[k].d[0] = v;
				t[k].d[1] = q ? v : 0;
			} else if (load) {
				memcpy(&t[k].b[idx << scale], (const void *)UA(va), 1u << scale);
			} else {
				memcpy((void *)UA(va), &t[k].b[idx << scale], 1u << scale);
			}
		}
		if (load)
			for (unsigned k = 0; k < sel; k++)
				c->v[(rt + k) & 31] = t[k];
		total = sel << scale;
	}
	if (post)
		wsp_(c, rn, base + (rm == 31 ? total : c->x[rm]));
	return A64_OK;
}

static enum a64_stop ldst(struct a64_cpu *c, u32 i)
{
	switch (BITS(i, 29, 27)) {
	case 1:
		if (!BIT(i, 26))
			return BIT(i, 24) ? A64_UNDEF : ldst_excl(c, i);
		return BIT(i, 31) ? A64_UNDEF : ldst_struct(c, i);
	case 3: {
		unsigned opc = BITS(i, 31, 30), rt = BITS(i, 4, 0);
		if (BIT(i, 24)) { /* LDAPUR、STLUR */
			unsigned o = BITS(i, 23, 22);
			if (BIT(i, 26) || BIT(i, 21) || BITS(i, 11, 10) || (o >= 2 && opc == 3) || (o == 3 && opc == 2))
				return A64_UNDEF;
			u64 va = rsp_(c, BITS(i, 9, 5)) + (u64)sext(BITS(i, 20, 12), 9);
			if (o == 0) {
				st_rel(va, opc, rx(c, rt));
				return A64_OK;
			}
			return ldst_one(c, i, va, 0, 0);
		}
		u64 va = c->pc + (u64)sext((u64)BITS(i, 23, 5) << 2, 21); /* 番地からの読み (リテラル) */
		if (BIT(i, 26)) {
			if (opc == 3)
				return A64_UNDEF;
			vld(va, opc + 2, &c->v[rt]);
		} else if (opc != 3) { /* 3 は PRFM */
			u64 v = ld(va, opc == 1 ? 3 : 2);
			wx(c, rt, opc == 2 ? (u64)(i64)(i32)v : v);
		}
		return A64_OK;
	}
	case 5:
		return ldst_pair(c, i);
	case 7:
		return ldst_reg(c, i);
	}
	return A64_UNDEF;
}

enum a64_stop a64_step(struct a64_cpu *c)
{
	if (c->pc & 3)
		return A64_ALIGN;
	u32 i = *(const volatile u32 *)(uintptr_t)c->pc;
	u64 next = c->pc + 4;
	enum a64_stop r;
	c->insn = i;
	switch (BITS(i, 28, 25)) {
	case 8: case 9:
		r = dp_imm(c, i);
		break;
	case 10: case 11:
		r = branch(c, i, &next);
		break;
	case 4: case 6: case 12: case 14:
		r = ldst(c, i);
		break;
	case 5: case 13:
		r = dp_reg(c, i);
		break;
	case 7: case 15:
		r = a64_simd(c, i);
		break;
	default:
		r = A64_UNDEF;
	}
	if (r == A64_OK || r == A64_SVC)
		c->pc = next;
	return r;
}

enum a64_stop a64_run(struct a64_cpu *c, u64 max)
{
	for (u64 n = 0; !max || n < max; n++) {
		/* 前の命令の答えを、次の命令がメモリを触る前に必ず cpu に書く (フォルトの時に cpu を読むものがいる。a64run.c) */
		__asm__ volatile("" : : : "memory");
		enum a64_stop r = a64_step(c);
		if (r != A64_OK)
			return r;
	}
	return A64_LIMIT;
}
