/*
 * SPDX-License-Identifier: MIT
 *
 * JIT (jit.c) の中だけで使う: x86_64 の命令を書き出す小さな部品。命令の番号 op は 0xPPMMOO (PP: 66 / F2 / F3 の頭、MM: 0 は無し、
 * 1 は 0F、2 は 0F 38、3 は 0F 3A、OO: 命令のバイト)。
 */
#pragma once
#include <stdint.h>
#include <string.h>

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
typedef int8_t i8;
typedef int32_t i32;
typedef int64_t i64;

enum { RAX, RCX, RDX, RBX, RSP, RBP, RSI, RDI, R8, R9, R10, R11, R12, R13, R14, R15 };
enum { CC_O, CC_NO, CC_B, CC_AE, CC_E, CC_NE, CC_BE, CC_A, CC_S, CC_NS, CC_P, CC_NP, CC_L, CC_GE, CC_LE, CC_G };

/* レジスタ (reg >= 0) か、メモリ [base + idx << scale + disp] */
#define B_POOL (-2) /* base: 共通の部分の頭から disp の所 (rip からの差で書く) */
struct opd {
	int reg, base, idx, scale;
	i32 disp;
};
static inline struct opd R(int reg)
{
	return (struct opd){.reg = reg, .base = -1, .idx = -1};
}
static inline struct opd Mem(int base, i32 disp)
{
	return (struct opd){.reg = -1, .base = base, .idx = -1, .disp = disp};
}

#define MAXREL 4096 /* ページをまとめた 1 ブロック (JIT_MAXP 命令) の分 */
struct as {
	u8 *p, *start;
	const u8 *pool; /* 共通の部分の頭 */
	u32 rel[MAXREL]; /* 置く番地で直す所 (頭からの位置。REL_PC: ゲストのページの番地を含む 8 バイト、REL_S: 共通の部分への差の 4 バイト) */
	u32 nrel;
	int over;
	u64 bb; /* 0 でなければ: 基点 (jit.h の a64_jit_bbase)。ここから 8 GB の内のゲストの番地は、基点に足して作る (jit.c の movpc) */
	int dmap; /* 1: direct map 用のコード生成 (REL_PC 無し)。2: 単体の dyld (基点はスレッドの状態)、3: ふつうのプログラム (基点は rip からの差。bbin)、4: いつも同じ番地に置く物 (番地をそのまま書く) */
};
#define REL_PC 0x80000000u
/* dmap 3: 基点を置く所 (プロセスごと、イメージごとの 8 バイト) を指す B_POOL の位置。本当の番地は aot.c の a64_dmap_save が決める */
#define JIT_IMG_CELL 0x70000000

static inline void e8(struct as *a, unsigned v)
{
	*a->p++ = (u8)v;
}
static inline void e32(struct as *a, u32 v)
{
	memcpy(a->p, &v, 4);
	a->p += 4;
}
static inline void e64(struct as *a, u64 v)
{
	memcpy(a->p, &v, 8);
	a->p += 8;
}
static inline void add_rel(struct as *a, u32 kind)
{
	if (a->nrel < MAXREL)
		a->rel[a->nrel++] = (u32)(a->p - a->start) | kind;
	else
		a->over = 1;
}
/* 共通の部分の中の to への差 (4 バイト)。後ろに immlen バイトの即値が続く */
static inline void e_srel(struct as *a, const u8 *to, int immlen)
{
	add_rel(a, 0);
	e32(a, (u32)(to - (a->p + 4 + immlen)));
}

static void modrm(struct as *a, int reg, const struct opd *o, int immlen)
{
	if (o->reg >= 0) {
		e8(a, 0xc0 | (reg & 7) << 3 | (o->reg & 7));
		return;
	}
	if (o->base == B_POOL) {
		e8(a, (reg & 7) << 3 | 5);
		e_srel(a, a->pool + o->disp, immlen);
		return;
	}
	int sib = o->idx >= 0 || (o->base & 7) == 4;
	int mod = o->disp == 0 && (o->base & 7) != 5 ? 0 : o->disp == (i8)o->disp ? 1 : 2;
	e8(a, mod << 6 | (reg & 7) << 3 | (sib ? 4 : o->base & 7));
	if (sib)
		e8(a, o->scale << 6 | ((o->idx >= 0 ? o->idx : 4) & 7) << 3 | (o->base & 7));
	if (mod == 1)
		e8(a, (u8)o->disp);
	else if (mod == 2)
		e32(a, (u32)o->disp);
}

#define W1 1
#define B8R 2  /* reg が 1 バイトのレジスタ */
#define B8M 4  /* r/m が 1 バイトのレジスタ */
/* ふつうの命令。fl: W1 は 64 ビット。imm: 後ろに続く即値のバイト数 (書くのは呼ぶ側) */
static void x_op(struct as *a, int fl, u32 op, int reg, struct opd o, int immlen)
{
	unsigned pp = op >> 16, mm = op >> 8 & 0xff, rex = fl & W1 ? 0x48 : 0;
	if (pp)
		e8(a, pp);
	if (reg >= 8)
		rex |= 0x44;
	if (o.reg >= 0) {
		if (o.reg >= 8)
			rex |= 0x41;
		if ((fl & B8M) && o.reg >= 4)
			rex |= 0x40;
	} else {
		if (o.base >= 8)
			rex |= 0x41;
		if (o.idx >= 8)
			rex |= 0x42;
	}
	if ((fl & B8R) && reg >= 4)
		rex |= 0x40;
	if (rex)
		e8(a, rex);
	if (mm)
		e8(a, 0x0f);
	if (mm == 2)
		e8(a, 0x38);
	if (mm == 3)
		e8(a, 0x3a);
	e8(a, op & 0xff);
	modrm(a, reg, &o, immlen);
}
/* VEX。v は 2 つ目の入力 (無ければ 0)。w: 命令の W、l: 1 なら 256 ビット */
static void v_op(struct as *a, int w, int l, u32 op, int reg, int v, struct opd o, int immlen)
{
	unsigned pp = op >> 16, mm = op >> 8 & 0xff;
	unsigned p = pp == 0x66 ? 1 : pp == 0xf3 ? 2 : pp == 0xf2 ? 3 : 0;
	int x = o.reg < 0 && o.idx >= 8, b = o.reg >= 0 ? o.reg >= 8 : o.base >= 8;
	if (mm == 1 && !w && !x && !b) {
		e8(a, 0xc5);
		e8(a, (reg >= 8 ? 0 : 0x80) | (~v & 15) << 3 | l << 2 | p);
	} else {
		e8(a, 0xc4);
		e8(a, (reg >= 8 ? 0 : 0x80) | (x ? 0 : 0x40) | (b ? 0 : 0x20) | mm);
		e8(a, w << 7 | (~v & 15) << 3 | l << 2 | p);
	}
	e8(a, op & 0xff);
	modrm(a, reg, &o, immlen);
}

/* --- よく使う形 --- */
static inline void x_mov(struct as *a, int w, int d, struct opd s)
{
	if (s.reg == d && w)
		return;
	x_op(a, w, 0x8b, d, s, 0);
}
static inline void x_store(struct as *a, int w, struct opd d, int s)
{
	x_op(a, w, 0x89, s, d, 0);
}
/* フラグを変えずに定数を入れる */
static void x_movi(struct as *a, int d, u64 v)
{
	if (v == (u32)v) {
		if (d >= 8)
			e8(a, 0x41);
		e8(a, 0xb8 | (d & 7));
		e32(a, (u32)v);
	} else if ((i64)v == (i32)v) {
		x_op(a, W1, 0xc7, 0, R(d), 4);
		e32(a, (u32)v);
	} else {
		e8(a, 0x48 | (d >= 8));
		e8(a, 0xb8 | (d & 7));
		e64(a, v);
	}
}
/* ゲストの番地 (ページの番地 + 差)。いつも 10 バイトで書き、直す所として覚える (コードは、ページの番地によらない)。基点から作る形は jit.c の movpc */
static void x_movpc(struct as *a, int d, u64 v)
{
	e8(a, 0x48 | (d >= 8));
	e8(a, 0xb8 | (d & 7));
	add_rel(a, REL_PC);
	e64(a, v);
}
static inline void x_lea(struct as *a, int w, int d, struct opd m)
{
	x_op(a, w, 0x8d, d, m, 0);
}
enum { A_ADD, A_OR, A_ADC, A_SBB, A_AND, A_SUB, A_XOR, A_CMP };
/* d = d op s */
static inline void x_alu(struct as *a, int w, int op, int d, struct opd s)
{
	x_op(a, w, (u32)op << 3 | 3, d, s, 0);
}
/* d = d op s (d がメモリで s がレジスタ。CMP の時は d を書かない) */
static inline void x_alu_mr(struct as *a, int w, int op, struct opd d, int s)
{
	x_op(a, w, (u32)op << 3 | 1, s, d, 0);
}
static void x_alui(struct as *a, int w, int op, struct opd d, i32 imm)
{
	if (imm == (i8)imm) {
		x_op(a, w, 0x83, op, d, 1);
		e8(a, (u8)imm);
	} else {
		x_op(a, w, 0x81, op, d, 4);
		e32(a, (u32)imm);
	}
}
static inline void x_test(struct as *a, int w, int r, int s)
{
	x_op(a, w, 0x85, r, R(s), 0);
}
/* シフト。op: 0 rol、1 ror、4 shl、5 shr、7 sar */
static inline void x_shi(struct as *a, int w, int op, int d, unsigned n)
{
	x_op(a, w, 0xc1, op, R(d), 1);
	e8(a, n);
}
static inline void x_jmps(struct as *a, const u8 *to) /* 共通の部分へ */
{
	e8(a, 0xe9);
	e_srel(a, to, 0);
}
static inline void x_calls(struct as *a, const u8 *to)
{
	e8(a, 0xe8);
	e_srel(a, to, 0);
}
/* 短い前向きの jcc (cc < 0 なら jmp)。返したものを x_here に渡す */
static inline u8 *x_jshort(struct as *a, int cc)
{
	e8(a, cc < 0 ? 0xeb : 0x70 | cc);
	e8(a, 0);
	return a->p;
}
static inline void x_here(struct as *a, u8 *from)
{
	if (a->p - from > 127)
		a->over = 2; /* 届かない (作りの誤り。jit.c が止める) */
	from[-1] = (u8)(a->p - from);
}
static void x_nop(struct as *a, unsigned n)
{
	static const u8 nops[9][9] = {{0x90}, {0x66, 0x90}, {0x0f, 0x1f, 0}, {0x0f, 0x1f, 0x40, 0}, {0x0f, 0x1f, 0x44, 0, 0}, {0x66, 0x0f, 0x1f, 0x44, 0, 0},
		{0x0f, 0x1f, 0x80, 0, 0, 0, 0}, {0x0f, 0x1f, 0x84, 0, 0, 0, 0, 0}, {0x66, 0x0f, 0x1f, 0x84, 0, 0, 0, 0, 0}};
	while (n) {
		unsigned k = n > 9 ? 9 : n;
		memcpy(a->p, nops[k - 1], k);
		a->p += k;
		n -= k;
	}
}
