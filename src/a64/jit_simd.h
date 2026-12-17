/*
 * SPDX-License-Identifier: MIT
 *
 * JIT (jit.c) の一部: 浮動小数点と NEON。0 を返した命令はインタプリタ (simd.c) に渡す。
 * - どの命令も、書き先を変えるのは計算が終わってから。結果に NaN があれば、まだ何も変えていない所からインタプリタでやり直す
 *   (NaN の選び方と既定の NaN の符号が x86 と違うため)
 * - 丸めと FZ は MXCSR に入っている (jit.c の mx_of)。FPSR の IOC と DZC は MXCSR の印から作る。飽和の QC は、その場で cpu.fpsr に書く (v_qc)
 */
#pragma once

enum { P_RBIT = 0, P_UZPB = 16, P_UZPH = 48, P_TBL = 80, P_16 = 96, P_REV64B = 112, P_REV64H = 128, P_REV32B = 144, P_REV32H = 160, P_REV16B = 176, P_POP = 192, P_0F = 208, P_SIGN64 = 224,
	P_EVENB = 240, P_ABSS = 256, P_ABSD = 272, P_SIGNS = 288, P_ONES8 = 304 };
static const u8 pool_data[320] = {
	[P_RBIT] = 1, 2, 4, 8, 16, 32, 64, 128, 1, 2, 4, 8, 16, 32, 64, 128,
	[P_UZPB] = 0, 2, 4, 6, 8, 10, 12, 14, 0, 2, 4, 6, 8, 10, 12, 14, 1, 3, 5, 7, 9, 11, 13, 15, 1, 3, 5, 7, 9, 11, 13, 15,
	[P_UZPH] = 0, 1, 4, 5, 8, 9, 12, 13, 0, 1, 4, 5, 8, 9, 12, 13, 2, 3, 6, 7, 10, 11, 14, 15, 2, 3, 6, 7, 10, 11, 14, 15,
	[P_TBL] = 0x70, 0x70, 0x70, 0x70, 0x70, 0x70, 0x70, 0x70, 0x70, 0x70, 0x70, 0x70, 0x70, 0x70, 0x70, 0x70,
	[P_16] = 16, 16, 16, 16, 16, 16, 16, 16, 16, 16, 16, 16, 16, 16, 16, 16,
	[P_REV64B] = 7, 6, 5, 4, 3, 2, 1, 0, 15, 14, 13, 12, 11, 10, 9, 8,
	[P_REV64H] = 6, 7, 4, 5, 2, 3, 0, 1, 14, 15, 12, 13, 10, 11, 8, 9,
	[P_REV32B] = 3, 2, 1, 0, 7, 6, 5, 4, 11, 10, 9, 8, 15, 14, 13, 12,
	[P_REV32H] = 2, 3, 0, 1, 6, 7, 4, 5, 10, 11, 8, 9, 14, 15, 12, 13,
	[P_REV16B] = 1, 0, 3, 2, 5, 4, 7, 6, 9, 8, 11, 10, 13, 12, 15, 14,
	[P_POP] = 0, 1, 1, 2, 1, 2, 2, 3, 1, 2, 2, 3, 2, 3, 3, 4,
	[P_0F] = 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15,
	[P_SIGN64] = 0, 0, 0, 0, 0, 0, 0, 0x80, 0, 0, 0, 0, 0, 0, 0, 0x80,
	[P_EVENB] = 255, 0, 255, 0, 255, 0, 255, 0, 255, 0, 255, 0, 255, 0, 255, 0,
	[P_ABSS] = 255, 255, 255, 0x7f, 255, 255, 255, 0x7f, 255, 255, 255, 0x7f, 255, 255, 255, 0x7f,
	[P_ABSD] = 255, 255, 255, 255, 255, 255, 255, 0x7f, 255, 255, 255, 255, 255, 255, 255, 0x7f,
	[P_SIGNS] = 0, 0, 0, 0x80, 0, 0, 0, 0x80, 0, 0, 0, 0x80, 0, 0, 0, 0x80,
	[P_ONES8] = 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
};
#define POOL(p) Mem(B_POOL, (p))

/* 作業用 */
enum { T0 = 12, T1, T2, T3 };

static struct opd V(unsigned n)
{
	return vmap[n] >= 0 ? R(vmap[n]) : Mem(RBP, OFF_V(n));
}
static int vreg(struct tr *t, unsigned n, int scratch)
{
	if (vmap[n] >= 0)
		return vmap[n];
	v_op(&t->a, 0, 0, 0x0110, scratch, 0, V(n), 0);
	return scratch;
}
static void v_put(struct tr *t, unsigned n, int x)
{
	if (vmap[n] < 0)
		v_op(&t->a, 0, 0, 0x0111, x, 0, V(n), 0);
	else if (vmap[n] != x)
		v_op(&t->a, 0, 0, 0x0128, vmap[n], 0, R(x), 0);
}
/* d = s1 op s2 */
static inline void v3(struct tr *t, u32 op, int d, int s1, struct opd s2)
{
	v_op(&t->a, 0, 0, op, d, s1, s2, 0);
}
static inline void v3i(struct tr *t, u32 op, int d, int s1, struct opd s2, unsigned imm)
{
	v_op(&t->a, 0, 0, op, d, s1, s2, 1);
	e8(&t->a, imm);
}
#define VPXOR 0x6601ef
#define VPOR 0x6601eb
#define VPAND 0x6601db
#define VPANDN 0x6601df
#define VPSHUFB 0x660200
#define VPSHUFD 0x660170
#define VPUNPCKLQDQ 0x66016c
#define VPUNPCKHQDQ 0x66016d
#define VMOVQ 0xf3017e
static inline void v_zero(struct tr *t, int x)
{
	v3(t, VPXOR, x, x, R(x));
}
static inline void v_not(struct tr *t, int d, int s)
{
	v3(t, 0x660174, T3, T3, R(T3)); /* 全部 1 */
	v3(t, VPXOR, d, s, R(T3));
}
/* 結果を書く。q が 0 なら上の 64 ビットを 0 に */
static void v_fin(struct tr *t, unsigned rd, int x, int q)
{
	if (q) {
		v_put(t, rd, x);
		return;
	}
	int d = vmap[rd] >= 0 ? vmap[rd] : T0;
	v3(t, VMOVQ, d, 0, R(x));
	v_put(t, rd, d);
}
/* スカラーの結果 (sz 2 か 3)。残りは 0 */
static void v_fins(struct tr *t, unsigned rd, int x, unsigned sz)
{
	if (sz == 3) {
		v_fin(t, rd, x, 0);
		return;
	}
	int d = vmap[rd] >= 0 ? vmap[rd] : T0;
	v3i(t, 0x660321, d, x, R(x), 0x0e);
	v_put(t, rd, d);
}
/* シフト (即値)。ext: 2 論理右、4 算術右、6 左、3 バイト右、7 バイト左 */
static void v_shi(struct tr *t, unsigned sz, int ext, int d, int s, unsigned n)
{
	v_op(&t->a, 0, 0, sz == 1 ? 0x660171 : sz == 2 ? 0x660172 : 0x660173, ext, d, R(s), 1);
	e8(&t->a, n);
}

static void v_load_to(struct tr *t, int x, struct opd m, unsigned sz)
{
	struct as *a = &t->a;
	switch (sz) {
	case 0:
	case 1:
		x_op(a, 0, sz ? 0x01b7 : 0x01b6, RCX, m, 0); /* rax は番地で、後で書き戻しに使う */
		v_op(a, 0, 0, 0x66016e, x, 0, R(RCX), 0);
		break;
	case 2: v_op(a, 0, 0, 0xf30110, x, 0, m, 0); break;
	case 3: v_op(a, 0, 0, 0xf20110, x, 0, m, 0); break;
	default: v_op(a, 0, 0, 0x0110, x, 0, m, 0); break;
	}
}
static void v_load(struct tr *t, unsigned rt, struct opd m, unsigned sz)
{
	int x = vmap[rt] >= 0 ? vmap[rt] : T0;
	v_load_to(t, x, m, sz);
	v_put(t, rt, x);
}
/* scratch: 置き場所が cpu の中の時に使う整数のレジスタ */
static void v_store_s(struct tr *t, unsigned rt, struct opd m, unsigned sz, int scratch)
{
	struct as *a = &t->a;
	if (vmap[rt] < 0 && sz < 4) {
		x_op(a, W1, 0x8b, scratch, V(rt), 0);
		static const u32 op[4] = {0x88, 0x660089, 0x89, 0x89};
		x_op(a, sz == 3 ? W1 : sz == 0 ? B8R : 0, op[sz], scratch, m, 0);
		return;
	}
	int x = vreg(t, rt, T0);
	switch (sz) {
	case 0: v_op(a, 0, 0, 0x660314, x, 0, m, 1); e8(a, 0); break;
	case 1: v_op(a, 0, 0, 0x660315, x, 0, m, 1); e8(a, 0); break;
	case 2: v_op(a, 0, 0, 0xf30111, x, 0, m, 0); break;
	case 3: v_op(a, 0, 0, 0xf20111, x, 0, m, 0); break;
	default: v_op(a, 0, 0, 0x0111, x, 0, m, 0); break;
	}
}
static void v_store(struct tr *t, unsigned rt, struct opd m, unsigned sz)
{
	v_store_s(t, rt, m, sz, RCX);
}

/* --- LD1 / ST1 --- */
static int ldst_struct(struct tr *t, u32 i)
{
	unsigned q = BIT(i, 30), load = BIT(i, 22), rm = BITS(i, 20, 16), rn = BITS(i, 9, 5), rt = BITS(i, 4, 0), sz = BITS(i, 11, 10);
	int post = (int)BIT(i, 23);
	unsigned total;
	if (!post && rm)
		return 0;
	if (!BIT(i, 24)) {
		unsigned regs;
		if (BIT(i, 21))
			return 0;
		switch (BITS(i, 15, 12)) {
		case 2: regs = 4; break;
		case 6: regs = 3; break;
		case 7: regs = 1; break;
		case 10: regs = 2; break;
		default: return 0;
		}
		int b = greg(t, rn == 31 ? SP : rn, W1, RAX);
		t->mk = t->fl;
		for (unsigned k = 0; k < regs; k++) {
			struct opd m = Mem(b, (i32)(k * (q ? 16 : 8)));
			if (load)
				v_load(t, (rt + k) & 31, m, q ? 4 : 3);
			else
				v_store(t, (rt + k) & 31, m, q ? 4 : 3);
		}
		total = regs * (q ? 16 : 8);
	} else {
		unsigned op = BITS(i, 15, 13), s = BIT(i, 12), scale = op >> 1, idx;
		if ((op & 1) || BIT(i, 21))
			return 0;
		int rep = scale == 3;
		if (rep) {
			if (!load || s)
				return 0;
			scale = sz;
			idx = 0;
		} else if (scale == 0) {
			idx = q << 3 | s << 2 | sz;
		} else if (scale == 1) {
			if (sz & 1)
				return 0;
			idx = q << 2 | s << 1 | sz >> 1;
		} else {
			if ((sz & 2) || ((sz & 1) && s))
				return 0;
			if (sz & 1)
				idx = q, scale = 3;
			else
				idx = q << 1 | s;
		}
		int b = greg(t, rn == 31 ? SP : rn, W1, RAX);
		struct opd m = Mem(b, 0);
		t->mk = t->fl;
		if (rep) {
			static const u32 bc[4] = {0x660278, 0x660279, 0x660258, 0x660259};
			v3(t, bc[scale], T0, 0, m);
			v_fin(t, rt, T0, (int)q);
		} else if (load) {
			static const u32 in[4] = {0x660320, 0x6601c4, 0x660322, 0x660322};
			int x = vreg(t, rt, T0);
			v_op(&t->a, scale == 3, 0, in[scale], T0, x, m, 1);
			e8(&t->a, idx);
			v_put(t, rt, T0);
		} else {
			static const u32 ex[4] = {0x660314, 0x660315, 0x660316, 0x660316};
			int x = vreg(t, rt, T0);
			v_op(&t->a, scale == 3, 0, ex[scale], x, 0, m, 1);
			e8(&t->a, idx);
		}
		total = 1u << scale;
	}
	if (post) {
		unsigned n = rn == 31 ? SP : rn;
		int b = greg(t, n, W1, RAX), d = dreg(n, RAX);
		if (rm == 31)
			x_lea(&t->a, W1, d, Mem(b, (i32)total));
		else
			x_lea(&t->a, W1, d, (struct opd){.reg = -1, .base = b, .idx = greg(t, rm, W1, RCX)});
		dput(t, n, W1, d);
	}
	return 1;
}

/* --- スカラーの浮動小数点 --- */
/* x に NaN があればインタプリタへ (EFLAGS を壊した後に呼ぶ) */
static int nan_check_s(struct tr *t, int x, unsigned sz)
{
	int c = cold(t, COLD_INTERP);
	v_op(&t->a, 0, 0, sz == 3 ? 0x66012e : 0x012e, x, 0, R(x), 0);
	x_jcold(t, CC_P, c);
	return c;
}
static void fcmp_flags(struct tr *t, unsigned sz, unsigned rn, unsigned rm, int zero, int sig)
{
	/* 次に使う条件を見て、1 つの jcc で済む向きに比べる */
	int swap = 0;
	for (u32 j = t->k + 1; j < t->n; j++) {
		u32 i = t->code[j];
		if (t->cls[j] & 1) {
			unsigned cond = i >> 24 == 0x54 ? BITS(i, 3, 0) : BITS(i, 15, 12);
			swap = cond == 2 || cond == 3 || cond == 4 || cond == 5 || cond == 8 || cond == 9;
			break;
		}
		if (t->cls[j] & 2)
			break;
	}
	u32 op = (sz == 3 ? 0x660000 : 0) | (sig ? 0x012f : 0x012e);
	if (zero)
		v_zero(t, T1);
	struct opd a = V(rn), b = zero ? R(T1) : V(rm);
	if (swap) {
		int x = zero ? T1 : vreg(t, rm, T1);
		v_op(&t->a, 0, 0, op, x, 0, a, 0);
	} else {
		int x = vreg(t, rn, T0);
		v_op(&t->a, 0, 0, op, x, 0, b, 0);
	}
	fl_set(t, swap ? F_FPB : F_FPA);
}
static int fp_scalar(struct tr *t, u32 i)
{
	struct as *a = &t->a;
	static const unsigned char szof[4] = {2, 3, 0, 1};
	unsigned rd = BITS(i, 4, 0), rn = BITS(i, 9, 5), rm = BITS(i, 20, 16), type = BITS(i, 23, 22), sz = szof[type];
	int sf = (int)BIT(i, 31), d = sz == 3;
	u32 pp = d ? 0xf20000 : 0xf30000;
	if (BIT(i, 24)) { /* FMADD の仲間 */
		if (sf || sz < 2)
			return 0;
		static const u32 op[4] = {0x6602b9, 0x6602bd, 0x6602bf, 0x6602bb}; /* vfmadd231、vfnmadd231、vfnmsub231、vfmsub231 */
		clob(t);
		int x = vreg(t, rn, T1);
		v_op(a, 0, 0, 0x0110, T0, 0, V(BITS(i, 14, 10)), 0);
		v_op(a, d, 0, op[BIT(i, 21) << 1 | BIT(i, 15)], T0, x, V(rm), 0);
		int c = nan_check_s(t, T0, sz);
		v_fins(t, rd, T0, sz);
		cold_back(t, c);
		return 1;
	}
	if (!BIT(i, 21)) { /* 固定小数点: SCVTF、UCVTF だけ。変換してから 2^-fbits を掛ける (掛け算では丸まらない) */
		unsigned op = BITS(i, 18, 16), fb = 64 - BITS(i, 15, 10);
		if (BITS(i, 20, 19) || (op != 2 && op != 3) || sz < 2 || (!sf && fb > 32))
			return 0;
		clob(t);
		int g = greg(t, rn, sf ? W1 : 0, RAX), c = -1;
		if (op == 3 && sf) {
			x_test(a, W1, g, g);
			c = cold(t, COLD_INTERP);
			x_jcold(t, CC_S, c);
		} else if (op == 3) {
			x_op(a, 0, 0x8b, RAX, R(g), 0);
			g = RAX;
		}
		v_zero(t, T0);
		v_op(a, sf || op == 3, 0, pp | 0x012a, T0, T0, R(g), 0);
		x_movi(a, RCX, d ? (u64)(1023 - fb) << 52 : (u64)(127 - fb) << 23);
		v_op(a, 1, 0, 0x66016e, T1, 0, R(RCX), 0);
		v_op(a, 0, 0, pp | 0x0159, T0, T0, R(T1), 0);
		v_put(t, rd, T0);
		if (c >= 0)
			cold_back(t, c);
		return 1;
	}
	if (BITS(i, 15, 10) == 0) {
		unsigned rmode = BITS(i, 20, 19), op = BITS(i, 18, 16);
		if (op >= 6) {
			if (type == 2 && sf && rmode == 1) {
				if (op == 6) {
					if (rd == 31)
						return 1;
					int g = dreg(rd, RAX);
					struct opd v = V(rn);
					if (v.reg < 0) {
						v.disp += 8;
						x_mov(a, W1, g, v);
					} else {
						v_op(a, 1, 0, 0x660316, v.reg, 0, R(g), 1);
						e8(a, 1);
					}
					dput(t, rd, W1, g);
				} else {
					int g = greg(t, rn, W1, RAX);
					struct opd v = V(rd);
					if (v.reg < 0) {
						v.disp += 8;
						x_store(a, W1, v, g);
					} else {
						v_op(a, 1, 0, 0x660322, v.reg, v.reg, R(g), 1);
						e8(a, 1);
					}
				}
				return 1;
			}
			if (op == 6 && rmode == 3 && type == 1 && !sf) { /* FJCVTZS: 2^32 で割った余り。Z は、int32 にちょうど入った時 (-0 は除く) */
				clob(t); /* フラグは全部書く (fl_class)。答えは jf に */
				int x = vreg(t, rn, T1), c = cold(t, COLD_INTERP);
				v_op(a, 1, 0, 0xf2012c, RAX, 0, R(x), 0);
				x_alui(a, W1, A_CMP, R(RAX), 1);
				x_jcold(t, CC_O, c); /* 2^63 以上、NaN */
				v_op(a, 0, 0, 0xf2012c, RDX, 0, R(x), 0); /* int32 の外なら IOC も立つ */
				v_zero(t, T0);
				v_op(a, 0, 0, 0xf2012a, T0, T0, R(RDX), 0);
				v_op(a, 1, 0, 0x66017e, T0, 0, R(RDX), 0);
				v_op(a, 1, 0, 0x66017e, x, 0, R(RCX), 0);
				x_alu(a, W1, A_CMP, RDX, R(RCX));
				x_movi(a, RDX, 0x100);
				x_movi(a, RCX, 0x4100);
				CMOV(a, 0, CC_E, RDX, R(RCX));
				x_store(a, 0, Mem(RBP, JO(jf)), RDX);
				x_op(a, 0, 0x8b, RAX, R(RAX), 0);
				dput(t, rd, W1, RAX);
				cold_back(t, c);
				return 1;
			}
			if (rmode || sz < 2 || (type == 0 && sf) || (type == 1 && !sf))
				return 0;
			if (op == 6) {
				if (rd == 31)
					return 1;
				int g = dreg(rd, RAX);
				struct opd v = V(rn);
				if (v.reg < 0)
					x_op(a, sf, 0x8b, g, v, 0);
				else
					v_op(a, sf, 0, 0x66017e, v.reg, 0, R(g), 0);
				dput(t, rd, W1, g);
			} else {
				int x = vmap[rd] >= 0 ? vmap[rd] : T0;
				v_op(a, sf, 0, 0x66016e, x, 0, gopd(t, rn, RAX), 0);
				v_put(t, rd, x);
			}
			return 1;
		}
		if (sz < 2)
			return 0;
		if (op == 2 || op == 3) { /* SCVTF、UCVTF */
			if (rmode)
				return 0;
			clob(t);
			v_zero(t, T0);
			int c = -1;
			if (op == 3 && !sf) {
				x_op(a, 0, 0x8b, RAX, gopd(t, rn, RAX), 0);
				v_op(a, 1, 0, pp | 0x012a, T0, T0, R(RAX), 0);
			} else if (op == 3) {
				int g = greg(t, rn, W1, RAX);
				x_test(a, W1, g, g);
				c = cold(t, COLD_INTERP);
				x_jcold(t, CC_S, c);
				v_op(a, 1, 0, pp | 0x012a, T0, T0, R(g), 0);
			} else {
				v_op(a, sf, 0, pp | 0x012a, T0, T0, gopd(t, rn, RAX), 0);
			}
			v_put(t, rd, T0); /* 上は 0 のまま */
			if (c >= 0)
				cold_back(t, c);
			return 1;
		}
		if (op > 1)
			return 0;
		/* FCVTZS、FCVTZU。N、P、M は先に丸める */
		clob(t);
		struct opd v = V(rn);
		if (rmode != 3) {
			static const u8 md[3] = {0, 2, 1};
			int x = vreg(t, rn, T0);
			v3i(t, d ? 0x66030b : 0x66030a, T0, x, R(x), 8 | md[rmode]);
			v = R(T0);
		}
		int c = -1;
		if (op == 0) {
			int x = v.reg >= 0 ? v.reg : vreg(t, rn, T0);
			v_op(a, sf, 0, pp | 0x012c, RAX, 0, R(x), 0);
			x_alui(a, sf, A_CMP, R(RAX), 1); /* いちばん小さい値 (範囲の外か NaN) なら OF */
			u8 *ok = x_jshort(a, CC_NO);
			/* 正なら最大、NaN なら 0、負ならそのまま。JavaScriptCore は数のあふれを、これで毎回確かめる (インタプリタへ渡すと 10 倍遅い) */
			v_zero(t, T1);
			v_op(a, 0, 0, d ? 0x66012e : 0x012e, x, 0, R(T1), 0);
			x_movi(a, RCX, sf ? ~0ull >> 1 : 0x7fffffff);
			CMOV(a, sf, CC_A, RAX, R(RCX));
			x_movi(a, RCX, 0);
			CMOV(a, sf, CC_P, RAX, R(RCX));
			x_here(a, ok);
		} else {
			c = cold(t, COLD_INTERP);
			v_op(a, 1, 0, pp | 0x012c, RAX, 0, v, 0);
			if (sf) {
				x_test(a, W1, RAX, RAX);
				x_jcold(t, CC_S, c);
			} else {
				x_op(a, 0, 0x8b, RCX, R(RAX), 0);
				x_alu(a, W1, A_CMP, RCX, R(RAX));
				x_jcold(t, CC_NE, c);
			}
		}
		dput(t, rd, W1, RAX);
		if (c >= 0)
			cold_back(t, c);
		return 1;
	}
	if (sf || sz < 2)
		return 0;
	if (BITS(i, 14, 10) == 0x10) {
		unsigned op = BITS(i, 20, 15);
		switch (op) {
		case 0: v_fins(t, rd, vreg(t, rn, T0), sz); return 1;
		case 1: v3(t, VPAND, T0, vreg(t, rn, T0), POOL(d ? P_ABSD : P_ABSS)); v_fins(t, rd, T0, sz); return 1;
		case 2: v3(t, VPXOR, T0, vreg(t, rn, T0), POOL(d ? P_SIGN64 : P_SIGNS)); v_fins(t, rd, T0, sz); return 1;
		case 3: case 4: case 5: {
			unsigned to = op == 3 ? sz : szof[op & 3];
			if (op != 3 && (to == sz || to < 2))
				return 0;
			clob(t);
			int x = vreg(t, rn, T0);
			v_op(a, 0, 0, pp | (op == 3 ? 0x0151 : 0x015a), T0, x, R(x), 0);
			int c = nan_check_s(t, T0, to);
			v_fins(t, rd, T0, to);
			cold_back(t, c);
			return 1;
		}
		case 8: case 9: case 10: case 11: case 14: case 15: {
			static const u8 md[4] = {0, 2, 1, 3}; /* N、P、M、Z */
			clob(t);
			int x = vreg(t, rn, T0);
			v3i(t, d ? 0x66030b : 0x66030a, T0, x, R(x), 8 | (op >= 14 ? 4 : md[op & 3]));
			int c = nan_check_s(t, T0, sz);
			v_fins(t, rd, T0, sz);
			cold_back(t, c);
			return 1;
		}
		}
		return 0;
	}
	if (BITS(i, 13, 10) == 8) {
		if (BITS(i, 15, 14) || BITS(i, 2, 0) || (BIT(i, 3) && rm))
			return 0;
		fcmp_flags(t, sz, rn, rm, (int)BIT(i, 3), (int)BIT(i, 4));
		return 1;
	}
	if (BITS(i, 12, 10) == 4) {
		if (rn)
			return 0;
		unsigned v = BITS(i, 20, 13);
		u64 s = v >> 7 & 1, b6 = v >> 6 & 1, lo = v & 0x3f;
		x_movi(a, RAX, d ? s << 63 | (u64)(b6 ? 0xff : 0x100) << 54 | lo << 48 : s << 31 | (u64)(b6 ? 0x1f : 0x20) << 25 | lo << 19);
		int x = vmap[rd] >= 0 ? vmap[rd] : T0;
		v_op(a, 1, 0, 0x66016e, x, 0, R(RAX), 0);
		v_put(t, rd, x);
		return 1;
	}
	switch (BITS(i, 11, 10)) {
	case 1: { /* FCCMP */
		unsigned cond = BITS(i, 15, 12), nz = BITS(i, 3, 0);
		u32 els = (nz >> 3 & 1) << 15 | (nz >> 2 & 1) << 14 | (~nz >> 1 & 1) << 8 | (nz & 1);
		int par = 0, cc = cond >= 14 ? -1 : cc_of(t, cond, &par);
		u8 *f1 = NULL, *f2 = NULL, *th = NULL;
		x_movi(a, RDX, els);
		if (cc >= 0) {
			if (par == 1)
				f2 = x_jshort(a, CC_P);
			if (par == 2)
				th = x_jshort(a, CC_P);
			f1 = x_jshort(a, cc ^ 1);
			if (th)
				x_here(a, th);
		}
		int x = vreg(t, rn, T0);
		v_op(a, 0, 0, (d ? 0x660000 : 0) | (BIT(i, 4) ? 0x012f : 0x012e), x, 0, V(rm), 0);
		x_movi(a, RDX, 0);
		x_movi(a, RCX, 0x8100);
		CMOV(a, 0, CC_B, RDX, R(RCX));
		x_movi(a, RCX, 0x4000);
		CMOV(a, 0, CC_E, RDX, R(RCX));
		x_movi(a, RCX, 1);
		CMOV(a, 0, CC_P, RDX, R(RCX));
		if (f1)
			x_here(a, f1);
		if (f2)
			x_here(a, f2);
		x_op(a, 0, 0x8b, RAX, R(RDX), 0);
		e8(a, 0x04);
		e8(a, 0x7f);
		e8(a, 0x9e);
		fl_set(t, F_SUB);
		return 1;
	}
	case 2: {
		unsigned op = BITS(i, 15, 12);
		static const u8 ops[9] = {0x59, 0x5e, 0x58, 0x5c, 0x5f, 0x5d, 0x5f, 0x5d, 0x59};
		if (op > 8)
			return 0;
		clob(t);
		int x = vreg(t, rn, T1), c;
		if (op >= 4 && op <= 7) {
			/* NaN と、等しい時 (+0 と -0) はインタプリタへ */
			int y = vreg(t, rm, T2);
			v_op(a, 0, 0, d ? 0x66012e : 0x012e, x, 0, R(y), 0);
			c = cold(t, COLD_INTERP);
			x_jcold(t, CC_E, c); /* 比べられない時も ZF は 1 */
			v_op(a, 0, 0, pp | 0x0100 | ops[op], T0, x, R(y), 0);
		} else {
			v_op(a, 0, 0, pp | 0x0100 | ops[op], T0, x, V(rm), 0);
			c = nan_check_s(t, T0, sz);
			if (op == 8)
				v3(t, VPXOR, T0, T0, POOL(d ? P_SIGN64 : P_SIGNS));
		}
		v_fins(t, rd, T0, sz);
		cold_back(t, c);
		return 1;
	}
	case 3: { /* FCSEL */
		unsigned cond = BITS(i, 15, 12);
		int par = 0;
		if (cond >= 14) {
			v_fins(t, rd, vreg(t, rn, T0), sz);
			return 1;
		}
		int cc = cc_of(t, cond, &par);
		v_op(a, 0, 0, 0x0110, T0, 0, V(par == 1 ? rm : rn), 0);
		u8 *s1, *s2 = NULL;
		if (par == 1)
			cc ^= 1;
		if (par)
			s2 = x_jshort(a, CC_P);
		s1 = x_jshort(a, cc);
		v_op(a, 0, 0, 0x0110, T0, 0, V(par == 1 ? rn : rm), 0);
		x_here(a, s1);
		if (s2)
			x_here(a, s2);
		v_fins(t, rd, T0, sz);
		return 1;
	}
	}
	return 0;
}

/* --- NEON --- */
/* x が全部 0 でなければ c へ (EFLAGS を壊した後に呼ぶ) */
static void v_jany(struct tr *t, int x, int c)
{
	v_op(&t->a, 0, 0, 0x660217, x, 0, R(x), 0); /* vptest */
	x_jcold(t, CC_NE, c);
}
static int nan_check_v(struct tr *t, int x, unsigned sz)
{
	int c = cold(t, COLD_INTERP);
	v3i(t, sz == 3 ? 0x6601c2 : 0x01c2, T3, x, R(x), 3); /* vcmpunord */
	v_jany(t, T3, c);
	return c;
}
static const u32 op_add[4] = {0x6601fc, 0x6601fd, 0x6601fe, 0x6601d4};
static const u32 op_sub[4] = {0x6601f8, 0x6601f9, 0x6601fa, 0x6601fb};
static const u32 op_eq[4] = {0x660174, 0x660175, 0x660176, 0x660229};
static const u32 op_gt[4] = {0x660164, 0x660165, 0x660166, 0x660237};
static const u32 op_smax[3] = {0x66023c, 0x6601ee, 0x66023d};
static const u32 op_smin[3] = {0x660238, 0x6601ea, 0x660239};
static const u32 op_umax[3] = {0x6601de, 0x66023e, 0x66023f};
static const u32 op_umin[3] = {0x6601da, 0x66023a, 0x66023b};
static const u32 op_zx[3] = {0x660230, 0x660233, 0x660235};
static const u32 op_sx[3] = {0x660220, 0x660223, 0x660225};
static const u32 op_zipl[4] = {0x660160, 0x660161, 0x660162, VPUNPCKLQDQ};
static const u32 op_ziph[4] = {0x660168, 0x660169, 0x66016a, VPUNPCKHQDQ};

/* 128 ビットの両方の半分に v (rax を使う) */
static void v_const(struct tr *t, int x, u64 v)
{
	if (!v) {
		v_zero(t, x);
	} else if (v == ~0ull) {
		v3(t, 0x660174, x, x, R(x));
	} else {
		x_movi(&t->a, RAX, v);
		v_op(&t->a, 1, 0, 0x66016e, x, 0, R(RAX), 0);
		v3(t, VPUNPCKLQDQ, x, x, R(x));
	}
}
/* 幅 8 << sz のレーン全部に v */
static void v_lanes(struct tr *t, int x, unsigned sz, u64 v)
{
	v_const(t, x, sz == 3 ? v : sz == 2 ? (v & 0xffffffff) * 0x0000000100000001ull : sz == 1 ? (v & 0xffff) * 0x0001000100010001ull : (v & 0xff) * 0x0101010101010101ull);
}
/* x が全部 0 でなければ FPSR の QC を立てる (clob の後に) */
static void v_qc(struct tr *t, int x)
{
	v_op(&t->a, 0, 0, 0x660217, x, 0, R(x), 0); /* vptest */
	u8 *e = x_jshort(&t->a, CC_E);
	x_alui(&t->a, 0, A_OR, Mem(RBP, (i32)offsetof(struct a64_cpu, fpsr)), 1 << 27);
	x_here(&t->a, e);
}
/* (x >> (n - 1)) & 1 をレーンごとに (丸めで足すもの。sz は 1〜3)。d と x は同じでもよい */
static void v_rndbit(struct tr *t, unsigned sz, int d, int x, unsigned n)
{
	unsigned bits = 8u << sz;
	v_shi(t, sz, 6, d, x, bits - n);
	v_shi(t, sz, 2, d, d, bits - 1);
}

/* d = UZP1 / UZP2 (part) の 128 ビットの形。T2、T3 を使う */
static void v_uzp(struct tr *t, unsigned sz, int part, int d, int x, int y)
{
	if (sz == 3) {
		v3(t, part ? VPUNPCKHQDQ : VPUNPCKLQDQ, d, x, R(y));
	} else if (sz == 2) {
		v3i(t, 0x01c6, d, x, R(y), part ? 0xdd : 0x88); /* vshufps */
	} else {
		int p = (sz ? P_UZPH : P_UZPB) + 16 * part;
		v3(t, VPSHUFB, T2, x, POOL(p));
		v3(t, VPSHUFB, T3, y, POOL(p));
		v3(t, VPUNPCKLQDQ, d, T2, R(T3));
	}
}
static int fp_vec3(struct tr *t, u32 i, unsigned op, unsigned sz, int a, int u, unsigned rd, unsigned rn, struct opd y, int q)
{
	/* 2S の形は、使わない上の半分の計算で印が立たないように 0 にしておく */
	u32 pp = sz == 3 ? 0x660000 : 0;
	if (sz < 2 || (sz == 3 && !q))
		return 0;
	int x = vreg(t, rn, T1), kind = 0;
	u32 o = 0;
	(void)i;
	switch (op) {
	case 0x1a:
		if (u)
			return 0;
		o = a ? 0x5c : 0x58;
		break;
	case 0x1b:
		if (a || !u)
			return 0;
		o = 0x59;
		break;
	case 0x1f:
		if (!u || a)
			return 0;
		o = 0x5e;
		break;
	case 0x19:
		if (u)
			return 0;
		kind = 1;
		break;
	case 0x1c:
		if (!u && a)
			return 0;
		kind = 2;
		break;
	default: return 0;
	}
	if (!q) {
		v3(t, VMOVQ, T1, 0, R(x));
		v3(t, VMOVQ, T2, 0, y);
		if (o == 0x5e) { /* 上の半分を 0 / 0 にしない */
			v_const(t, T3, 0x3f8000003f800000ull);
			v3(t, VPUNPCKLQDQ, T2, T2, R(T3));
		}
		x = T1;
		y = R(T2);
	}
	if (kind == 2) {
		v3i(t, pp | 0x01c2, T0, x, y, !u ? 0 : a ? 0x0e : 0x0d);
		v_fin(t, rd, T0, q);
		return 1;
	}
	clob(t);
	if (kind == 1) {
		v_op(&t->a, 0, 0, 0x0110, T0, 0, V(rd), 0);
		if (!q)
			v3(t, VMOVQ, T0, 0, R(T0));
		v_op(&t->a, sz == 3, 0, a ? 0x6602bc : 0x6602b8, T0, x, y, 0);
	} else {
		v_op(&t->a, 0, 0, pp | 0x0100 | o, T0, x, y, 0);
	}
	int c = nan_check_v(t, T0, sz);
	v_fin(t, rd, T0, q);
	cold_back(t, c);
	return 1;
}
static int three_same(struct tr *t, u32 i, int sc)
{
	unsigned rd = BITS(i, 4, 0), rn = BITS(i, 9, 5), rm = BITS(i, 20, 16), op = BITS(i, 15, 11), sz = BITS(i, 23, 22);
	int q = sc ? 0 : (int)BIT(i, 30), u = (int)BIT(i, 29);
	if (op >= 0x18) {
		if (sc || (!(sz & 1) && ((op == 0x1d && !u) || (op == 0x19 && u))))
			return 0;
		return fp_vec3(t, i, op, (sz & 1) + 2, (int)(sz >> 1), u, rd, rn, V(rm), q);
	}
	if (op == 3) {
		if (sc)
			return 0;
		if (!u || sz == 0) {
			if ((sz | (unsigned)u << 2) == 2 && rn == rm) { /* MOV */
				v_fin(t, rd, vreg(t, rn, T0), q);
				return 1;
			}
			switch (sz | (unsigned)u << 2) {
			case 0: v3(t, VPAND, T0, vreg(t, rn, T0), V(rm)); break;
			case 1: v3(t, VPANDN, T0, vreg(t, rm, T0), V(rn)); break;
			case 2: v3(t, VPOR, T0, vreg(t, rn, T0), V(rm)); break;
			case 3: v_not(t, T0, vreg(t, rm, T0)); v3(t, VPOR, T0, T0, V(rn)); break;
			default: v3(t, VPXOR, T0, vreg(t, rn, T0), V(rm)); break;
			}
		} else {
			/* BSL: m = d, a = n, b = m。BIT: m = rm, a = n, b = d。BIF: m = rm, a = d, b = n */
			unsigned m = sz == 1 ? rd : rm, a = sz == 3 ? rd : rn, b = sz == 1 ? rm : sz == 2 ? rd : rn;
			int mm = vreg(t, m, T1);
			v3(t, VPAND, T0, mm, V(a));
			v3(t, VPANDN, T1, mm, V(b));
			v3(t, VPOR, T0, T0, R(T1));
		}
		v_fin(t, rd, T0, q);
		return 1;
	}
	if (sz == 3 && !q && !sc)
		return 0;
	if (sc && sz != 3)
		return 0;
	int x = vreg(t, rn, T1);
	struct opd y = V(rm);
	switch (op) {
	case 0x10: v3(t, u ? op_sub[sz] : op_add[sz], T0, x, y); break;
	case 0x11:
		if (u) {
			v3(t, op_eq[sz], T0, x, y);
		} else {
			v3(t, VPAND, T0, x, y);
			v_zero(t, T2);
			v3(t, op_eq[sz], T0, T0, R(T2));
			v_not(t, T0, T0);
		}
		break;
	case 0x06:
		if (!u) {
			v3(t, op_gt[sz], T0, x, y);
		} else if (sz == 3) {
			v3(t, VPXOR, T0, x, POOL(P_SIGN64));
			v3(t, VPXOR, T2, vreg(t, rm, T2), POOL(P_SIGN64));
			v3(t, op_gt[3], T0, T0, R(T2));
		} else { /* x > y ⇔ min(x, y) != x */
			v3(t, op_umin[sz], T0, x, y);
			v3(t, op_eq[sz], T0, T0, R(x));
			v_not(t, T0, T0);
		}
		break;
	case 0x07:
		if (!u) {
			v3(t, op_gt[sz], T0, vreg(t, rm, T2), R(x));
			v_not(t, T0, T0);
		} else if (sz == 3) {
			v3(t, VPXOR, T0, x, POOL(P_SIGN64));
			v3(t, VPXOR, T2, vreg(t, rm, T2), POOL(P_SIGN64));
			v3(t, op_gt[3], T0, T2, R(T0));
			v_not(t, T0, T0);
		} else {
			v3(t, op_umax[sz], T0, x, y);
			v3(t, op_eq[sz], T0, T0, R(x));
		}
		break;
	case 0x0c:
		if (sz == 3)
			return 0;
		v3(t, u ? op_umax[sz] : op_smax[sz], T0, x, y);
		break;
	case 0x0d:
		if (sz == 3)
			return 0;
		v3(t, u ? op_umin[sz] : op_smin[sz], T0, x, y);
		break;
	case 0x01: case 0x05: { /* SQADD、UQADD、SQSUB、UQSUB */
		static const u32 sat[2][2][2] = {{{0x6601ec, 0x6601ed}, {0x6601dc, 0x6601dd}}, {{0x6601e8, 0x6601e9}, {0x6601d8, 0x6601d9}}};
		if (sz > 1)
			return 0;
		clob(t);
		v3(t, sat[op == 5][u][sz], T0, x, y);
		v3(t, op == 5 ? op_sub[sz] : op_add[sz], T2, x, y);
		v3(t, VPXOR, T2, T2, R(T0));
		if (!q)
			v3(t, VMOVQ, T2, 0, R(T2));
		v_qc(t, T2);
		break;
	}
	case 0x02: /* URHADD */
		if (!u || sz > 1)
			return 0;
		v3(t, sz ? 0x6601e3 : 0x6601e0, T0, x, y);
		break;
	case 0x0e: case 0x0f: /* ABD、ABA */
		if (sz == 3)
			return 0;
		v3(t, u ? op_umax[sz] : op_smax[sz], T0, x, y);
		v3(t, u ? op_umin[sz] : op_smin[sz], T2, x, y);
		v3(t, op_sub[sz], T0, T0, R(T2));
		if (op == 0x0f)
			v3(t, op_add[sz], T0, T0, V(rd));
		break;
	case 0x12: case 0x13: /* MLA、MLS、MUL */
		if (sz == 0 || sz == 3 || (op == 0x13 && u))
			return 0;
		v3(t, sz == 1 ? 0x6601d5 : 0x660240, T0, x, y);
		if (op == 0x12) {
			if (u) {
				v3(t, op_sub[sz], T0, vreg(t, rd, T2), R(T0));
			} else {
				v3(t, op_add[sz], T0, T0, V(rd));
			}
		}
		break;
	case 0x14: case 0x15: case 0x17: { /* 隣どうし */
		if (sc || (op == 0x17 && u) || (op != 0x17 && sz == 3))
			return 0;
		int yy = vreg(t, rm, T0);
		if (!q) {
			v3(t, VPUNPCKLQDQ, T1, x, R(yy));
			x = yy = T1;
		}
		/* T0 と T1 に偶数番と奇数番。x と yy を壊さない順で */
		if (sz < 2) {
			int p = sz ? P_UZPH : P_UZPB;
			v3(t, VPSHUFB, T2, x, POOL(p));
			v3(t, VPSHUFB, T3, yy, POOL(p));
			v3(t, VPUNPCKLQDQ, T2, T2, R(T3));
			v3(t, VPSHUFB, T3, yy, POOL(p + 16));
			v3(t, VPSHUFB, T1, x, POOL(p + 16));
			v3(t, VPUNPCKLQDQ, T1, T1, R(T3));
		} else {
			v_uzp(t, sz, 0, T2, x, yy);
			v_uzp(t, sz, 1, T1, x, yy);
		}
		v3(t, op == 0x17 ? op_add[sz] : op == 0x14 ? (u ? op_umax[sz] : op_smax[sz]) : u ? op_umin[sz] : op_smin[sz], T0, T2, R(T1));
		break;
	}
	case 0x08: /* SSHL、USHL: 32 と 64 ビットだけ。数は符号付きのバイト */
		if (sz < 2 || (!u && sz == 3))
			return 0;
		{
			int yy = vreg(t, rm, T0);
			/* T2 = 左の数 (負なら大きい数になり 0 になる)、T3 = 右の数 */
			v_shi(t, sz, 6, T2, yy, sz == 2 ? 24 : 56);
			if (sz == 2) {
				v_shi(t, 2, 4, T2, T2, 24);
			} else {
				/* 64 ビットの算術右シフトは無い: 上の 32 ビットで符号を伸ばしてから 64 ビットに */
				v_shi(t, 2, 4, T2, T2, 24);
				v3i(t, VPSHUFD, T2, 0, R(T2), 0x0d);
				v3(t, op_sx[2], T2, 0, R(T2));
			}
			v_zero(t, T3);
			v3(t, op_sub[sz], T3, T3, R(T2));
			v_op(&t->a, sz == 3, 0, 0x660247, T2, x, R(T2), 0); /* vpsllv */
			v_op(&t->a, sz == 3, 0, u ? 0x660245 : 0x660246, T0, x, R(T3), 0); /* 左の時は、数が大きいので 0 (論理) か符号 (算術) */
			if (!u) {
				/* 左の時の sravd は符号で埋まる: 右の時だけ使う */
				int y2 = vreg(t, rm, T3);
				v_shi(t, 2, 6, T3, y2, 24);
				v_op(&t->a, 0, 0, 0x66034a, T0, T2, R(T0), 1); /* vblendvps: T3 の符号が 1 なら T0 */
				e8(&t->a, T3 << 4);
			} else {
				v3(t, VPOR, T0, T0, R(T2));
			}
		}
		break;
	default: return 0;
	}
	v_fin(t, rd, T0, q);
	return 1;
}
/* 下の 8 バイトに縮めた x を書く (q なら rd の上の半分へ) */
static void v_narrow_fin(struct tr *t, unsigned rd, int x, int q)
{
	if (q) {
		v3(t, VPUNPCKLQDQ, T0, vreg(t, rd, T3), R(x));
		v_put(t, rd, T0);
	} else {
		v_fin(t, rd, x, 0);
	}
}
static void v_narrow(struct tr *t, unsigned sz, int d, int x)
{
	if (sz == 2)
		v3i(t, VPSHUFD, d, 0, R(x), 0x88);
	else
		v3(t, VPSHUFB, d, x, POOL(sz ? P_UZPH : P_UZPB));
}
/* 幅が倍の x を、飽和させて sz (0 か 1) に縮めて書く。sgn: 元が符号付き、uns: 先が符号なし。clob の後に。T0〜T3 を使う */
static void v_qxtn(struct tr *t, unsigned sz, unsigned rd, int x, int sgn, int uns, int q)
{
	unsigned ws = sz + 1;
	u64 um = sz ? 0xffff : 0xff;
	if (!sgn) {
		v_lanes(t, T2, ws, um);
		v3(t, op_umin[ws], T0, x, R(T2));
	} else {
		v_lanes(t, T2, ws, uns ? um : um >> 1);
		v3(t, op_smin[ws], T0, x, R(T2));
		v_lanes(t, T2, ws, uns ? 0 : ~(um >> 1));
		v3(t, op_smax[ws], T0, T0, R(T2));
	}
	v3(t, VPXOR, T2, T0, R(x));
	v_qc(t, T2);
	v_narrow(t, sz, T1, T0);
	v_narrow_fin(t, rd, T1, q);
}
static int three_diff(struct tr *t, u32 i, int sc)
{
	unsigned rd = BITS(i, 4, 0), rn = BITS(i, 9, 5), rm = BITS(i, 20, 16), op = BITS(i, 15, 12), sz = BITS(i, 23, 22);
	int q = (int)BIT(i, 30), u = (int)BIT(i, 29);
	if (sc)
		return 0;
	if (op == 14) {
		if (u || sz != 3 || !(jit_feat & FEAT_CLMUL))
			return 0;
		v3i(t, 0x660344, T0, vreg(t, rn, T0), V(rm), q ? 0x11 : 0);
		v_put(t, rd, T0);
		return 1;
	}
	if ((op == 4 || op == 6) && sz < 3) { /* ADDHN、RADDHN、SUBHN、RSUBHN */
		v3(t, op == 4 ? op_add[sz + 1] : op_sub[sz + 1], T0, vreg(t, rn, T1), V(rm));
		if (u) {
			v_lanes(t, T2, sz + 1, 1ull << ((8u << sz) - 1));
			v3(t, op_add[sz + 1], T0, T0, R(T2));
		}
		v_shi(t, sz + 1, 2, T1, T0, 8u << sz);
		v_narrow(t, sz, T1, T1);
		v_narrow_fin(t, rd, T1, q);
		return 1;
	}
	if (sz == 3 || op == 4 || op == 6 || op == 9 || op == 11 || op == 13 || op == 15)
		return 0;
	int wide = op == 1 || op == 3;
	const u32 *ext = u ? op_zx : op_sx;
	int y = vreg(t, rm, T2);
	if (q)
		v_shi(t, 3, 3, T2, y, 8), y = T2;
	v3(t, ext[sz], T2, 0, R(y));
	int x = vreg(t, rn, T1);
	if (!wide) {
		if (q)
			v_shi(t, 3, 3, T1, x, 8), x = T1;
		v3(t, ext[sz], T1, 0, R(x));
		x = T1;
	}
	unsigned ws = sz + 1;
	switch (op) {
	case 0: case 1: v3(t, op_add[ws], T0, x, R(T2)); break;
	case 2: case 3: v3(t, op_sub[ws], T0, x, R(T2)); break;
	case 5: case 7:
		if (ws == 3)
			return 0; /* 下で書いたものは捨てられる (EFLAGS は触っていない) */
		v3(t, op_smax[ws], T0, x, R(T2));
		v3(t, op_smin[ws], T3, x, R(T2));
		v3(t, op_sub[ws], T0, T0, R(T3));
		if (op == 5)
			v3(t, op_add[ws], T0, T0, V(rd));
		break;
	case 8: case 10: case 12:
		v3(t, ws == 1 ? 0x6601d5 : ws == 2 ? 0x660240 : u ? 0x6601f4 : 0x660228, T0, x, R(T2));
		if (op == 8)
			v3(t, op_add[ws], T0, T0, V(rd));
		if (op == 10)
			v3(t, op_sub[ws], T0, vreg(t, rd, T3), R(T0));
		break;
	default: return 0;
	}
	v_put(t, rd, T0);
	return 1;
}
static int two_misc(struct tr *t, u32 i, int sc)
{
	unsigned rd = BITS(i, 4, 0), rn = BITS(i, 9, 5), op = BITS(i, 16, 12), sz = BITS(i, 23, 22);
	int q = sc ? 0 : (int)BIT(i, 30), u = (int)BIT(i, 29);
	struct as *a = &t->a;
	if (op >= 0x16 || (op >= 0x0c && op <= 0x0f)) { /* 浮動小数点 */
		unsigned fs = (sz & 1) + 2;
		int hi = (int)(sz >> 1);
		u32 pp = fs == 3 ? 0x660000 : 0;
		if (op == 0x17 && !u && !sc && sz == 1) { /* FCVTL 2S → 2D */
			clob(t);
			int x = vreg(t, rn, T1);
			if (q)
				v_shi(t, 3, 3, T1, x, 8), x = T1;
			v_op(a, 0, 0, 0x015a, T0, 0, R(x), 0);
			int c = nan_check_v(t, T0, 3);
			v_put(t, rd, T0);
			cold_back(t, c);
			return 1;
		}
		if (op == 0x16 && !u && !sc && sz == 1) { /* FCVTN 2D → 2S */
			clob(t);
			v_op(a, 0, 0, 0x66015a, T1, 0, V(rn), 0);
			int c = nan_check_v(t, T1, 2);
			v_narrow_fin(t, rd, T1, q);
			cold_back(t, c);
			return 1;
		}
		if (sc) {
			/* スカラーの変換: SCVTF d, d / s, s と FCVTZS */
			if (op == 0x1d && !hi && !u) {
				struct opd v = V(rn);
				if (v.reg >= 0) {
					v_op(a, fs == 3, 0, 0x66017e, v.reg, 0, R(RAX), 0);
					v = R(RAX);
				}
				v_zero(t, T0);
				v_op(a, fs == 3, 0, (fs == 3 ? 0xf20000 : 0xf30000) | 0x012a, T0, T0, v, 0);
				v_put(t, rd, T0);
				return 1;
			}
			if (op == 0x1d && !hi) { /* UCVTF */
				clob(t);
				struct opd v = V(rn);
				int c = -1;
				if (v.reg < 0)
					x_mov(a, fs == 3, RAX, v);
				else
					v_op(a, fs == 3, 0, 0x66017e, v.reg, 0, R(RAX), 0);
				if (fs == 3) {
					x_test(a, W1, RAX, RAX);
					c = cold(t, COLD_INTERP);
					x_jcold(t, CC_S, c);
				}
				v_zero(t, T0);
				v_op(a, 1, 0, (fs == 3 ? 0xf20000 : 0xf30000) | 0x012a, T0, T0, R(RAX), 0);
				v_put(t, rd, T0);
				if (c >= 0)
					cold_back(t, c);
				return 1;
			}
			if (op == 0x1b && hi && !u) { /* FCVTZS */
				clob(t);
				v_op(a, fs == 3, 0, (fs == 3 ? 0xf20000 : 0xf30000) | 0x012c, RAX, 0, V(rn), 0);
				x_alui(a, fs == 3, A_CMP, R(RAX), 1);
				int c = cold(t, COLD_INTERP);
				x_jcold(t, CC_O, c);
				v_op(a, fs == 3, 0, 0x66016e, T0, 0, R(RAX), 0);
				v_put(t, rd, T0);
				cold_back(t, c);
				return 1;
			}
			return 0;
		}
		if (fs == 3 && !q)
			return 0;
		if (op == 0x0f && hi) { /* FABS、FNEG */
			v3(t, u ? VPXOR : VPAND, T0, vreg(t, rn, T0), POOL(u ? (fs == 3 ? P_SIGN64 : P_SIGNS) : fs == 3 ? P_ABSD : P_ABSS));
			v_fin(t, rd, T0, q);
			return 1;
		}
		if (op >= 0x0c && op <= 0x0e && hi) { /* 0 と比べる */
			static const u8 im[2][3] = {{0x0e, 0, 1}, {0x0d, 2, 0}}; /* GT、EQ、LT / GE、LE */
			if (u && op == 0x0e)
				return 0;
			int x = vreg(t, rn, T1);
			if (!q)
				v3(t, VMOVQ, T1, 0, R(x)), x = T1;
			v_zero(t, T2);
			v3i(t, pp | 0x01c2, T0, x, R(T2), im[u][op - 0x0c]);
			v_fin(t, rd, T0, q);
			return 1;
		}
		if (op == 0x1d && !hi && !u && fs == 2) { /* SCVTF */
			int x = vreg(t, rn, T1);
			if (!q)
				v3(t, VMOVQ, T1, 0, R(x)), x = T1;
			v_op(a, 0, 0, 0x015b, T0, 0, R(x), 0);
			v_fin(t, rd, T0, q);
			return 1;
		}
		if (op == 0x1d && !hi && u && fs == 2) { /* UCVTF: 2^31 以上があれば渡す */
			clob(t);
			int x = vreg(t, rn, T1);
			if (!q)
				v3(t, VMOVQ, T1, 0, R(x)), x = T1;
			int c = cold(t, COLD_INTERP);
			v_op(a, 0, 0, 0x660217, x, 0, POOL(P_SIGNS), 0);
			x_jcold(t, CC_NE, c);
			v_op(a, 0, 0, 0x015b, T0, 0, R(x), 0);
			v_fin(t, rd, T0, q);
			cold_back(t, c);
			return 1;
		}
		if (op == 0x1b && hi && u && fs == 2) { /* FCVTZU: 答えが負か 2^31 以上なら渡す */
			clob(t);
			int x = vreg(t, rn, T1);
			if (!q)
				v3(t, VMOVQ, T1, 0, R(x)), x = T1;
			v_op(a, 0, 0, 0xf3015b, T0, 0, R(x), 0);
			int c = cold(t, COLD_INTERP);
			v_op(a, 0, 0, 0x660217, T0, 0, POOL(P_SIGNS), 0);
			x_jcold(t, CC_NE, c);
			v_fin(t, rd, T0, q);
			cold_back(t, c);
			return 1;
		}
		if (op == 0x1b && hi && !u && fs == 2) { /* FCVTZS */
			clob(t);
			int x = vreg(t, rn, T1);
			if (!q)
				v3(t, VMOVQ, T1, 0, R(x)), x = T1;
			v_op(a, 0, 0, 0xf3015b, T0, 0, R(x), 0);
			int c = cold(t, COLD_INTERP);
			v3(t, op_eq[2], T2, T0, POOL(P_SIGNS));
			v_jany(t, T2, c);
			v_fin(t, rd, T0, q);
			cold_back(t, c);
			return 1;
		}
		if (op == 0x1f && hi && u && q) { /* FSQRT */
			clob(t);
			v_op(a, 0, 0, pp | 0x0151, T0, 0, V(rn), 0);
			int c = nan_check_v(t, T0, fs);
			v_put(t, rd, T0);
			cold_back(t, c);
			return 1;
		}
		return 0;
	}
	switch (op) {
	case 0x00: case 0x01: {
		unsigned g = op ? 1 : u ? 2 : 3;
		if (sc || (op && u) || sz >= g)
			return 0;
		if (g == 3 && sz == 2)
			v3i(t, VPSHUFD, T0, 0, V(rn), 0xb1);
		else
			v3(t, VPSHUFB, T0, vreg(t, rn, T0), POOL(g == 1 ? P_REV16B : g == 2 ? (sz ? P_REV32H : P_REV32B) : sz ? P_REV64H : P_REV64B));
		v_fin(t, rd, T0, q);
		return 1;
	}
	case 0x02: case 0x06: /* UADDLP、UADALP (バイト → 半語) */
		if (sc || !u || sz > 1)
			return 0;
		if (sz == 0) {
			v3(t, 0x660204, T0, vreg(t, rn, T0), POOL(P_ONES8)); /* pmaddubsw: 2 つ足すだけなので飽和しない */
		} else {
			int x = vreg(t, rn, T1);
			v_shi(t, 2, 2, T0, x, 16);
			v_shi(t, 2, 6, T2, x, 16);
			v_shi(t, 2, 2, T2, T2, 16);
			v3(t, op_add[2], T0, T0, R(T2));
		}
		if (op == 6)
			v3(t, op_add[sz + 1], T0, T0, V(rd));
		v_fin(t, rd, T0, q);
		return 1;
	case 0x14: /* SQXTN、UQXTN */
		if (sc || sz > 1)
			return 0;
		clob(t);
		v_qxtn(t, sz, rd, vreg(t, rn, T1), !u, u, q);
		return 1;
	case 0x12:
		if (u && !sc && sz < 2) { /* SQXTUN */
			clob(t);
			v_qxtn(t, sz, rd, vreg(t, rn, T1), 1, 1, q);
			return 1;
		}
		if (sc || u || sz == 3)
			return 0;
		v_narrow(t, sz, T1, vreg(t, rn, T1));
		v_narrow_fin(t, rd, T1, q);
		return 1;
	case 0x13: { /* SHLL */
		if (sc || !u || sz == 3)
			return 0;
		int x = vreg(t, rn, T1);
		if (q)
			v_shi(t, 3, 3, T1, x, 8), x = T1;
		v3(t, op_zx[sz], T0, 0, R(x));
		v_shi(t, sz + 1, 6, T0, T0, 8u << sz);
		v_put(t, rd, T0);
		return 1;
	}
	}
	if (sc ? sz != 3 : sz == 3 && !q)
		return 0;
	switch (op) {
	case 0x05:
		if (sc || sz)
			return 0;
		if (u) {
			v_not(t, T0, vreg(t, rn, T0));
		} else { /* CNT */
			int x = vreg(t, rn, T1);
			v3(t, 0x660110, T3, 0, POOL(P_0F)); /* vmovupd */
			v3(t, VPAND, T2, x, R(T3));
			v_shi(t, 1, 2, T1, x, 4);
			v3(t, VPAND, T1, T1, R(T3));
			v3(t, 0x660110, T3, 0, POOL(P_POP));
			v3(t, VPSHUFB, T2, T3, R(T2));
			v3(t, VPSHUFB, T1, T3, R(T1));
			v3(t, op_add[0], T0, T1, R(T2));
		}
		break;
	case 0x08: case 0x09: case 0x0a: {
		if (op == 0x0a && u)
			return 0;
		int x = vreg(t, rn, T1);
		v_zero(t, T2);
		if (op == 0x08 && !u) {
			v3(t, op_gt[sz], T0, x, R(T2));
		} else if (op == 0x08) {
			v3(t, op_gt[sz], T0, T2, R(x));
			v_not(t, T0, T0);
		} else if (op == 0x09 && !u) {
			v3(t, op_eq[sz], T0, x, R(T2));
		} else if (op == 0x09) {
			v3(t, op_gt[sz], T0, x, R(T2));
			v_not(t, T0, T0);
		} else {
			v3(t, op_gt[sz], T0, T2, R(x));
		}
		break;
	}
	case 0x0b:
		if (!u) {
			if (sz == 3)
				return 0;
			v3(t, 0x66021c + sz, T0, 0, V(rn));
		} else {
			v_zero(t, T2);
			v3(t, op_sub[sz], T0, T2, V(rn));
		}
		break;
	default: return 0;
	}
	v_fin(t, rd, T0, q);
	return 1;
}
static int across(struct tr *t, u32 i, int sc)
{
	unsigned rd = BITS(i, 4, 0), rn = BITS(i, 9, 5), op = BITS(i, 16, 12), sz = BITS(i, 23, 22);
	int q = (int)BIT(i, 30), u = (int)BIT(i, 29);
	struct as *a = &t->a;
	if (sc) {
		if (op != 0x1b || u || sz != 3)
			return 0;
		int x = vreg(t, rn, T1);
		v3(t, VPUNPCKHQDQ, T0, x, R(x));
		v3(t, op_add[3], T0, T0, R(x));
		v_fin(t, rd, T0, 0);
		return 1;
	}
	if (op == 0x03 && u && sz == 0) { /* UADDLV */
		int x = vreg(t, rn, T1);
		if (!q)
			v3(t, VMOVQ, T1, 0, R(x)), x = T1;
		v_zero(t, T2);
		v3(t, 0x6601f6, T0, x, R(T2)); /* psadbw */
		v3(t, VPUNPCKHQDQ, T1, T0, R(T0));
		v3(t, op_add[3], T0, T0, R(T1));
		v_fin(t, rd, T0, 0);
		return 1;
	}
	if (sz == 3 || (sz == 2 && !q) || (op != 0x0a && op != 0x1a && op != 0x1b) || (op == 0x1b && u))
		return 0;
	u32 o = op == 0x1b ? op_add[sz] : op == 0x0a ? (u ? op_umax[sz] : op_smax[sz]) : u ? op_umin[sz] : op_smin[sz];
	int x = vreg(t, rn, T0);
	for (unsigned h = q ? 8 : 4; h >= 1u << sz; h /= 2) {
		v_shi(t, 3, 3, T1, x, h);
		v3(t, o, T0, x, R(T1));
		x = T0;
	}
	/* いちばん下の要素だけを残す */
	if (sz == 2) {
		v_fins(t, rd, T0, 2);
	} else {
		v_op(a, 0, 0, sz ? 0x660315 : 0x660314, T0, 0, R(RAX), 1);
		e8(a, 0);
		v_op(a, 0, 0, 0x66016e, T0, 0, R(RAX), 0);
		v_put(t, rd, T0);
	}
	return 1;
}
static const u32 op_bc[4] = {0x660278, 0x660279, 0x660258, 0x660259};
/* x の idx 番の要素を全部のレーンへ (d) */
static void v_dup(struct tr *t, unsigned sz, int d, int x, unsigned idx)
{
	if (sz == 3) {
		v3i(t, VPSHUFD, d, 0, R(x), idx ? 0xee : 0x44);
	} else if (sz == 2) {
		v3i(t, VPSHUFD, d, 0, R(x), idx * 0x55);
	} else {
		if (idx)
			v_shi(t, 3, 3, d, x, idx << sz), x = d;
		v3(t, op_bc[sz], d, 0, R(x));
	}
}
/* 要素を整数のレジスタへ (上は 0) */
static void v_get(struct tr *t, unsigned sz, int g, unsigned rn, unsigned idx)
{
	struct opd v = V(rn);
	struct as *a = &t->a;
	if (v.reg < 0) {
		v.disp += (i32)(idx << sz);
		x_op(a, sz == 3 ? W1 : 0, sz == 0 ? 0x01b6 : sz == 1 ? 0x01b7 : 0x8b, g, v, 0);
		return;
	}
	if (sz >= 2 && !idx) {
		v_op(a, sz == 3, 0, 0x66017e, v.reg, 0, R(g), 0);
		return;
	}
	static const u32 ex[4] = {0x660314, 0x660315, 0x660316, 0x660316};
	v_op(a, sz == 3, 0, ex[sz], v.reg, 0, R(g), 1);
	e8(a, idx);
}
/* 整数のレジスタを rd の idx 番に入れる */
static void v_set(struct tr *t, unsigned sz, unsigned rd, unsigned idx, int g)
{
	struct opd v = V(rd);
	struct as *a = &t->a;
	if (v.reg < 0) { /* 後で 16 バイトで読むと遅いので、読んでから入れて書く */
		v_op(a, 0, 0, 0x0110, T0, 0, v, 0);
	}
	int x = v.reg < 0 ? T0 : v.reg;
	static const u32 in[4] = {0x660320, 0x6601c4, 0x660322, 0x660322};
	v_op(a, sz == 3, 0, in[sz], x, x, R(g), 1);
	e8(a, idx);
	if (v.reg < 0)
		v_put(t, rd, x);
}
static int copy(struct tr *t, u32 i, int sc)
{
	unsigned rd = BITS(i, 4, 0), rn = BITS(i, 9, 5), imm5 = BITS(i, 20, 16), imm4 = BITS(i, 14, 11), q = BIT(i, 30);
	int op = (int)BIT(i, 29);
	struct as *a = &t->a;
	if (!(imm5 & 15))
		return 0;
	unsigned sz = (unsigned)__builtin_ctz(imm5), idx = imm5 >> (sz + 1);
	if (sc) {
		if (op || imm4)
			return 0;
		if (sz == 3) {
			int x = vreg(t, rn, T1);
			if (idx)
				v3(t, VPUNPCKHQDQ, T0, x, R(x)), x = T0;
			v_fin(t, rd, x, 0);
			return 1;
		}
		v_get(t, sz, RAX, rn, idx);
		v_op(a, 0, 0, 0x66016e, T0, 0, R(RAX), 0);
		v_put(t, rd, T0);
		return 1;
	}
	if (op) {
		if (!q)
			return 0;
		v_get(t, sz, RAX, rn, imm4 >> sz);
		v_set(t, sz, rd, idx, RAX);
		return 1;
	}
	switch (imm4) {
	case 0: case 1: {
		if (sz == 3 && !q)
			return 0;
		if (imm4) {
			v_op(a, sz == 3, 0, 0x66016e, T0, 0, gopd(t, rn, RAX), 0);
			v_dup(t, sz, T0, T0, 0);
		} else {
			v_dup(t, sz, T0, vreg(t, rn, T0), idx);
		}
		v_fin(t, rd, T0, (int)q);
		return 1;
	}
	case 3:
		if (!q)
			return 0;
		v_set(t, sz, rd, idx, greg(t, rn, W1, RAX));
		return 1;
	case 5: {
		if (sz > (q ? 2u : 1u))
			return 0;
		if (rd == 31)
			return 1;
		int g = dreg(rd, RAX);
		v_get(t, sz, RAX, rn, idx);
		x_op(a, (q ? W1 : 0) | (sz ? 0 : B8M), sz == 0 ? 0x01be : sz == 1 ? 0x01bf : 0x63, g, R(RAX), 0);
		dput(t, rd, W1, g);
		return 1;
	}
	case 7: {
		if ((sz == 3) != q)
			return 0;
		if (rd == 31)
			return 1;
		int g = dreg(rd, RAX);
		v_get(t, sz, g, rn, idx);
		dput(t, rd, W1, g);
		return 1;
	}
	}
	return 0;
}
static int permute(struct tr *t, u32 i)
{
	unsigned rd = BITS(i, 4, 0), rn = BITS(i, 9, 5), rm = BITS(i, 20, 16);
	int q = (int)BIT(i, 30);
	if (BIT(i, 29)) {
		unsigned p = BITS(i, 14, 11);
		if (BITS(i, 23, 22) || BIT(i, 10) || (!q && p > 7))
			return 0;
		if (q) {
			v3i(t, 0x66030f, T0, vreg(t, rm, T0), V(rn), p);
		} else {
			v3(t, VPUNPCKLQDQ, T0, vreg(t, rn, T0), V(rm));
			v_shi(t, 3, 3, T0, T0, p);
		}
		v_fin(t, rd, T0, q);
		return 1;
	}
	if (BITS(i, 11, 10) == 0) { /* TBL */
		unsigned regs = BITS(i, 14, 13) + 1;
		if (BITS(i, 23, 22) || BIT(i, 12))
			return 0;
		int y = vreg(t, rm, T1);
		for (unsigned k = 0; k < regs; k++) {
			/* 16 以上の番号は最上位のビットが立ち、pshufb が 0 にする */
			v3(t, 0x6601dc, T2, y, POOL(P_TBL));
			v3(t, VPSHUFB, k ? T3 : T0, vreg(t, (rn + k) & 31, T3), R(T2));
			if (k)
				v3(t, VPOR, T0, T0, R(T3));
			if (k + 1 < regs) {
				v3(t, op_sub[0], T1, y, POOL(P_16));
				y = T1;
			}
		}
		v_fin(t, rd, T0, q);
		return 1;
	}
	unsigned sz = BITS(i, 23, 22), op = BITS(i, 14, 12);
	int part = (int)(op >> 2);
	if (BITS(i, 11, 10) != 2 || (sz == 3 && !q) || !(op & 3))
		return 0;
	int x = vreg(t, rn, T0), y = vreg(t, rm, T1);
	switch (op & 3) {
	case 1:
		if (!q) {
			v3(t, VPUNPCKLQDQ, T1, x, R(y));
			x = y = T1;
		}
		v_uzp(t, sz, part, T0, x, y);
		break;
	case 2:
		if (sz == 3) {
			v3(t, part ? VPUNPCKHQDQ : VPUNPCKLQDQ, T0, x, R(y));
		} else if (sz == 0) {
			if (part) {
				v_shi(t, 1, 2, T2, x, 8);
				v3(t, 0x660110, T3, 0, POOL(P_EVENB));
				v3(t, VPANDN, T3, T3, R(y));
			} else {
				v3(t, VPAND, T2, x, POOL(P_EVENB));
				v_shi(t, 1, 6, T3, y, 8);
			}
			v3(t, VPOR, T0, T2, R(T3));
		} else {
			unsigned b = 8u << sz;
			if (part)
				v_shi(t, sz + 1, 2, T2, x, b), x = T2;
			else
				v_shi(t, sz + 1, 6, T2, y, b), y = T2;
			v3i(t, 0x66030e, T0, x, R(y), sz == 1 ? 0xaa : 0xcc); /* vpblendw */
		}
		break;
	default:
		if (q) {
			v3(t, part ? op_ziph[sz] : op_zipl[sz], T0, x, R(y));
		} else {
			v3(t, op_zipl[sz], T0, x, R(y));
			if (part)
				v3(t, VPUNPCKHQDQ, T0, T0, R(T0));
		}
	}
	v_fin(t, rd, T0, q);
	return 1;
}
static int mod_imm(struct tr *t, u32 i)
{
	unsigned rd = BITS(i, 4, 0), q = BIT(i, 30), op = BIT(i, 29), cm = BITS(i, 15, 12), b = BITS(i, 18, 16) << 5 | BITS(i, 9, 5);
	u64 v;
	if (BIT(i, 11))
		return 0;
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
		} else {
			u64 s = b >> 7 & 1, b6 = b >> 6 & 1, lo = b & 0x3f;
			if (op && !q)
				return 0;
			v = op ? s << 63 | (u64)(b6 ? 0xff : 0x100) << 54 | lo << 48 : (s << 31 | (u64)(b6 ? 0x1f : 0x20) << 25 | lo << 19) * 0x0000000100000001ull;
		}
	}
	int logic = cm < 12 && (cm & 1);
	if (op && cm < 14)
		v = ~v;
	if (logic) {
		v_const(t, T0, v);
		v3(t, op ? VPAND : VPOR, T0, T0, V(rd));
		v_fin(t, rd, T0, (int)q);
		return 1;
	}
	int x = vmap[rd] >= 0 ? vmap[rd] : T0;
	if (!q && v) {
		x_movi(&t->a, RAX, v);
		v_op(&t->a, 1, 0, 0x66016e, x, 0, R(RAX), 0);
	} else {
		v_const(t, x, v);
	}
	v_put(t, rd, x);
	return 1;
}
static int shift_imm(struct tr *t, u32 i, int sc)
{
	unsigned rd = BITS(i, 4, 0), rn = BITS(i, 9, 5), op = BITS(i, 15, 11), immhb = BITS(i, 22, 16);
	int q = sc ? 0 : (int)BIT(i, 30), u = (int)BIT(i, 29);
	unsigned sz = 31 - (unsigned)__builtin_clz(immhb >> 3), bits = 8u << sz;
	unsigned rs = 2 * bits - immhb, ls = immhb - bits;
	if (op >= 0x10 && op <= 0x13 && (u || op >= 0x12)) { /* SQSHRUN、SQSHRN、UQSHRN と、丸める形 */
		if (sz > 1 || sc)
			return 0;
		int x = vreg(t, rn, T0), sgn = op < 0x12 || !u;
		clob(t);
		v_shi(t, sz + 1, sgn ? 4 : 2, T1, x, rs);
		if (op & 1) {
			v_rndbit(t, sz + 1, T2, x, rs);
			v3(t, op_add[sz + 1], T1, T1, R(T2));
		}
		v_qxtn(t, sz, rd, T1, sgn, op < 0x12 || u, q);
		return 1;
	}
	if ((op == 0x10 || op == 0x11) && !u) { /* SHRN、RSHRN */
		if (sz == 3 || sc)
			return 0;
		int x = vreg(t, rn, T1);
		if (op == 0x11) { /* 上へあふれた分は、どのみち捨てる */
			v_lanes(t, T2, sz + 1, 1ull << (rs - 1));
			v3(t, op_add[sz + 1], T1, x, R(T2));
			x = T1;
		}
		v_shi(t, sz + 1, 2, T1, x, rs);
		v_narrow(t, sz, T1, T1);
		v_narrow_fin(t, rd, T1, q);
		return 1;
	}
	if (op == 0x14) { /* SSHLL、USHLL */
		if (sz == 3 || sc)
			return 0;
		int x = vreg(t, rn, T1);
		if (q)
			v_shi(t, 3, 3, T1, x, 8), x = T1;
		v3(t, u ? op_zx[sz] : op_sx[sz], T0, 0, R(x));
		if (ls)
			v_shi(t, sz + 1, 6, T0, T0, ls);
		v_put(t, rd, T0);
		return 1;
	}
	if (sc ? sz != 3 : sz == 3 && !q)
		return 0;
	int x = vreg(t, rn, T1);
	switch (op) {
	case 0x00: case 0x02:
		if (sz == 0) {
			if (!u)
				return 0;
			v_shi(t, 1, 2, T0, x, rs);
			v_const(t, T2, (0xffull >> rs) * 0x0101010101010101ull);
			v3(t, VPAND, T0, T0, R(T2));
		} else if (u || sz < 3) {
			v_shi(t, sz, u ? 2 : 4, T0, x, rs);
		} else { /* 64 ビットの算術右 */
			v_zero(t, T2);
			v3(t, op_gt[3], T2, T2, R(x));
			v_shi(t, 3, 2, T0, x, rs);
			if (rs < 64)
				v_shi(t, 3, 6, T2, T2, 64 - rs);
			v3(t, VPOR, T0, T0, R(T2));
		}
		if (op == 2)
			v3(t, op_add[sz], T0, T0, V(rd));
		break;
	case 0x04: case 0x06: /* SRSHR、URSHR、SRSRA、URSRA */
		if (!u && (sz == 0 || sz == 3))
			return 0;
		if (sz == 0) {
			v_shi(t, 1, 2, T0, x, rs);
			v_lanes(t, T2, 0, 0xffu >> rs);
			v3(t, VPAND, T0, T0, R(T2));
			v_shi(t, 1, 2, T3, x, rs - 1);
			v_lanes(t, T2, 0, 1);
			v3(t, VPAND, T2, T2, R(T3));
		} else {
			v_shi(t, sz, u ? 2 : 4, T0, x, rs);
			v_rndbit(t, sz, T2, x, rs);
		}
		v3(t, op_add[sz], T0, T0, R(T2));
		if (op == 6)
			v3(t, op_add[sz], T0, T0, V(rd));
		break;
	case 0x08: case 0x0a: { /* SRI、SHL、SLI */
		if (op == 8 && !u)
			return 0;
		if (sz == 0 && !(op == 0x0a && !u))
			return 0;
		v_shi(t, sz ? sz : 1, op == 8 ? 2 : 6, T0, x, op == 8 ? rs : ls);
		if (sz == 0) {
			v_const(t, T2, (0xffull << ls & 0xff) * 0x0101010101010101ull);
			v3(t, VPAND, T0, T0, R(T2));
		}
		if (u) { /* 元の値の残る所 */
			int d = vreg(t, rd, T2);
			if (op == 8) {
				if (rs < bits) {
					v_shi(t, sz, 2, T2, d, bits - rs);
					v_shi(t, sz, 6, T2, T2, bits - rs);
				} else {
					v3(t, 0x0128, T2, 0, R(d));
				}
				v3(t, VPOR, T0, T0, R(T2));
			} else if (ls) {
				v_shi(t, sz, 6, T2, d, bits - ls);
				v_shi(t, sz, 2, T2, T2, bits - ls);
				v3(t, VPOR, T0, T0, R(T2));
			}
		}
		break;
	}
	default: return 0;
	}
	v_fin(t, rd, T0, q);
	return 1;
}
static int by_elem(struct tr *t, u32 i, int sc)
{
	unsigned rd = BITS(i, 4, 0), rn = BITS(i, 9, 5), sz = BITS(i, 23, 22), op = BITS(i, 15, 12);
	unsigned L = BIT(i, 21), M = BIT(i, 20), H = BIT(i, 11), rm4 = BITS(i, 19, 16);
	int q = (int)BIT(i, 30), u = (int)BIT(i, 29);
	struct as *a = &t->a;
	unsigned key = (unsigned)u << 4 | op;
	if (key == 1 || key == 5 || key == 9) {
		if (sz < 2)
			return 0;
		unsigned idx = sz == 2 ? H << 1 | L : H, rm = M << 4 | rm4;
		if (sz == 3 && (L || (!q && !sc)))
			return 0;
		v_dup(t, sz, T2, vreg(t, rm, T2), idx);
		if (!sc)
			return fp_vec3(t, i, op == 9 ? 0x1b : 0x19, sz, op == 5, op == 9, rd, rn, R(T2), q);
		clob(t);
		int x = vreg(t, rn, T1);
		if (op == 9) {
			v_op(a, 0, 0, (sz == 3 ? 0xf20000 : 0xf30000) | 0x0159, T0, x, R(T2), 0);
		} else {
			v_op(a, 0, 0, 0x0110, T0, 0, V(rd), 0);
			v_op(a, sz == 3, 0, op == 5 ? 0x6602bd : 0x6602b9, T0, x, R(T2), 0);
		}
		int c = nan_check_s(t, T0, sz);
		v_fins(t, rd, T0, sz);
		cold_back(t, c);
		return 1;
	}
	if (sc || (sz != 1 && sz != 2))
		return 0;
	unsigned rm = sz == 1 ? rm4 : M << 4 | rm4, idx = sz == 1 ? H << 2 | L << 1 | M : H << 1 | L;
	switch (key) {
	case 0x08: case 0x10: case 0x14:
		v_dup(t, sz, T2, vreg(t, rm, T2), idx);
		v3(t, sz == 1 ? 0x6601d5 : 0x660240, T0, vreg(t, rn, T1), R(T2));
		if (op == 0)
			v3(t, op_add[sz], T0, T0, V(rd));
		if (op == 4)
			v3(t, op_sub[sz], T0, vreg(t, rd, T1), R(T0));
		v_fin(t, rd, T0, q);
		return 1;
	case 0x02: case 0x06: case 0x0a: case 0x12: case 0x16: case 0x1a: {
		const u32 *ext = u ? op_zx : op_sx;
		unsigned ws = sz + 1;
		v_dup(t, sz, T2, vreg(t, rm, T2), idx);
		v3(t, ext[sz], T2, 0, R(T2));
		int x = vreg(t, rn, T1);
		if (q)
			v_shi(t, 3, 3, T1, x, 8), x = T1;
		v3(t, ext[sz], T1, 0, R(x));
		v3(t, ws == 2 ? 0x660240 : u ? 0x6601f4 : 0x660228, T0, T1, R(T2));
		if (op == 2)
			v3(t, op_add[ws], T0, T0, V(rd));
		if (op == 6)
			v3(t, op_sub[ws], T0, vreg(t, rd, T1), R(T0));
		v_put(t, rd, T0);
		return 1;
	}
	}
	return 0;
}
static int aes(struct tr *t, u32 i)
{
	unsigned op = BITS(i, 16, 12), rd = BITS(i, 4, 0), rn = BITS(i, 9, 5);
	if (BITS(i, 31, 22) != 0x138 || op < 4 || op > 7 || !(jit_feat & FEAT_AES))
		return 0;
	if (op == 7) {
		v3(t, 0x6602db, T0, 0, V(rn));
	} else {
		v_zero(t, T1);
		u32 j = t->k + 1 < t->n ? t->code[t->k + 1] : 0;
		if (op < 6 && j == (0x4e286800 | (op - 4) << 12 | rd << 5 | rd)) { /* 続く AESMC / AESIMC と合わせて x86 の 1 段 */
			v3(t, VPXOR, T0, vreg(t, rd, T0), V(rn));
			v3(t, op == 4 ? 0x6602dc : 0x6602de, T0, T0, R(T1));
			v_put(t, rd, T0);
			return 2;
		}
		if (op == 6) { /* AESMC: 逆の最後の段で打ち消してから 1 段 */
			v3(t, 0x6602df, T0, vreg(t, rn, T0), R(T1));
			v3(t, 0x6602dc, T0, T0, R(T1));
		} else {
			v3(t, VPXOR, T0, vreg(t, rd, T0), V(rn));
			v3(t, op == 4 ? 0x6602dd : 0x6602df, T0, T0, R(T1));
		}
	}
	v_put(t, rd, T0);
	return 1;
}
static int crypto_ce(struct tr *t, u32 i)
{
	unsigned rd = BITS(i, 4, 0), rn = BITS(i, 9, 5), rm = BITS(i, 20, 16), ra = BITS(i, 14, 10);
	if (BITS(i, 23, 22) || BIT(i, 15))
		return 0;
	if (BIT(i, 21)) { /* BCAX */
		v3(t, VPANDN, T0, vreg(t, ra, T0), V(rm));
		v3(t, VPXOR, T0, T0, V(rn));
	} else {
		v3(t, VPXOR, T0, vreg(t, rn, T0), V(rm));
		v3(t, VPXOR, T0, T0, V(ra));
	}
	v_put(t, rd, T0);
	return 1;
}

/*
 * SHA-256 (SHA-NI)。arm は abcd と efgh、x86 は ABEF と CDGH (どちらも上のレーンから) に分けて持つので、入れる時と出す時に並べ替える。
 * sha256rnds2 は xmm0 (ゲストの v0) を決まって使うので、その間だけ取っておく。この 3 つの命令には VEX の形が無い
 */
static int sha256(struct tr *t, u32 i)
{
	struct as *a = &t->a;
	unsigned rd = BITS(i, 4, 0), rn = BITS(i, 9, 5), rm = BITS(i, 20, 16), op = BITS(i, 14, 12);
	if (!(jit_feat & FEAT_SHA) || BITS(i, 23, 22) || BIT(i, 29))
		return 0;
	if (BIT(i, 21)) {
		if (BITS(i, 20, 10) != 0x20a) /* SHA256SU0 */
			return 0;
		v_op(a, 0, 0, 0x0110, T0, 0, V(rd), 0);
		x_op(a, 0, 0x02cc, T0, R(vreg(t, rn, T1)), 0);
		v_put(t, rd, T0);
		return 1;
	}
	if (BIT(i, 15) || BITS(i, 11, 10) || op < 4 || op > 6)
		return 0;
	if (op == 6) { /* SHA256SU1 */
		int m = vreg(t, rm, T1);
		v3i(t, 0x66030f, T0, m, V(rn), 4);
		v3(t, op_add[2], T0, T0, V(rd));
		x_op(a, 0, 0x02cd, T0, R(m), 0);
		v_put(t, rd, T0);
		return 1;
	}
	int x = vreg(t, op == 4 ? rd : rn, T0), y = vreg(t, op == 4 ? rn : rd, T1);
	v3i(t, 0x01c6, T3, y, R(x), 0xbb); /* CDGH */
	v3i(t, 0x01c6, T0, y, R(x), 0x11); /* ABEF */
	int w = vreg(t, rm, T2);
	v3(t, 0x0128, T1, 0, R(0));
	if (w)
		v3(t, 0x0128, 0, 0, R(w));
	x_op(a, 0, 0x02cb, T3, R(T0), 0);
	v3i(t, VPSHUFD, 0, 0, R(0), 0x0e);
	x_op(a, 0, 0x02cb, T0, R(T3), 0);
	v3(t, 0x0128, 0, 0, R(T1));
	v3i(t, 0x01c6, T0, T0, R(T3), op == 4 ? 0xbb : 0x11);
	v_put(t, rd, T0);
	return 1;
}

static int simd(struct tr *t, u32 i)
{
	if ((i >> 25 & 0xf) == 0xf && !(i >> 29 & 3) && BIT(i, 28))
		return fp_scalar(t, i);
	int sc = (int)BIT(i, 28);
	if (BIT(i, 31))
		return i >> 24 == 0xce ? crypto_ce(t, i) : 0;
	if (sc && !BIT(i, 30))
		return 0;
	if ((i & 0xffe08c00) == 0x5e000000 || (i & 0xfffffc00) == 0x5e282800)
		return sha256(t, i);
	if (BIT(i, 24)) {
		if (!BIT(i, 10))
			return by_elem(t, i, sc);
		if (BIT(i, 23))
			return 0;
		if (BITS(i, 22, 19) == 0)
			return sc ? 0 : mod_imm(t, i);
		return shift_imm(t, i, sc);
	}
	if (BIT(i, 21)) {
		if (BIT(i, 10))
			return three_same(t, i, sc);
		if (!BIT(i, 11))
			return three_diff(t, i, sc);
		switch (BITS(i, 20, 17)) {
		case 0: return two_misc(t, i, sc);
		case 8: return across(t, i, sc);
		case 4: return BITS(i, 23, 22) || BIT(i, 29) || sc ? 0 : aes(t, i);
		}
		return 0;
	}
	if (BIT(i, 10)) {
		if (BIT(i, 15) || BITS(i, 23, 21))
			return 0;
		return copy(t, i, sc);
	}
	if (BIT(i, 15) || sc)
		return 0;
	return permute(t, i);
}
