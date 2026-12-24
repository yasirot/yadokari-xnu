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

/*
 * --- LD1〜LD4 / ST1〜ST4 ---
 * どの形も、番地の順に手引きの範囲だけを触り、全部を作業用 (T0〜T3) に読み終えてから V に書く (LD1 のまとめての形だけは、読んだ分から書く)。
 * 作業用が足りない所は、常駐している v0 の、cpu の中の置き場を使う (v0 はレジスタにあるので、そこの中身はだれも見ない)
 */
#define V_TMP Mem(RBP, OFF_V(0))
#define VPALIGNR 0x66030f
#define VPBLENDW 0x66030e
static inline void v_ld16(struct tr *t, int x, struct opd m)
{
	v_op(&t->a, 0, 0, 0x0110, x, 0, m, 0);
}
static inline void v_st16(struct tr *t, struct opd m, int x)
{
	v_op(&t->a, 0, 0, 0x0111, x, 0, m, 0);
}
/* 128 ビットの定数 (rcx を使う。番地の rax を壊さない) */
static void v_const128(struct tr *t, int x, u64 lo, u64 hi)
{
	x_movi(&t->a, RCX, lo);
	v_op(&t->a, 1, 0, 0x66016e, x, 0, R(RCX), 0);
	x_movi(&t->a, RCX, hi);
	v_op(&t->a, 1, 0, 0x660322, x, x, R(RCX), 1);
	e8(&t->a, 1);
}
/* 偶数番を下の半分、奇数番を上の半分に寄せる (P_UZPB と P_UZPH を半分ずらして読む) */
static void v_unshuf(struct tr *t, unsigned sz, int d, int x)
{
	if (sz < 2)
		v3(t, VPSHUFB, d, x, POOL((sz ? P_UZPH : P_UZPB) + 8));
	else
		v3i(t, VPSHUFD, d, 0, R(x), 0xd8);
}
/* rd1 = 下の半分どうし、rd2 = 上の半分どうし。a と b は作業用で、b は壊れる */
static void v_halves(struct tr *t, unsigned rd1, unsigned rd2, int a, int b)
{
	if (vmap[rd1] >= 0) {
		v3(t, VPUNPCKLQDQ, vmap[rd1], a, R(b));
		v3(t, VPUNPCKHQDQ, b, a, R(b));
	} else {
		v_st16(t, V_TMP, b);
		v3(t, VPUNPCKLQDQ, b, a, R(b));
		v_put(t, rd1, b);
		v3(t, VPUNPCKHQDQ, b, a, V_TMP);
	}
	v_put(t, rd2, b);
}
/* (a, b) を、4 バイトずつ互い違いにした下と上に置き換える */
static void v_zip4(struct tr *t, int a, int b)
{
	v_st16(t, V_TMP, b);
	v3(t, 0x660162, b, a, R(b));
	v3(t, 0x66016a, a, a, V_TMP);
}
/* 下の半分と上の半分を、2 つの 64 ビットの形のレジスタに */
static void v_split(struct tr *t, unsigned rd1, unsigned rd2, int x)
{
	int d = vmap[rd1] >= 0 ? vmap[rd1] : T0;
	v_shi(t, 3, 3, T1, x, 8);
	v3(t, VMOVQ, d, 0, R(x));
	v_put(t, rd1, d);
	v_put(t, rd2, T1);
}
static void ld2(struct tr *t, int b, unsigned rt, unsigned sz, int q)
{
	v_ld16(t, T2, Mem(b, 0));
	if (sz < 3)
		v_unshuf(t, sz, T2, T2);
	if (!q) {
		v_split(t, rt, (rt + 1) & 31, T2);
		return;
	}
	v_ld16(t, T3, Mem(b, 16));
	if (sz < 3)
		v_unshuf(t, sz, T3, T3);
	v_halves(t, rt, (rt + 1) & 31, T2, T3);
}
static void ld4(struct tr *t, int b, unsigned rt, unsigned sz, int q)
{
	const unsigned r1 = (rt + 1) & 31, r2 = (rt + 2) & 31, r3 = (rt + 3) & 31;
	for (int k = 0; k < (q ? 4 : 2); k++) {
		v_ld16(t, T0 + k, Mem(b, 16 * k));
		if (sz < 2) { /* 2 回寄せると、4 つごとの同じ番のものが並ぶ */
			v_unshuf(t, sz, T0 + k, T0 + k);
			v_unshuf(t, sz, T0 + k, T0 + k);
		}
	}
	if (!q) {
		v3(t, 0x660162, T2, T0, R(T1));
		v3(t, 0x66016a, T3, T0, R(T1));
		v_split(t, rt, r1, T2);
		v_split(t, r2, r3, T3);
	} else if (sz == 3) {
		v_halves(t, rt, r1, T0, T2);
		v_halves(t, r2, r3, T1, T3);
	} else {
		v_zip4(t, T0, T1); /* T1 = 下、T0 = 上 */
		v_zip4(t, T2, T3);
		v_halves(t, rt, r1, T1, T3);
		v_halves(t, r2, r3, T0, T2);
	}
}
/*
 * LD3: 1 つの 16 バイトの中を 3 つおきに拾う並べ替え (i 番目に 3i 番目の要素。16、8、4 と 3 は互いに素なので 1 周する) を 3 つに掛けると、
 * A B C が長さの違う 3 つの塊になる。その塊を継ぎ合わせて回す。ST3 はその逆
 */
#define TRI_B_LO 0x05020f0c09060300ull
#define TRI_B_HI 0x0d0a0704010e0b08ull
#define TRI_BI_LO 0x0d02070c01060b00ull
#define TRI_BI_HI 0x050a0f04090e0308ull
#define TRI_H_LO 0x03020d0c07060100ull
#define TRI_H_HI 0x0b0a05040f0e0908ull
/* d = 3 つの塊を、x、y (m1 の所)、z (m2 の所) から */
static void v_tri(struct tr *t, unsigned sz, int d, int x, int y, int z)
{
	v3i(t, VPBLENDW, d, x, R(y), sz == 1 ? 0x38 : 0x30);
	v3i(t, VPBLENDW, d, d, R(z), 0xc0);
}
static void ld3(struct tr *t, int b, unsigned rt, unsigned sz, int q)
{
	const unsigned r1 = (rt + 1) & 31, r2 = (rt + 2) & 31;
	if (sz < 2)
		v_const128(t, T3, sz ? TRI_H_LO : TRI_B_LO, sz ? TRI_H_HI : TRI_B_HI);
	for (int k = 0; k < 3; k++) {
		if (!q && k == 1)
			v3(t, VMOVQ, T0 + k, 0, Mem(b, 16));
		else if (!q && k == 2)
			v_zero(t, T0 + k);
		else
			v_ld16(t, T0 + k, Mem(b, 16 * k));
		if (sz < 2)
			v3(t, VPSHUFB, T0 + k, T0 + k, R(T3));
		else if (sz == 2)
			v3i(t, VPSHUFD, T0 + k, 0, R(T0 + k), 0x6c);
	}
	if (sz == 0) {
		v3i(t, VPALIGNR, T3, T0, R(T2), 11);
		v3i(t, VPALIGNR, T0, T1, R(T0), 11);
		v3i(t, VPALIGNR, T1, T2, R(T1), 11);
		v3i(t, VPALIGNR, T2, T0, R(T1), 11);
		v3i(t, VPALIGNR, T2, T2, R(T2), 5);
		v3i(t, VPALIGNR, T0, T3, R(T0), 11);
		v3i(t, VPALIGNR, T0, T0, R(T0), 10);
		v3i(t, VPALIGNR, T1, T1, R(T3), 11);
		if (!q)
			for (int k = 0; k < 3; k++)
				v3(t, VMOVQ, T0 + k, 0, R(T0 + k));
		v_put(t, rt, T0);
		v_put(t, r1, T2);
		v_put(t, r2, T1);
		return;
	}
	if (sz == 3) {
		v3i(t, VPBLENDW, T3, T0, R(T1), 0xf0);
		v_put(t, rt, T3);
		v3i(t, VPALIGNR, T3, T2, R(T0), 8);
		v_put(t, r1, T3);
		v3i(t, VPBLENDW, T3, T1, R(T2), 0xf0);
		v_put(t, r2, T3);
		return;
	}
	for (unsigned k = 0; k < 3; k++) {
		if (k == 0)
			v_tri(t, sz, T3, T0, T1, T2);
		else if (sz == 1)
			k == 1 ? v_tri(t, sz, T3, T2, T0, T1) : v_tri(t, sz, T3, T1, T2, T0);
		else
			k == 1 ? v_tri(t, sz, T3, T1, T2, T0) : v_tri(t, sz, T3, T2, T0, T1);
		if (k && sz == 1)
			v3i(t, VPALIGNR, T3, T3, R(T3), 6 * k);
		else if (k)
			v3i(t, VPSHUFD, T3, 0, R(T3), k == 1 ? 0x93 : 0x4e);
		if (!q)
			v3(t, VMOVQ, T3, 0, R(T3));
		v_put(t, (rt + k) & 31, T3);
	}
}
static void st3(struct tr *t, int b, unsigned rt, unsigned sz, int q)
{
	const unsigned r1 = (rt + 1) & 31, r2 = (rt + 2) & 31;
	if (sz == 3) {
		v3(t, VPUNPCKLQDQ, T3, vreg(t, rt, T0), V(r1));
		v_st16(t, Mem(b, 0), T3);
		v3i(t, VPBLENDW, T3, vreg(t, r2, T0), V(rt), 0xf0);
		v_st16(t, Mem(b, 16), T3);
		v3(t, VPUNPCKHQDQ, T3, vreg(t, r1, T0), V(r2));
		v_st16(t, Mem(b, 32), T3);
		return;
	}
	if (sz == 0) {
		int x = vreg(t, rt, T0), y = vreg(t, r1, T1), z = vreg(t, r2, T2);
		v3i(t, VPALIGNR, T0, x, R(x), 6);
		v3i(t, VPALIGNR, T1, y, R(y), 11);
		v3i(t, VPALIGNR, T3, z, R(T0), 5);
		v3i(t, VPALIGNR, T0, T0, R(T1), 5);
		v3i(t, VPALIGNR, T1, T1, R(z), 5);
		v3i(t, VPALIGNR, T2, T0, R(T3), 5);
		v3i(t, VPALIGNR, T0, T1, R(T0), 5);
		v3i(t, VPALIGNR, T1, T3, R(T1), 5);
		v_const128(t, T3, TRI_BI_LO, TRI_BI_HI);
		v3(t, VPSHUFB, T2, T2, R(T3));
		v_st16(t, Mem(b, 0), T2);
		v3(t, VPSHUFB, T0, T0, R(T3));
		if (!q) {
			v_op(&t->a, 0, 0, 0x6601d6, T0, 0, Mem(b, 16), 0); /* vmovq */
			return;
		}
		v_st16(t, Mem(b, 16), T0);
		v3(t, VPSHUFB, T1, T1, R(T3));
		v_st16(t, Mem(b, 32), T1);
		return;
	}
	if (sz == 1) { /* 定数は置き場へ (T0〜T3 を全部使う) */
		v_const128(t, T3, TRI_H_LO, TRI_H_HI);
		v_st16(t, V_TMP, T3);
	}
	int x = vreg(t, rt, T0), y = vreg(t, r1, T1), z = vreg(t, r2, T2);
	if (sz == 1) {
		v3i(t, VPALIGNR, T1, y, R(y), 10);
		v3i(t, VPALIGNR, T2, z, R(z), 4);
	} else {
		v3i(t, VPSHUFD, T1, 0, R(y), 0x39);
		v3i(t, VPSHUFD, T2, 0, R(z), 0x4e);
	}
	for (int k = 0; k < (q ? 3 : 2); k++) {
		if (sz == 1)
			k == 0 ? v_tri(t, sz, T3, x, T1, T2) : k == 1 ? v_tri(t, sz, T3, T2, x, T1) : v_tri(t, sz, T3, T1, T2, x);
		else
			k == 0 ? v_tri(t, sz, T3, x, T2, T1) : k == 1 ? v_tri(t, sz, T3, T1, x, T2) : v_tri(t, sz, T3, T2, T1, x);
		if (sz == 1)
			v3(t, VPSHUFB, T3, T3, V_TMP);
		else
			v3i(t, VPSHUFD, T3, 0, R(T3), 0x6c);
		if (!q && k)
			v_op(&t->a, 0, 0, 0x6601d6, T3, 0, Mem(b, 16), 0);
		else
			v_st16(t, Mem(b, 16 * k), T3);
	}
}
static const u32 op_zipl[4], op_ziph[4];
static void st2(struct tr *t, int b, unsigned rt, unsigned sz, int q)
{
	int x = vreg(t, rt, T0), y = vreg(t, (rt + 1) & 31, T1);
	v3(t, op_zipl[sz], T2, x, R(y));
	v_st16(t, Mem(b, 0), T2);
	if (q) {
		v3(t, op_ziph[sz], T2, x, R(y));
		v_st16(t, Mem(b, 16), T2);
	}
}
static void st4(struct tr *t, int b, unsigned rt, unsigned sz, int q)
{
	const unsigned r1 = (rt + 1) & 31, r2 = (rt + 2) & 31, r3 = (rt + 3) & 31;
	for (int h = 0; h < (q ? 2 : 1); h++) {
		const u32 op = (h ? op_ziph : op_zipl)[sz];
		if (sz == 3) {
			v3(t, op, T2, vreg(t, rt, T0), V(r1));
			v3(t, op, T3, vreg(t, r2, T0), V(r3));
			v_st16(t, Mem(b, 32 * h), T2);
			v_st16(t, Mem(b, 32 * h + 16), T3);
			continue;
		}
		v3(t, op, T2, vreg(t, rt, T0), V(r2));
		v3(t, op, T3, vreg(t, r1, T0), V(r3));
		v3(t, op_zipl[sz], T0, T2, R(T3));
		v_st16(t, Mem(b, 32 * h), T0);
		v3(t, op_ziph[sz], T0, T2, R(T3));
		v_st16(t, Mem(b, 32 * h + 16), T0);
	}
}
static int ldst_struct(struct tr *t, u32 i)
{
	unsigned q = BIT(i, 30), load = BIT(i, 22), rm = BITS(i, 20, 16), rn = BITS(i, 9, 5), rt = BITS(i, 4, 0), sz = BITS(i, 11, 10);
	int post = (int)BIT(i, 23);
	unsigned total;
	if (!post && rm)
		return 0;
	if (!BIT(i, 24)) {
		unsigned regs, sel = 1;
		if (BIT(i, 21))
			return 0;
		switch (BITS(i, 15, 12)) {
		case 0: regs = sel = 4; break;
		case 2: regs = 4; break;
		case 4: regs = sel = 3; break;
		case 6: regs = 3; break;
		case 7: regs = 1; break;
		case 8: regs = sel = 2; break;
		case 10: regs = 2; break;
		default: return 0;
		}
		if (sel > 1 && sz == 3 && !q)
			return 0;
		int b = base_reg(t, rn, RAX);
		t->mk = t->fl;
		if (sel > 1)
			(load ? (sel == 2 ? ld2 : sel == 3 ? ld3 : ld4) : sel == 2 ? st2 : sel == 3 ? st3 : st4)(t, b, rt, sz, (int)q);
		for (unsigned k = 0; sel == 1 && k < regs; k++) {
			struct opd m = Mem(b, (i32)(k * (q ? 16 : 8)));
			if (load)
				v_load(t, (rt + k) & 31, m, q ? 4 : 3);
			else
				v_store(t, (rt + k) & 31, m, q ? 4 : 3);
		}
		total = regs * (q ? 16 : 8);
	} else {
		unsigned op = BITS(i, 15, 13), s = BIT(i, 12), scale = op >> 1, idx;
		const unsigned sel = ((op & 1) << 1 | BIT(i, 21)) + 1; /* レジスタの数 */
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
		int b = base_reg(t, rn, RAX);
		t->mk = t->fl;
		for (unsigned k = 0; k < sel; k++) {
			const unsigned r = (rt + k) & 31;
			const int x = T0 + (int)k;
			struct opd m = Mem(b, (i32)(k << scale));
			if (rep) {
				static const u32 bc[4] = {0x660278, 0x660279, 0x660258, 0x660259};
				v3(t, bc[scale], x, 0, m);
				if (!q)
					v3(t, VMOVQ, x, 0, R(x));
			} else if (load) {
				static const u32 in[4] = {0x660320, 0x6601c4, 0x660322, 0x660322};
				v_op(&t->a, scale == 3, 0, in[scale], x, vreg(t, r, x), m, 1);
				e8(&t->a, idx);
			} else {
				static const u32 ex[4] = {0x660314, 0x660315, 0x660316, 0x660316};
				v_op(&t->a, scale == 3, 0, ex[scale], vreg(t, r, T0), 0, m, 1);
				e8(&t->a, idx);
			}
		}
		for (unsigned k = 0; load && k < sel; k++)
			v_put(t, (rt + k) & 31, T0 + (int)k);
		total = sel << scale;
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
/*
 * FMAX / FMIN (ismin): x86 は等しい時 (±0) に 2 つ目を返すので、向きを変えて 2 回計算し、AND (FMIN は OR) を取る。NaN は先に除いておく。
 * FZ の時の入力の非正規化数は、DAZ で ±0 として返るので同じ。T3 を使う
 */
static void v_maxmin(struct tr *t, u32 pp, int ismin, int d, int x, int y)
{
	const u32 op = pp | (ismin ? 0x015d : 0x015f);
	v3(t, op, T3, x, R(y));
	v3(t, op, d, y, R(x));
	v3(t, ismin ? 0x0156 : 0x0154, d, d, R(T3));
}
/*
 * d = x をいちばん近い整数に。m: 0 N、1 M、2 P、3 Z、4 今の向き、-1 なら A (半分は 0 から遠い方へ。d と x は別で、T2 と T3 を使う)。
 * A: 0 への丸めとの差を 2 倍してもう 1 回 0 へ丸めると、差が半分以上の時だけ ±1 になる (どの計算も正確なので、丸めの向きによらない)。
 * 0 の符号は、後で要る時 (sign) だけ入力から取る。∞ は NaN になる (呼ぶ側の確かめで、インタプリタへ)
 */
static void v_rint(struct tr *t, unsigned sz, int sc, int d, int x, int m, int sign)
{
	const int dbl = sz == 3;
	const u32 ro = 0x660308u + (u32)dbl + (sc ? 2 : 0), pp = sc ? (dbl ? 0xf20000 : 0xf30000) : dbl ? 0x660000 : 0;
	v3i(t, ro, d, sc ? x : 0, R(x), 8u | (m < 0 ? 3u : (unsigned)m));
	if (m >= 0)
		return;
	v3(t, pp | 0x015c, T2, x, R(d));
	v3(t, pp | 0x0158, T2, T2, R(T2));
	v3i(t, ro, T2, sc ? T2 : 0, R(T2), 8 | 3);
	v3(t, pp | 0x0158, d, d, R(T2));
	if (sign) {
		v3(t, VPAND, T3, x, POOL(dbl ? P_SIGN64 : P_SIGNS));
		v3(t, VPAND, d, d, POOL(dbl ? P_ABSD : P_ABSS));
		v3(t, VPOR, d, d, R(T3));
	}
}
static void fcmp_flags(struct tr *t, unsigned sz, unsigned rn, unsigned rm, int zero, int sig)
{
	/* 次に使う条件を見て、1 つの jcc で済む向きに比べる */
	int swap = 0;
	for (u32 j = t->k + 1; j < t->lim; j++) {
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
/* スカラーの浮動小数点 → 整数のレジスタ。m は v_rint の向き、fb は小数点の下のビットの数 */
static int fp_togpr(struct tr *t, unsigned rd, unsigned rn, unsigned sz, int sf, int uns, int m, unsigned fb)
{
	struct as *a = &t->a;
	const int d = sz == 3;
	const u32 pp = d ? 0xf20000 : 0xf30000;
	clob(t);
	struct opd v = V(rn);
	if (fb) { /* 2 の累乗を掛けるだけなので、丸まらない */
		x_movi(a, RCX, d ? (u64)(1023 + fb) << 52 : (u64)(127 + fb) << 23);
		v_op(a, 1, 0, 0x66016e, T1, 0, R(RCX), 0);
		v_op(a, 0, 0, pp | 0x0159, T0, T1, v, 0);
		v = R(T0);
	} else if (m != 3) {
		v_rint(t, sz, 1, T0, vreg(t, rn, T1), m, 0);
		v = R(T0);
	}
	int c = -1;
	if (!uns) {
		int x = v.reg >= 0 ? v.reg : vreg(t, rn, T0);
		v_op(a, sf, 0, pp | 0x012c, RAX, 0, R(x), 0);
		x_alui(a, sf, A_CMP, R(RAX), 1); /* いちばん小さい値 (範囲の外か NaN) なら OF */
		if (m < 0) { /* ∞ も NaN になっている */
			c = cold(t, COLD_INTERP);
			x_jcold(t, CC_O, c);
		} else {
			u8 *ok = x_jshort(a, CC_NO);
			/* 正なら最大、NaN なら 0、負ならそのまま。JavaScriptCore は数のあふれを、これで毎回確かめる (インタプリタへ渡すと 10 倍遅い) */
			v_zero(t, T1);
			v_op(a, 0, 0, d ? 0x66012e : 0x012e, x, 0, R(T1), 0);
			x_movi(a, RCX, sf ? ~0ull >> 1 : 0x7fffffff);
			CMOV(a, sf, CC_A, RAX, R(RCX));
			x_movi(a, RCX, 0);
			CMOV(a, sf, CC_P, RAX, R(RCX));
			x_here(a, ok);
		}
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
		if (sz < 2 || (!sf && fb > 32))
			return 0;
		if (BITS(i, 20, 19) == 3 && op < 2) /* FCVTZS、FCVTZU */
			return fp_togpr(t, rd, rn, sz, sf, (int)op, 3, fb);
		if (BITS(i, 20, 19) || (op != 2 && op != 3))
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
		if (op >= 4) /* FCVTAS、FCVTAU */
			return rmode ? 0 : fp_togpr(t, rd, rn, sz, sf, op & 1, -1, 0);
		if (op > 1)
			return 0;
		static const signed char md[4] = {0, 2, 1, 3}; /* N、P、M、Z */
		return fp_togpr(t, rd, rn, sz, sf, (int)op, md[rmode], 0);
	}
	if (!sf && jit_f16c && BITS(i, 14, 10) == 0x10) { /* 半精度との FCVT。半精度は、NaN でなければ正確に広がる */
		unsigned op = BITS(i, 20, 15);
		if (sz == 2 && op == 7) { /* 倍精度からは、単精度を通すと 2 回丸まるので渡す */
			clob(t);
			int x = vreg(t, rn, T1), c = nan_check_s(t, x, 2);
			v3i(t, 0x660321, T1, x, R(x), 0x0e);
			v_op(a, 0, 0, 0x66031d, T1, 0, R(T0), 1); /* vcvtps2ph: 今の丸めの向きで */
			e8(a, 4);
			v_put(t, rd, T0);
			cold_back(t, c);
			return 1;
		}
		if (sz == 1 && (op == 4 || op == 5)) {
			clob(t);
			v3(t, 0x660234, T0, 0, V(rn)); /* vpmovzxwq: 使わない要素の NaN で印が立たないように、残りを 0 に */
			v_op(a, 0, 0, 0x660213, T0, 0, R(T0), 0);
			int c = nan_check_s(t, T0, 2);
			if (op == 5)
				v_op(a, 0, 0, 0xf3015a, T0, T0, R(T0), 0);
			v_fins(t, rd, T0, op == 5 ? 3 : 2);
			cold_back(t, c);
			return 1;
		}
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
		case 12: { /* FRINTA */
			clob(t);
			v_rint(t, sz, 1, T0, vreg(t, rn, T1), -1, 1);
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
		static const u8 ops[9] = {0x59, 0x5e, 0x58, 0x5c, 0, 0, 0, 0, 0x59};
		if (op > 8)
			return 0;
		clob(t);
		int x = vreg(t, rn, T1), c;
		if (op >= 4 && op <= 7) {
			/* NaN はインタプリタへ */
			int y = vreg(t, rm, T2);
			v_op(a, 0, 0, d ? 0x66012e : 0x012e, x, 0, R(y), 0);
			c = cold(t, COLD_INTERP);
			x_jcold(t, CC_P, c);
			v_maxmin(t, pp, (int)(op & 1), T0, x, y);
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
	x_alui(&t->a, 0, A_OR, Mem(RBP, JO(cpu.fpsr)), 1 << 27);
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
	/* kind: 0 計算 1 つ (o)、1 FMLA、2 比べる、3 FMAX / FMIN、4 FABD、5 絶対値を比べる、6 FRECPS / FRSQRTS */
	const int pair = u && (op == 0x18 || op == 0x1e || (op == 0x1a && !a)); /* 隣どうし */
	int kind = 0;
	u32 o = 0;
	(void)i;
	switch (op) {
	case 0x18: case 0x1e: kind = 3; break;
	case 0x1a:
		o = a ? 0x5c : 0x58;
		if (u && a)
			kind = 4;
		break;
	case 0x1b: /* FMULX は、∞ × 0 (答えが NaN) だけが違う */
		if (a)
			return 0;
		o = 0x59;
		break;
	case 0x1f:
		if (u && a)
			return 0;
		o = 0x5e;
		if (!u)
			kind = 6;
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
	case 0x1d:
		if (!u)
			return 0;
		kind = 5;
		break;
	default: return 0;
	}
	int x = vreg(t, rn, T1);
	if (pair) { /* 偶数番を T0、奇数番を T1 に */
		if (!q) {
			v3(t, VPUNPCKLQDQ, T1, x, y);
			x = T1;
			y = R(T1);
		}
		if (sz == 3) {
			v3(t, VPUNPCKLQDQ, T0, x, y);
			v3(t, VPUNPCKHQDQ, T1, x, y);
		} else {
			v3i(t, 0x01c6, T0, x, y, 0x88);
			v3i(t, 0x01c6, T1, x, y, 0xdd);
		}
		x = T0;
		y = R(T1);
	} else if (!q) {
		v3(t, VMOVQ, T1, 0, R(x));
		v3(t, VMOVQ, T2, 0, y);
		if (kind == 0 && o == 0x5e) { /* 上の半分を 0 / 0 にしない */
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
	if (kind == 3 || kind == 5) { /* 2 つ目もレジスタに */
		if (y.reg < 0) {
			v_op(&t->a, 0, 0, 0x0110, T2, 0, y, 0);
			y = R(T2);
		}
	}
	if (kind == 5) {
		v3(t, VPAND, T0, x, POOL(sz == 3 ? P_ABSD : P_ABSS));
		v3(t, VPAND, T2, y.reg, POOL(sz == 3 ? P_ABSD : P_ABSS));
		v3i(t, pp | 0x01c2, T0, T0, R(T2), a ? 0x0e : 0x0d);
		v_fin(t, rd, T0, q);
		return 1;
	}
	clob(t);
	int c;
	if (kind == 3) {
		c = cold(t, COLD_INTERP);
		v3i(t, pp | 0x01c2, T3, x, y, 3); /* vcmpunord */
		v_jany(t, T3, c);
		v_maxmin(t, pp, a, T0, x, y.reg);
		v_fin(t, rd, T0, q);
		cold_back(t, c);
		return 1;
	}
	if (kind == 1) {
		v_op(&t->a, 0, 0, 0x0110, T0, 0, V(rd), 0);
		if (!q)
			v3(t, VMOVQ, T0, 0, R(T0));
		v_op(&t->a, sz == 3, 0, a ? 0x6602bc : 0x6602b8, T0, x, y, 0);
	} else if (kind == 6) { /* 2 - x × y、(3 - x × y) / 2 */
		static const u64 k[2][3] = {{0x40000000, 0x40400000, 0x3f000000}, {0x4000000000000000ull, 0x4008000000000000ull, 0x3fe0000000000000ull}};
		v_lanes(t, T0, sz, k[sz == 3][a]);
		v_op(&t->a, sz == 3, 0, 0x6602bc, T0, x, y, 0);
		if (a) {
			v_lanes(t, T3, sz, k[sz == 3][2]);
			v3(t, pp | 0x0159, T0, T0, R(T3));
		}
	} else {
		v_op(&t->a, 0, 0, pp | 0x0100 | o, T0, x, y, 0);
	}
	c = nan_check_v(t, T0, sz);
	if (kind == 4)
		v3(t, VPAND, T0, T0, POOL(sz == 3 ? P_ABSD : P_ABSS));
	v_fin(t, rd, T0, q);
	cold_back(t, c);
	return 1;
}
/* NEON のスカラーの形の、浮動小数点の 3 つ (FABD、FMULX、FCMEQ / GE / GT、FACGE / GT、FRECPS、FRSQRTS) */
static int fp_sca3(struct tr *t, unsigned op, unsigned sz, int a, int u, unsigned rd, unsigned rn, unsigned rm)
{
	const u32 pp = sz == 3 ? 0xf20000 : 0xf30000;
	const int absp = sz == 3 ? P_ABSD : P_ABSS;
	int cmp = op == 0x1c ? (!u ? (a ? -1 : 0) : a ? 0x0e : 0x0d) : op == 0x1d ? (!u ? -1 : a ? 0x0e : 0x0d) : -2;
	if (cmp == -1 || (cmp == -2 && !(op == 0x1a && u && a) && !(op == 0x1b && !u && !a) && !(op == 0x1f && !u)))
		return 0;
	int x = vreg(t, rn, T1);
	struct opd y = V(rm);
	if (cmp >= 0) {
		if (op == 0x1d) {
			v3(t, VPAND, T0, x, POOL(absp));
			v3(t, VPAND, T2, vreg(t, rm, T2), POOL(absp));
			x = T0;
			y = R(T2);
		}
		v3i(t, pp | 0x01c2, T0, x, y, (unsigned)cmp);
		v_fins(t, rd, T0, sz);
		return 1;
	}
	clob(t);
	if (op == 0x1f) {
		v_lanes(t, T0, sz, sz == 3 ? (a ? 0x4008000000000000ull : 0x4000000000000000ull) : a ? 0x40400000 : 0x40000000);
		v_op(&t->a, sz == 3, 0, 0x6602bd, T0, x, y, 0); /* vfnmadd231ss */
		if (a) {
			v_lanes(t, T3, sz, sz == 3 ? 0x3fe0000000000000ull : 0x3f000000);
			v3(t, pp | 0x0159, T0, T0, R(T3));
		}
	} else {
		v3(t, pp | (op == 0x1a ? 0x015c : 0x0159), T0, x, y);
	}
	int c = nan_check_s(t, T0, sz);
	if (op == 0x1a)
		v3(t, VPAND, T0, T0, POOL(absp));
	v_fins(t, rd, T0, sz);
	cold_back(t, c);
	return 1;
}
/* SQDMULH、SQRDMULH (rnd): T0 = 答え。飽和 (-1 × -1 だけ。答えが最小値になる) したレーンを T2 に。y は T2 でもよい。T3 を使う */
static void v_dmulh(struct tr *t, unsigned sz, int rnd, int q, int x, int y)
{
	if (sz == 1 && rnd) {
		v3(t, 0x66020b, T0, x, R(y)); /* pmulhrsw */
	} else if (sz == 1) {
		v3(t, 0x6601e5, T0, x, R(y));
		v3(t, 0x6601d5, T3, x, R(y));
		v_shi(t, 1, 6, T0, T0, 1);
		v_shi(t, 1, 2, T3, T3, 15);
		v3(t, VPOR, T0, T0, R(T3));
	} else {
		v3(t, 0x660228, T0, x, R(y)); /* 偶数番の積 */
		v_shi(t, 3, 2, T3, y, 32);
		v_shi(t, 3, 2, T2, x, 32);
		v3(t, 0x660228, T3, T2, R(T3)); /* 奇数番の積 */
		v3(t, op_add[3], T0, T0, R(T0));
		v3(t, op_add[3], T3, T3, R(T3));
		if (rnd) { /* 1 << 31 */
			v3(t, op_eq[2], T2, T2, R(T2));
			v_shi(t, 3, 2, T2, T2, 63);
			v_shi(t, 3, 6, T2, T2, 31);
			v3(t, op_add[3], T0, T0, R(T2));
			v3(t, op_add[3], T3, T3, R(T2));
		}
		v_shi(t, 3, 2, T0, T0, 32);
		v3i(t, VPBLENDW, T0, T0, R(T3), 0xcc);
	}
	v3(t, op_eq[2], T2, T2, R(T2));
	v_shi(t, sz, 6, T2, T2, (8u << sz) - 1);
	v3(t, op_eq[sz], T2, T2, R(T0));
	if (!q)
		v3(t, VMOVQ, T2, 0, R(T2));
	v3(t, VPXOR, T0, T0, R(T2));
}
/* SDOT、UDOT。elem が 0 以上なら、y のその番の 4 バイトを全部に */
static int v_dot(struct tr *t, unsigned rd, unsigned rn, unsigned rm, int q, int u, int elem)
{
	const u32 ext = u ? op_zx[0] : op_sx[0];
	struct opd x = V(rn), y = V(rm);
	if (elem >= 0) {
		v3i(t, VPSHUFD, T3, 0, y, (unsigned)elem * 0x55);
		y = R(T3);
	}
	v3(t, ext, T0, 0, x);
	v3(t, ext, T2, 0, y);
	v3(t, 0x6601f5, T0, T0, R(T2)); /* pmaddwd */
	if (q) {
		if (x.reg < 0) {
			x.disp += 8;
			v3(t, ext, T1, 0, x);
		} else {
			v_shi(t, 3, 3, T1, x.reg, 8);
			v3(t, ext, T1, 0, R(T1));
		}
		if (elem < 0 && y.reg < 0) {
			y.disp += 8;
			v3(t, ext, T2, 0, y);
		} else if (elem < 0) {
			v_shi(t, 3, 3, T2, y.reg, 8);
			v3(t, ext, T2, 0, R(T2));
		}
		v3(t, 0x6601f5, T1, T1, R(T2));
		v3(t, 0x660202, T0, T0, R(T1)); /* phaddd */
	} else {
		v3(t, 0x660202, T0, T0, R(T0));
	}
	v3(t, op_add[2], T0, T0, V(rd));
	v_fin(t, rd, T0, q);
	return 1;
}
/* 半精度の FADD、FSUB、FMUL: 単精度で計算してから丸めても、1 回で丸めたのと同じになる。o は x86 の命令。上の半分の ymm は、終わりに消す */
static int v_half3(struct tr *t, unsigned rd, struct opd x, struct opd y, u32 o, int q)
{
	struct as *a = &t->a;
	if (!jit_f16c)
		return 0;
	clob(t);
	v_op(a, 0, q, 0x660213, T0, 0, x, 0);
	v_op(a, 0, q, 0x660213, T1, 0, y, 0);
	v_op(a, 0, q, o, T0, T0, R(T1), 0);
	v_op(a, 0, q, 0x01c2, T3, T0, R(T0), 1);
	e8(a, 3);
	v_op(a, 0, q, 0x66031d, T0, 0, R(T0), 1); /* 今の丸めの向きで */
	e8(a, 4);
	v_op(a, 0, q, 0x0150, RAX, 0, R(T3), 0); /* vmovmskps */
	if (q)
		e8(a, 0xc5), e8(a, 0xf8), e8(a, 0x77); /* vzeroupper */
	int c = cold(t, COLD_INTERP);
	x_test(a, 0, RAX, RAX);
	x_jcold(t, CC_NE, c);
	v_put(t, rd, T0); /* 4 つの形では、上の半分は 0 */
	cold_back(t, c);
	return 1;
}
static int three_same(struct tr *t, u32 i, int sc)
{
	unsigned rd = BITS(i, 4, 0), rn = BITS(i, 9, 5), rm = BITS(i, 20, 16), op = BITS(i, 15, 11), sz = BITS(i, 23, 22);
	int q = sc ? 0 : (int)BIT(i, 30), u = (int)BIT(i, 29);
	if (op >= 0x18) {
		if (sc)
			return fp_sca3(t, op, (sz & 1) + 2, (int)(sz >> 1), u, rd, rn, rm);
		if (!(sz & 1) && ((op == 0x1d && !u) || (op == 0x19 && u)))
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
	if (op == 0x16 && (sz == 1 || sz == 2)) { /* SQDMULH、SQRDMULH */
		clob(t);
		int x = vreg(t, rn, T1), y = vreg(t, rm, T2);
		if (sc) { /* 使わない所の飽和を数えない */
			v_shi(t, 3, 7, T1, x, 16 - (1u << sz));
			v_shi(t, 3, 3, T1, T1, 16 - (1u << sz));
			x = T1;
		}
		v_dmulh(t, sz, u, sc || q, x, y);
		v_qc(t, T2);
		if (sc)
			v_put(t, rd, T0); /* 0 × y は 0 */
		else
			v_fin(t, rd, T0, q);
		return 1;
	}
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
		if (sz == 3 || (op == 0x13 && u))
			return 0;
		if (sz == 0) { /* 偶数番と奇数番のバイトを、16 ビットの積で別々に */
			v3(t, op_eq[1], T3, T3, R(T3));
			v_shi(t, 1, 2, T3, T3, 8);
			v3(t, 0x6601d5, T0, x, y);
			v3(t, VPAND, T0, T0, R(T3));
			v3(t, VPANDN, T3, T3, y);
			v_shi(t, 1, 2, T2, x, 8);
			v3(t, 0x6601d5, T3, T2, R(T3));
			v3(t, VPOR, T0, T0, R(T3));
		} else {
			v3(t, sz == 1 ? 0x6601d5 : 0x660240, T0, x, y);
		}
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
	case 0x08: /* SSHL、USHL: 16 ビットから。数は符号付きのバイト */
		if (sz == 0 || (!u && sz == 3))
			return 0;
		if (sz == 1) { /* 32 ビットに広げて。数が大きすぎる所は 0 (算術なら符号) になる */
			struct as *a = &t->a;
			v_shi(t, 1, 6, T2, vreg(t, rm, T2), 8);
			v_shi(t, 1, 4, T2, T2, 8);
			v_op(a, 0, 1, op_sx[1], T2, 0, R(T2), 0);
			v_op(a, 0, 1, (u ? op_zx : op_sx)[1], T1, 0, R(x), 0);
			v_zero(t, T3);
			v_op(a, 0, 1, op_sub[2], T3, T3, R(T2), 0);
			v_op(a, 0, 1, 0x660247, T0, T1, R(T2), 0);
			v_op(a, 0, 1, u ? 0x660245 : 0x660246, T3, T1, R(T3), 0);
			if (u) {
				v_op(a, 0, 1, VPOR, T0, T0, R(T3), 0);
			} else { /* 数が負の所だけ、右 */
				v_op(a, 0, 1, 0x66034a, T0, T0, R(T3), 1);
				e8(a, T2 << 4);
			}
			v_op(a, 0, 1, 0x660172, 6, T0, R(T0), 1); /* 上の 16 ビットを消して、縮める */
			e8(a, 16);
			v_op(a, 0, 1, 0x660172, 2, T0, R(T0), 1);
			e8(a, 16);
			v_op(a, 0, 1, 0x660339, T0, 0, R(T1), 1); /* vextracti128 */
			e8(a, 1);
			v3(t, 0x66022b, T0, T0, R(T1));
			e8(a, 0xc5), e8(a, 0xf8), e8(a, 0x77); /* vzeroupper */
			break;
		}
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
/* 整数になっている x (使わない要素は 0) を整数の T0 に。範囲の外 (符号なしは、最上位のビットの立つものも) と NaN は、返したものへ */
static int v_toint(struct tr *t, unsigned fs, int sc, int x, int uns)
{
	struct as *a = &t->a;
	const int c = cold(t, COLD_INTERP);
	if (fs == 2) {
		v_op(a, 0, 0, 0xf3015b, T0, 0, R(x), 0);
		if (uns) {
			v_op(a, 0, 0, 0x660217, T0, 0, POOL(P_SIGNS), 0);
			x_jcold(t, CC_NE, c);
		} else {
			v3(t, op_eq[2], T2, T0, POOL(P_SIGNS));
			v_jany(t, T2, c);
		}
		return c;
	}
	v_op(a, 1, 0, 0xf2012c, RAX, 0, R(x), 0);
	if (!sc) {
		v3(t, VPUNPCKHQDQ, T2, x, R(x));
		v_op(a, 1, 0, 0xf2012c, RCX, 0, R(T2), 0);
	}
	for (int k = 0; k < (sc ? 1 : 2); k++) {
		if (uns)
			x_test(a, W1, k ? RCX : RAX, k ? RCX : RAX);
		else
			x_alui(a, W1, A_CMP, R(k ? RCX : RAX), 1);
		x_jcold(t, uns ? CC_S : CC_O, c);
	}
	v_op(a, 1, 0, 0x66016e, T0, 0, R(RAX), 0);
	if (!sc) {
		v_op(a, 1, 0, 0x660322, T0, T0, R(RCX), 1);
		e8(a, 1);
	}
	return c;
}
/* 64 ビットの整数 (sc なら 1 つ) → 倍精度の T0。符号なしで最上位のビットが立っていれば、返したものへ (無ければ -1) */
static int v_fromint_d(struct tr *t, unsigned rn, int uns, int sc)
{
	struct as *a = &t->a;
	struct opd v = V(rn);
	int c = -1;
	for (int k = 0; k < (sc ? 1 : 2); k++) {
		const int g = k ? RCX : RAX;
		if (v.reg >= 0) {
			v_op(a, 1, 0, k ? 0x660316 : 0x66017e, v.reg, 0, R(g), k);
			if (k)
				e8(a, 1);
		} else {
			x_mov(a, W1, g, v);
			v.disp += 8;
		}
		if (uns) {
			if (c < 0)
				c = cold(t, COLD_INTERP);
			x_test(a, W1, g, g);
			x_jcold(t, CC_S, c);
		}
	}
	v_zero(t, T0);
	if (!sc)
		v_op(a, 1, 0, 0xf2012a, T2, T0, R(RCX), 0);
	v_op(a, 1, 0, 0xf2012a, T0, T0, R(RAX), 0);
	if (!sc)
		v3(t, VPUNPCKLQDQ, T0, T0, R(T2));
	return c;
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
		if (op == 0x17 && !u && !sc && sz == 0 && jit_f16c) { /* FCVTL 4H → 4S */
			clob(t);
			struct opd v = V(rn);
			if (q && v.reg < 0)
				v.disp += 8;
			else if (q)
				v_shi(t, 3, 3, T1, v.reg, 8), v = R(T1);
			v_op(a, 0, 0, 0x660213, T0, 0, v, 0);
			int c = nan_check_v(t, T0, 2);
			v_put(t, rd, T0);
			cold_back(t, c);
			return 1;
		}
		if (op == 0x16 && !u && !sc && sz == 0 && jit_f16c) { /* FCVTN 4S → 4H */
			clob(t);
			int x = vreg(t, rn, T2), c = nan_check_v(t, x, 2);
			v_op(a, 0, 0, 0x66031d, x, 0, R(T1), 1);
			e8(a, 4);
			v_narrow_fin(t, rd, T1, q);
			cold_back(t, c);
			return 1;
		}
		if (op >= 0x18 && op <= 0x1c && !(op == 0x1c && hi) && !(fs == 3 && !q && !sc) && (sc ? op >= 0x1a && !(op == 0x1b && hi && !u) : 1)) {
			/* FRINTN / M / P / Z / A / X / I (0x18、0x19) と、ベクターのレジスタへの FCVT (0x1a N と P、0x1b M と Z、0x1c A) */
			static const signed char md[2][2] = {{0, 2}, {1, 3}}; /* N、P / M、Z */
			const int isint = op >= 0x1a, m = op == 0x1c || (op == 0x18 && u) ? (op == 0x18 && hi ? -2 : -1) : op == 0x19 && u ? 4 : md[op & 1][hi];
			if (m == -2)
				return 0;
			clob(t);
			int x = vreg(t, rn, T1);
			if (sc || !q) { /* 使わない要素を 0 に */
				if (sc && fs == 2)
					v3i(t, 0x660321, T1, x, R(x), 0x0e);
				else
					v3(t, VMOVQ, T1, 0, R(x));
				x = T1;
			}
			if (!isint || m != 3) {
				v_rint(t, fs, 0, T0, x, m, !isint);
				x = T0;
			}
			int c = isint ? v_toint(t, fs, sc, x, u) : nan_check_v(t, T0, fs);
			v_put(t, rd, T0);
			cold_back(t, c);
			return 1;
		}
		if (sc && op >= 0x0c && op <= 0x0e && hi && !(u && op == 0x0e)) { /* 0 と比べる (スカラー) */
			static const u8 im[2][3] = {{0x0e, 0, 1}, {0x0d, 2, 0}};
			int x = vreg(t, rn, T1);
			v_zero(t, T2);
			v3i(t, (fs == 3 ? 0xf20000 : 0xf30000) | 0x01c2, T0, x, R(T2), im[u][op - 0x0c]);
			v_fins(t, rd, T0, fs);
			return 1;
		}
		if (op == 0x1d && !hi && fs == 3 && !sc && q) { /* SCVTF、UCVTF .2D */
			clob(t);
			int c = v_fromint_d(t, rn, u, 0);
			v_put(t, rd, T0);
			if (c >= 0)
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
		if (op == 0x1f && hi && u) { /* FSQRT */
			clob(t);
			struct opd v = V(rn);
			if (!q)
				v3(t, VMOVQ, T0, 0, v), v = R(T0);
			v_op(a, 0, 0, pp | 0x0151, T0, 0, v, 0);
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
	case 0x04: { /* CLZ .4S: 頭の 1 のすぐ下を消して (丸めで桁が上がらないように) 単精度にし、指数から */
		if (sc || !u || sz != 2)
			return 0;
		int x = vreg(t, rn, T1);
		v_shi(t, 2, 2, T0, x, 1);
		v3(t, VPANDN, T0, T0, R(x));
		v_op(a, 0, 0, 0x015b, T0, 0, R(T0), 0);
		v_shi(t, 2, 2, T0, T0, 23);
		v_lanes(t, T2, 2, 158);
		v3(t, 0x6601d9, T0, T2, R(T0)); /* 158 - 指数。最上位のビットが立つ数は、符号のビットで引きすぎて 0 に */
		v_lanes(t, T2, 2, 32);
		v3(t, 0x6601ea, T0, T0, R(T2)); /* 0 は 32 */
		break;
	}
	case 0x05:
		if (!sc && u && sz == 1 && (jit_feat & FEAT_GFNI)) { /* RBIT */
			v_const(t, T2, 0x8040201008040201ull);
			v_op(a, 1, 0, 0x6603ce, T0, vreg(t, rn, T1), R(T2), 1);
			e8(a, 0);
			break;
		}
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
	if (u && (op == 0x0c || op == 0x0f || (sc && op == 0x0d))) { /* 浮動小数点の、隣の 2 つ (スカラー) か全部の最大と最小、2 つの和 */
		const unsigned fs = (sz & 1) + 2;
		const int hi = (int)(sz >> 1);
		const u32 pp = fs == 3 ? 0x660000 : 0;
		if ((!sc && (fs == 3 || !q)) || (op == 0x0d && hi))
			return 0;
		clob(t);
		int x = vreg(t, rn, T0);
		if (op == 0x0d) {
			v3i(t, VPSHUFD, T2, 0, R(x), fs == 3 ? 0xee : 0x55);
			v3(t, (fs == 3 ? 0xf20000 : 0xf30000) | 0x0158, T0, x, R(T2));
			int c = nan_check_s(t, T0, fs);
			v_fins(t, rd, T0, fs);
			cold_back(t, c);
			return 1;
		}
		if (sc && fs == 2) /* 下の 2 つだけを見る */
			v3(t, VMOVQ, T0, 0, R(x)), x = T0;
		int c = nan_check_v(t, x, fs);
		if (!sc) {
			v3i(t, VPSHUFD, T2, 0, R(x), 0x4e);
			v_maxmin(t, pp, hi, T0, x, T2);
			x = T0;
		}
		v3i(t, VPSHUFD, T2, 0, R(x), fs == 3 ? 0x4e : 0xb1);
		v_maxmin(t, pp, hi, T0, x, T2);
		v_fins(t, rd, T0, fs);
		cold_back(t, c);
		return 1;
	}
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
	if ((op == 0x1c || op == 0x1f) && sz >= 2 && !(!sc && sz == 3 && !q)) { /* 固定小数点との変換。2 の累乗を掛けるだけなので、そこでは丸まらない */
		const u32 mul = (sz == 3 ? 0x660000 : 0) | 0x0159;
		int c = -1;
		clob(t);
		if (op == 0x1c && sz == 3) {
			c = v_fromint_d(t, rn, u, sc);
		} else {
			int x = vreg(t, rn, T1);
			if (sc && sz == 2)
				v3i(t, 0x660321, T1, x, R(x), 0x0e), x = T1;
			else if (!q)
				v3(t, VMOVQ, T1, 0, R(x)), x = T1;
			if (op == 0x1c) {
				if (u) {
					c = cold(t, COLD_INTERP);
					v_op(&t->a, 0, 0, 0x660217, x, 0, POOL(P_SIGNS), 0);
					x_jcold(t, CC_NE, c);
				}
				v_op(&t->a, 0, 0, 0x015b, T0, 0, R(x), 0);
			} else {
				v_lanes(t, T2, sz, sz == 3 ? (u64)(1023 + rs) << 52 : (u64)(127 + rs) << 23);
				v3(t, mul, T0, x, R(T2));
				c = v_toint(t, sz, sc, T0, u);
			}
		}
		if (op == 0x1c) {
			v_lanes(t, T2, sz, sz == 3 ? (u64)(1023 - rs) << 52 : (u64)(127 - rs) << 23);
			v3(t, mul, T0, T0, R(T2));
		}
		v_put(t, rd, T0); /* 使わない要素は 0 のまま */
		if (c >= 0)
			cold_back(t, c);
		return 1;
	}
	if (sc ? sz != 3 : sz == 3 && !q)
		return 0;
	int x = vreg(t, rn, T1);
	if (sz == 0 && !u && op <= 6 && !(op & 1)) { /* SSHR、SSRA、SRSHR、SRSRA .16B: 負の数を裏返して、符号なしで動かす */
		v_zero(t, T2);
		v3(t, op_gt[0], T2, T2, R(x));
		v3(t, VPXOR, T0, x, R(T2));
		v_shi(t, 1, 2, T0, T0, rs);
		v_lanes(t, T3, 0, 0xffu >> rs);
		v3(t, VPAND, T0, T0, R(T3));
		v3(t, VPXOR, T0, T0, R(T2));
		if (op & 4) {
			v_shi(t, 1, 2, T3, x, rs - 1);
			v3(t, VPAND, T3, T3, POOL(P_ONES8));
			v3(t, op_add[0], T0, T0, R(T3));
		}
		if (op & 2)
			v3(t, op_add[0], T0, T0, V(rd));
		v_fin(t, rd, T0, q);
		return 1;
	}
	switch (op) {
	case 0x00: case 0x02:
		if (sz == 0) {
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
		if (!u && sz == 3)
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
		if (sz == 0 && u) { /* バイト: 動かした所のマスクで、元の値と合わせる */
			v_shi(t, 1, op == 8 ? 2 : 6, T0, x, op == 8 ? rs : ls);
			v_lanes(t, T2, 0, op == 8 ? 0xffu >> rs : 0xffu << ls);
			v3(t, VPAND, T0, T0, R(T2));
			v3(t, VPANDN, T2, T2, V(rd));
			v3(t, VPOR, T0, T0, R(T2));
			break;
		}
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
	if (sz == 0 && key == 9 && !sc) { /* FMUL (半精度) */
		if (!jit_f16c)
			return 0;
		v_dup(t, 1, T2, vreg(t, rm4, T2), H << 2 | L << 1 | M);
		return v_half3(t, rd, V(rn), R(T2), 0x0159, q);
	}
	if (key == 1 || key == 5 || key == 9 || key == 0x19) {
		if (sz < 2)
			return 0;
		unsigned idx = sz == 2 ? H << 1 | L : H, rm = M << 4 | rm4;
		if (sz == 3 && (L || (!q && !sc)))
			return 0;
		v_dup(t, sz, T2, vreg(t, rm, T2), idx);
		if (!sc)
			return fp_vec3(t, i, op == 9 ? 0x1b : 0x19, sz, op == 5, key == 9, rd, rn, R(T2), q);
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
	if (op == 14 && !sc && sz == 2) /* SDOT、UDOT */
		return v_dot(t, rd, rn, M << 4 | rm4, q, u, (int)(H << 1 | L));
	if (sc || (sz != 1 && sz != 2))
		return 0;
	unsigned rm = sz == 1 ? rm4 : M << 4 | rm4, idx = sz == 1 ? H << 2 | L << 1 | M : H << 1 | L;
	switch (key) {
	case 0x0c: case 0x0d: /* SQDMULH、SQRDMULH */
		clob(t);
		v_dup(t, sz, T2, vreg(t, rm, T2), idx);
		v_dmulh(t, sz, op & 1, q, vreg(t, rn, T1), T2);
		v_qc(t, T2);
		v_fin(t, rd, T0, q);
		return 1;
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
		u32 j = t->k + 1 < t->lim ? t->code[t->k + 1] : 0;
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
		const unsigned rd = BITS(i, 4, 0), rn = BITS(i, 9, 5), rm = BITS(i, 20, 16);
		const int q = (int)BIT(i, 30), u = (int)BIT(i, 29);
		if (BIT(i, 15)) /* SDOT、UDOT だけ */
			return !sc && BITS(i, 23, 22) == 2 && BITS(i, 14, 11) == 2 ? v_dot(t, rd, rn, rm, q, u, -1) : 0;
		if (!sc && BIT(i, 22) && !BIT(i, 14)) { /* 半精度の 3 つ: FADD、FSUB、FMUL だけ */
			const unsigned op = BITS(i, 13, 11), hi = BIT(i, 23);
			if (op == 2 && !u)
				return v_half3(t, rd, V(rn), V(rm), hi ? 0x015c : 0x0158, q);
			return op == 3 && u && !hi ? v_half3(t, rd, V(rn), V(rm), 0x0159, q) : 0;
		}
		if (BITS(i, 23, 21))
			return 0;
		return copy(t, i, sc);
	}
	if (BIT(i, 15) || sc)
		return 0;
	return permute(t, i);
}
