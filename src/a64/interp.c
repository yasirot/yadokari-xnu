/*
 * SPDX-License-Identifier: MIT
 *
 * arm64 のインタプリタ: 整数、分岐、メモリ、システムの命令 (a64.h)。動作の基準で、速さは狙わない (LD2 〜 LD4 と CRC32 だけは、下の「速い道」)。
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

/* --- 速い道 --- */
#if !defined(A64_KERNEL) && !defined(A64_SLOW)
/*
 * 速い道 (simd.c の同じ名前の節と同じ約束)。カーネルに取り込む時 (A64_KERNEL) は XMM を使えないので、無い。
 * FI_VEC: LD2 〜 LD4、ST2 〜 ST4 と、レーンの形。FI_CLMUL: CRC32
 */
#define A64_FAST 1
#include <cpuid.h>
#include <immintrin.h>
enum { FI_READY = 1, FI_CLMUL = 2, FI_VEC = 4 };
static unsigned i_feat;
#ifdef A64_FAST_TEST
extern unsigned a64_fast_mask_i;
unsigned a64_fast_mask_i = ~0u;
extern unsigned long long a64_fast_hits; /* simd.c */
#define FAST_HIT() ((void)a64_fast_hits++)
#else
#define a64_fast_mask_i ~0u
#define FAST_HIT() ((void)0)
#endif
/*
 * 並べ替えの表 (pshufb)。[0] は組の形をほどく (LD)、[1] は編む (ST)。
 * tz2、tz4: [sz] 16 バイトの中だけで、2 つか 4 つの組の同じ番のものを寄せる
 * tz3: [q][sz][出す 16 バイト][もとの 16 バイト] 3 つの OR で 1 つを作る
 */
static _Alignas(16) u8 tz2[2][4][16], tz4[2][4][16], tz3[2][2][4][3][3][16];
static __attribute__((noinline, cold)) unsigned i_init(void)
{
	unsigned a, b, cx, d, f = FI_READY, lo, hi;
	__cpuid(1, a, b, cx, d);
	if ((cx & (bit_PCLMUL | bit_SSE4_1)) == (bit_PCLMUL | bit_SSE4_1))
		f |= FI_CLMUL;
	if ((cx & (bit_OSXSAVE | bit_AVX)) == (bit_OSXSAVE | bit_AVX) && __get_cpuid_max(0, NULL) >= 7) {
		__asm__("xgetbv" : "=a"(lo), "=d"(hi) : "c"(0));
		__cpuid_count(7, 0, a, b, cx, d);
		f |= (lo & 6) == 6 && b & bit_AVX2 ? FI_VEC : 0;
	}
	for (unsigned sz = 0; sz < 4; sz++) {
		const unsigned n = 16u >> sz;
		for (unsigned e = 0; e < n; e++)
			for (unsigned y = 0; y < 1u << sz; y++) {
				unsigned from = (e << sz) + y, to = ((e / 2 + (e & 1) * (n / 2)) << sz) + y;
				tz2[0][sz][to] = (u8)from;
				tz2[1][sz][from] = (u8)to;
				to = sz == 3 ? from : ((e / 4 + (e & 3) * (n / 4)) << sz) + y;
				tz4[0][sz][to] = (u8)from;
				tz4[1][sz][from] = (u8)to;
			}
	}
	u8 t3[2][2][4][3][3][16]; /* 作ってから写す: 先に作り終えたスレッドが、もう使っているかもしれない (同じ値を書くのは構わない) */
	memset(t3, 0x80, sizeof t3);
	for (unsigned q = 0; q < 2; q++)
		for (unsigned sz = 0; sz < 4; sz++)
			for (unsigned m = 0; m < (q ? 48u : 24u); m++) { /* m: メモリの中の位置。r 番のレジスタの o バイト目に当たる */
				const unsigned e = m >> sz, r = e % 3, o = ((e / 3) << sz) + (m & ((1u << sz) - 1));
				t3[0][q][sz][r][m >> 4][o & 15] = (u8)(m & 15);
				t3[1][q][sz][m >> 4][r][m & 15] = (u8)(o & 15);
			}
	memcpy(tz3, t3, sizeof tz3);
	__atomic_store_n(&i_feat, f, __ATOMIC_RELEASE);
	return f;
}
static inline unsigned i_have(void)
{
	unsigned f = __atomic_load_n(&i_feat, __ATOMIC_ACQUIRE);
	return (__builtin_expect(!f, 0) ? i_init() : f) & a64_fast_mask_i;
}
/*
 * CRC32 (ビットを逆に並べた形)。64 ビットの n を多項式で割った余りを、繰り上がりの無い掛け算 2 回で: inv は、多項式 (33 ビット) の 2^64 での逆数。
 * 短い形は、n を上に寄せて 64 ビットの 1 回にする (上に付く 0 は答えを変えない)
 */
static __attribute__((target("pclmul,sse4.1"), noinline)) u32 crc32_clmul(u32 crc, u64 v, unsigned bytes, int castagnoli)
{
	static const _Alignas(16) u64 k[2][2] = {{0xb4e5b025f7011641ull, 0x1db710641ull}, {0x4869ec38dea713f1ull, 0x105ec76f1ull}};
	const unsigned sh = 64 - 8 * bytes;
	const __m128i kk = _mm_load_si128((const __m128i *)k[castagnoli]);
	__m128i n = _mm_cvtsi64_si128((i64)((crc ^ v) << sh));
	n = _mm_clmulepi64_si128(_mm_clmulepi64_si128(n, kk, 0x00), kk, 0x10);
	const u32 r = (u32)_mm_extract_epi32(n, 2);
	return bytes < 4 ? r ^ crc >> (8 * bytes) : r;
}

/*
 * LD2 〜 LD4、ST2 〜 ST4 と、レーンの形、LD1R 〜 LD4R。できたら 1 (できなければ何も変えずに 0)。
 * メモリは番地の順に、手引きの範囲だけを触る (volatile なので並べ替わらない): 落ちる時は、最初に触れない所の番地で落ちる。読み終えてから
 * レジスタを書くのは、上の ldst_struct と同じ。書く時に途中で落ちると、書けた所までの数は ldst_struct と違うことがある (やり直せば同じ)
 */
#pragma GCC push_options
#pragma GCC target("avx2")
typedef const volatile __m128i_u *vin;
typedef volatile __m128i_u *vout;
#define TZ(t) _mm_load_si128((const __m128i *)(t))
#define SHUF(v, t) _mm_shuffle_epi8((v), TZ(t))
#define SAVED() __asm__ volatile("" : : : "memory") /* ここより前の読みが済んでから、レジスタを書く */
static inline __attribute__((always_inline)) void vput(struct a64_cpu *c, unsigned n, __m128i v)
{
	_mm_store_si128((__m128i *)&c->v[n & 31], v);
}
static inline __attribute__((always_inline)) __m128i vget(const struct a64_cpu *c, unsigned n)
{
	return _mm_load_si128((const __m128i *)&c->v[n & 31]);
}
static inline __attribute__((always_inline)) __m128i vin8(u64 p)
{
	return _mm_cvtsi64_si128((i64)*(const volatile u64 *)p);
}
static inline __attribute__((always_inline)) void vout8(u64 p, __m128i v)
{
	*(volatile u64 *)p = (u64)_mm_cvtsi128_si64(v);
}
static __attribute__((noinline)) void ld2_fast(struct a64_cpu *c, u64 p, unsigned rt, unsigned sz, unsigned q)
{
	__m128i a = SHUF(*(vin)p, tz2[0][sz]);
	if (!q) {
		SAVED();
		vput(c, rt, _mm_move_epi64(a));
		vput(c, rt + 1, _mm_unpackhi_epi64(a, _mm_setzero_si128()));
		return;
	}
	__m128i b = SHUF(*(vin)(p + 16), tz2[0][sz]);
	SAVED();
	vput(c, rt, _mm_unpacklo_epi64(a, b));
	vput(c, rt + 1, _mm_unpackhi_epi64(a, b));
}
static __attribute__((noinline)) void st2_fast(const struct a64_cpu *c, u64 p, unsigned rt, unsigned sz, unsigned q)
{
	__m128i a = vget(c, rt), b = vget(c, rt + 1);
	*(vout)p = SHUF(_mm_unpacklo_epi64(a, b), tz2[1][sz]);
	if (q)
		*(vout)(p + 16) = SHUF(_mm_unpackhi_epi64(a, b), tz2[1][sz]);
}
static __attribute__((noinline)) void ld3_fast(struct a64_cpu *c, u64 p, unsigned rt, unsigned sz, unsigned q)
{
	const u8(*t)[3][16] = (const u8(*)[3][16])tz3[0][q][sz];
	__m128i a = *(vin)p, b = q ? *(vin)(p + 16) : vin8(p + 16), d = q ? *(vin)(p + 32) : b;
	__m128i r0 = _mm_or_si128(_mm_or_si128(SHUF(a, t[0][0]), SHUF(b, t[0][1])), SHUF(d, t[0][2]));
	__m128i r1 = _mm_or_si128(_mm_or_si128(SHUF(a, t[1][0]), SHUF(b, t[1][1])), SHUF(d, t[1][2]));
	__m128i r2 = _mm_or_si128(_mm_or_si128(SHUF(a, t[2][0]), SHUF(b, t[2][1])), SHUF(d, t[2][2]));
	SAVED();
	vput(c, rt, r0);
	vput(c, rt + 1, r1);
	vput(c, rt + 2, r2);
}
static __attribute__((noinline)) void st3_fast(const struct a64_cpu *c, u64 p, unsigned rt, unsigned sz, unsigned q)
{
	const u8(*t)[3][16] = (const u8(*)[3][16])tz3[1][q][sz];
	__m128i a = vget(c, rt), b = vget(c, rt + 1), d = vget(c, rt + 2);
	*(vout)p = _mm_or_si128(_mm_or_si128(SHUF(a, t[0][0]), SHUF(b, t[0][1])), SHUF(d, t[0][2]));
	__m128i m = _mm_or_si128(_mm_or_si128(SHUF(a, t[1][0]), SHUF(b, t[1][1])), SHUF(d, t[1][2]));
	if (!q) {
		vout8(p + 16, m);
		return;
	}
	*(vout)(p + 16) = m;
	*(vout)(p + 32) = _mm_or_si128(_mm_or_si128(SHUF(a, t[2][0]), SHUF(b, t[2][1])), SHUF(d, t[2][2]));
}
static __attribute__((noinline)) void ld4_fast(struct a64_cpu *c, u64 p, unsigned rt, unsigned sz, unsigned q)
{
	__m128i a = SHUF(*(vin)p, tz4[0][sz]), b = SHUF(*(vin)(p + 16), tz4[0][sz]), r[4];
	if (!q) { /* a と b は、4 バイトずつ 4 つのレジスタの分 */
		__m128i l = _mm_unpacklo_epi32(a, b), h = _mm_unpackhi_epi32(a, b), z = _mm_setzero_si128();
		r[0] = _mm_move_epi64(l);
		r[1] = _mm_unpackhi_epi64(l, z);
		r[2] = _mm_move_epi64(h);
		r[3] = _mm_unpackhi_epi64(h, z);
	} else {
		__m128i d = SHUF(*(vin)(p + 32), tz4[0][sz]), e = SHUF(*(vin)(p + 48), tz4[0][sz]);
		if (sz == 3) {
			r[0] = _mm_unpacklo_epi64(a, d);
			r[1] = _mm_unpackhi_epi64(a, d);
			r[2] = _mm_unpacklo_epi64(b, e);
			r[3] = _mm_unpackhi_epi64(b, e);
		} else {
			__m128i t0 = _mm_unpacklo_epi32(a, b), t1 = _mm_unpackhi_epi32(a, b), t2 = _mm_unpacklo_epi32(d, e), t3 = _mm_unpackhi_epi32(d, e);
			r[0] = _mm_unpacklo_epi64(t0, t2);
			r[1] = _mm_unpackhi_epi64(t0, t2);
			r[2] = _mm_unpacklo_epi64(t1, t3);
			r[3] = _mm_unpackhi_epi64(t1, t3);
		}
	}
	SAVED();
	for (unsigned k = 0; k < 4; k++)
		vput(c, rt + k, r[k]);
}
static __attribute__((noinline)) void st4_fast(const struct a64_cpu *c, u64 p, unsigned rt, unsigned sz, unsigned q)
{
	__m128i a = vget(c, rt), b = vget(c, rt + 1), d = vget(c, rt + 2), e = vget(c, rt + 3);
	if (sz == 3) {
		*(vout)p = _mm_unpacklo_epi64(a, b);
		*(vout)(p + 16) = _mm_unpacklo_epi64(d, e);
		*(vout)(p + 32) = _mm_unpackhi_epi64(a, b);
		*(vout)(p + 48) = _mm_unpackhi_epi64(d, e);
		return;
	}
	__m128i t0 = _mm_unpacklo_epi32(a, b), t1 = _mm_unpacklo_epi32(d, e);
	*(vout)p = SHUF(_mm_unpacklo_epi64(t0, t1), tz4[1][sz]);
	*(vout)(p + 16) = SHUF(_mm_unpackhi_epi64(t0, t1), tz4[1][sz]);
	if (!q)
		return;
	t0 = _mm_unpackhi_epi32(a, b);
	t1 = _mm_unpackhi_epi32(d, e);
	*(vout)(p + 32) = SHUF(_mm_unpacklo_epi64(t0, t1), tz4[1][sz]);
	*(vout)(p + 48) = SHUF(_mm_unpackhi_epi64(t0, t1), tz4[1][sz]);
}
/* 要素を全部のレーンに */
static inline __attribute__((always_inline)) __m128i vdup(u64 v, unsigned sz)
{
	__m128i x = _mm_cvtsi64_si128((i64)v);
	return sz == 0 ? _mm_broadcastb_epi8(x) : sz == 1 ? _mm_broadcastw_epi16(x) : sz == 2 ? _mm_broadcastd_epi32(x) : _mm_broadcastq_epi64(x);
}
static inline __attribute__((always_inline)) void st_wback(struct a64_cpu *c, u32 i, unsigned total)
{
	const unsigned rn = BITS(i, 9, 5), rm = BITS(i, 20, 16);
	if (BIT(i, 23))
		wsp_(c, rn, rsp_(c, rn) + (rm == 31 ? total : c->x[rm]));
}
/* まとめての形 (LD1 と ST1 は JIT が変換する) */
static __attribute__((noinline)) int ldn_fast(struct a64_cpu *c, u32 i)
{
	const unsigned q = BIT(i, 30), rt = BITS(i, 4, 0), sz = BITS(i, 11, 10), op = BITS(i, 15, 12);
	const u64 p = UA(rsp_(c, BITS(i, 9, 5)));
	if (op > 8 || op & 3 || BIT(i, 21) || (!BIT(i, 23) && BITS(i, 20, 16)) || (sz == 3 && !q))
		return 0;
	if (BIT(i, 22))
		(op == 8 ? ld2_fast : op == 4 ? ld3_fast : ld4_fast)(c, p, rt, sz, q);
	else
		(op == 8 ? st2_fast : op == 4 ? st3_fast : st4_fast)(c, p, rt, sz, q);
	st_wback(c, i, (4 - op / 4) * (q ? 16 : 8));
	return 1;
}
/* レーンの形と LDnR */
static __attribute__((noinline)) int ldlane_fast(struct a64_cpu *c, u32 i)
{
	/* 入れる所だけ 1 の印。16 バイトで書く (1 要素だけを書くと、JIT がすぐ 16 バイトで読む所で待つ) */
	static const u8 win[4][32] = {{[16] = 255}, {[16] = 255, 255}, {[16] = 255, 255, 255, 255}, {[16] = 255, 255, 255, 255, 255, 255, 255, 255}};
	const unsigned q = BIT(i, 30), load = BIT(i, 22), rt = BITS(i, 4, 0), sz = BITS(i, 11, 10), op = BITS(i, 15, 13), s = BIT(i, 12);
	const unsigned sel = ((op & 1) << 1 | BIT(i, 21)) + 1;
	const u64 p = UA(rsp_(c, BITS(i, 9, 5)));
	unsigned scale = op >> 1, idx = q << 3 | s << 2 | sz;
	u64 v[4];
	if (!BIT(i, 23) && BITS(i, 20, 16))
		return 0;
	if (scale == 3) {
		if (!load || s)
			return 0;
		for (unsigned k = 0; k < sel; k++)
			v[k] = ld(p + (k << sz), sz);
		SAVED();
		for (unsigned k = 0; k < sel; k++) {
			__m128i x = vdup(v[k], sz);
			vput(c, rt + k, q ? x : _mm_move_epi64(x));
		}
		st_wback(c, i, sel << sz);
		return 1;
	}
	if (scale == 1 ? sz & 1 : scale == 2 && (sz & 2 || (sz & 1 && s)))
		return 0;
	scale += scale == 2 && sz;
	idx >>= scale;
	if (load) {
		__m128i m = _mm_loadu_si128((const __m128i *)(win[scale] + 16 - (idx << scale)));
		for (unsigned k = 0; k < sel; k++)
			v[k] = ld(p + (k << scale), scale);
		SAVED();
		for (unsigned k = 0; k < sel; k++)
			vput(c, rt + k, _mm_blendv_epi8(vget(c, rt + k), vdup(v[k], scale), m));
	} else {
		for (unsigned k = 0; k < sel; k++) {
			const union a64_v *r = &c->v[(rt + k) & 31];
			st(p + (k << scale), scale, scale == 0 ? r->b[idx] : scale == 1 ? r->h[idx] : scale == 2 ? r->s[idx] : r->d[idx]);
		}
	}
	st_wback(c, i, sel << scale);
	return 1;
}
#pragma GCC pop_options

/* 速い道に当たらない命令 (下の a64_step から) */
static __attribute__((noinline)) enum a64_stop step_rest(struct a64_cpu *c)
#else
enum a64_stop a64_step(struct a64_cpu *c)
#endif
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

#ifdef A64_FAST
/* JIT が渡してくる命令の多く (NEON、LD2 〜 LD4、CRC32) を先に見分ける */
enum a64_stop a64_step(struct a64_cpu *c)
{
	const u64 pc = c->pc;
	if (pc & 3)
		return A64_ALIGN;
	const u32 i = *(const volatile u32 *)(uintptr_t)pc;
	if ((i & 0x0e000000) == 0x0e000000) {
		c->insn = i;
		enum a64_stop r = a64_simd(c, i);
		if (r == A64_OK)
			c->pc = pc + 4;
		return r;
	}
	if ((i & 0xbe000000) == 0x0c000000 && i_have() & FI_VEC) {
		c->insn = i;
		if (BIT(i, 24) ? ldlane_fast(c, i) : ldn_fast(c, i)) {
			FAST_HIT();
			c->pc = pc + 4;
			return A64_OK;
		}
	} else if ((i & 0x7fe0e000) == 0x1ac04000 && BIT(i, 31) == (BITS(i, 11, 10) == 3) && i_have() & FI_CLMUL) {
		FAST_HIT();
		c->insn = i;
		wx(c, BITS(i, 4, 0), crc32_clmul((u32)rx(c, BITS(i, 9, 5)), rx(c, BITS(i, 20, 16)), 1u << BITS(i, 11, 10), BIT(i, 12)));
		c->pc = pc + 4;
		return A64_OK;
	}
	return step_rest(c);
}
#endif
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
