/*
 * SPDX-License-Identifier: MIT
 *
 * ydkd-xnu: %gs を使う命令と sidt の書き換え方 (gstramp.h)。hostfs.c がパッチを作るときと、差分試験 (tests/gstramp) が
 * 使う。internal/design/x1-plan.md の「2: %gs のトランポリン」と「レビューの反映」の P0-1、「sidt のトランポリン」。
 */
#include <stdint.h>
#include <string.h>
#include "gstramp.h"

/*
 * --- %gs を使う命令 ---
 *
 * 書き換えるのは「x86dec が見つけ、opcode が分かっていて、メモリの operand を持つ」ものと、強い並び (65 [REX] op ModRM SIB=25
 * disp32: 絶対番地。デコーダーと関係なく探す) の和 (exp/e10-gs-scan で objdump とも突き合わせた)。
 */
struct gsinsn {
	int len;
	uint8_t pfx[4];
	int npfx;    /* 0x65 以外の接頭辞 */
	int at65;    /* 0x65 の位置 */
	uint8_t rex; /* 0 なら無し */
	uint8_t op[2];
	int nop;
	int mod, reg, rm;
	int has_sib, scale;
	int base;  /* 元の base のレジスター (0〜15)、無ければ -1 */
	int index; /* 元の index のレジスター、無ければ -1 */
	int regop; /* ModRM の reg が GPR の operand か (グループの命令では opcode の続き、SSE では XMM) */
	int xmm;   /* ModRM の reg が XMM (SSE の mov) */
	int disp_at, disp_size;
	int imm_at, nimm;
};

int gs_is_prefix(uint8_t b)
{
	return b == 0x66 || b == 0x67 || b == 0xf0 || b == 0xf2 || b == 0xf3 || b == 0x2e || b == 0x36 || b == 0x3e ||
	       b == 0x26 || b == 0x64 || b == 0x65;
}

/* 書き換えられる %gs の命令なら 0。そうでなければ -1 */
static int gs_parse(const uint8_t *p, int len, struct gsinsn *g)
{
	memset(g, 0, sizeof *g);
	g->len = len;
	g->at65 = -1;
	int i = 0;
	while (i < len && gs_is_prefix(p[i])) {
		if (p[i] == 0x65) {
			if (g->at65 >= 0)
				return -1;
			g->at65 = i;
		} else if (p[i] == 0x64 || p[i] == 0x67 || g->npfx == 4) {
			return -1;
		} else {
			g->pfx[g->npfx++] = p[i];
		}
		i++;
	}
	if (g->at65 < 0 || i >= len)
		return -1;
	if ((p[i] & 0xf0) == 0x40)
		g->rex = p[i++];
	if (i >= len)
		return -1;
	uint8_t op = p[i++];
	g->op[g->nop++] = op;
	int group = 0, ok = 0, sse = 0;
	if (op == 0x0f) {
		if (i >= len)
			return -1;
		uint8_t o2 = p[i++];
		g->op[g->nop++] = o2;
		ok = o2 == 0xb6 || o2 == 0xb7 || o2 == 0xbe || o2 == 0xbf || o2 == 0xaf;
		/*
		 * XMM とメモリの間で写すだけの SSE の命令 (共有キャッシュに %gs:0xa0 の movaps / movdqa / movq が 54 個)。
		 * 必須の接頭辞 (66 / f2 / f3) は 1 個だけ、opcode ごとに決まったものに限る。reg は XMM なので GPR の
		 * operand ではない (S と重ならない)。GS_GENERIC だけ
		 */
		uint8_t mp = g->npfx == 1 ? g->pfx[0] : 0;
		if (g->npfx <= 1) {
			if (o2 == 0x10 || o2 == 0x11) /* movups / movupd / movsd / movss */
				sse = mp == 0 || mp == 0x66 || mp == 0xf2 || mp == 0xf3;
			else if (o2 == 0x28 || o2 == 0x29) /* movaps / movapd */
				sse = mp == 0 || mp == 0x66;
			else if (o2 == 0x6f || o2 == 0x7f) /* movdqa / movdqu */
				sse = mp == 0x66 || mp == 0xf3;
			else if (o2 == 0x7e) /* movq m64,xmm */
				sse = mp == 0xf3;
			else if (o2 == 0xd6) /* movq xmm,m64 */
				sse = mp == 0x66;
		}
		ok |= sse;
		g->xmm = sse;
	} else {
		static const uint8_t plain[] = {0x8b, 0x89, 0x8a, 0x88, 0x3b, 0x39, 0x3a, 0x38, 0x33, 0x31, 0x32, 0x30,
						0x03, 0x01, 0x02, 0x00, 0x2b, 0x29, 0x2a, 0x28, 0x0b, 0x09, 0x0a, 0x08,
						0x23, 0x21, 0x22, 0x20, 0x13, 0x11, 0x1b, 0x19, 0x85, 0x84, 0x63, 0x87, 0x86};
		static const uint8_t grp[] = {0xc7, 0xc6, 0xf6, 0xf7, 0x83, 0x81, 0x80, 0xff, 0xfe};
		for (size_t k = 0; k < sizeof plain; k++)
			ok |= op == plain[k];
		for (size_t k = 0; k < sizeof grp; k++)
			if (op == grp[k])
				ok = group = 1;
	}
	if (!ok || i >= len)
		return -1;
	uint8_t modrm = p[i++];
	g->mod = modrm >> 6;
	g->reg = ((modrm >> 3) & 7) | ((g->rex & 4) ? 8 : 0);
	g->rm = modrm & 7;
	g->regop = !group && !sse;
	if (g->mod == 3)
		return -1; /* メモリの operand が無い */
	if (op == 0xff && ((modrm >> 3) & 7) >= 2)
		return -1; /* call / jmp / push [mem]: トランポリンからは真似られない */
	if (op == 0xc7 || op == 0xc6) {
		if ((modrm >> 3) & 7)
			return -1;
	}
	g->base = g->index = -1;
	if (g->rm == 4) {
		if (i >= len)
			return -1;
		uint8_t sib = p[i++];
		g->has_sib = 1;
		g->scale = sib >> 6;
		int idx = ((sib >> 3) & 7) | ((g->rex & 2) ? 8 : 0);
		if (idx != 4)
			g->index = idx;
		int b = sib & 7;
		if (b == 5 && g->mod == 0)
			g->disp_size = 4; /* base 無し */
		else
			g->base = b | ((g->rex & 1) ? 8 : 0);
	} else if (g->rm == 5 && g->mod == 0) {
		return -1; /* rip 相対 */
	} else {
		g->base = g->rm | ((g->rex & 1) ? 8 : 0);
	}
	if (g->mod == 1)
		g->disp_size = 1;
	else if (g->mod == 2)
		g->disp_size = 4;
	g->disp_at = i;
	i += g->disp_size;
	if (i > len)
		return -1;
	g->imm_at = i;
	g->nimm = len - i;
	if (g->base >= 0 && g->index >= 0)
		return -1; /* base と index の両方: トランポリンの番地の形に収まらない (int3 で真似る) */
	if (g->regop && g->reg == 4)
		return -1; /* rsp を operand にする (トランポリンの中では rsp が違う) */
	return 0;
}

/* 元の命令から 0x65 を除き、メモリの operand を [S + disp (+ index*scale)] にした命令を out に書く。長さを返す */
static int gs_reencode(const uint8_t *p, const struct gsinsn *g, int S, uint8_t *out)
{
	int n = 0;
	for (int k = 0; k < g->npfx; k++)
		out[n++] = g->pfx[k];
	int idx, scale, mod;
	if (g->base < 0) {
		idx = g->index; /* 絶対番地 (+ index*scale) */
		scale = g->scale;
		mod = 2;
	} else {
		idx = g->base; /* [base + disp] → [S + base*1 + disp] */
		scale = 0;
		mod = g->mod;
	}
	uint8_t rex = (g->rex & 0x0c) | (idx >= 8 ? 2 : 0) | (S >= 8 ? 1 : 0);
	if (g->rex || rex)
		out[n++] = 0x40 | rex;
	for (int k = 0; k < g->nop; k++)
		out[n++] = g->op[k];
	out[n++] = (uint8_t)((mod << 6) | ((g->reg & 7) << 3) | 4);
	out[n++] = (uint8_t)((scale << 6) | ((idx < 0 ? 4 : (idx & 7)) << 3) | (S & 7));
	if (g->base < 0) {
		memcpy(out + n, p + g->disp_at, 4);
		n += 4;
	} else {
		memcpy(out + n, p + g->disp_at, g->disp_size);
		n += g->disp_size;
	}
	memcpy(out + n, p + g->imm_at, g->nimm);
	n += g->nimm;
	return n;
}

/* mov %gs:YDK_TSD_TEB_OFF, S */
static int load_tsd_base(int S, uint8_t *out)
{
	out[0] = 0x65;
	out[1] = (uint8_t)(0x48 | (S >= 8 ? 4 : 0));
	out[2] = 0x8b;
	out[3] = (uint8_t)(0x04 | ((S & 7) << 3));
	out[4] = 0x25;
	uint32_t d = YDK_TSD_TEB_OFF;
	memcpy(out + 5, &d, 4);
	return 9;
}

/* 強い並びの %gs の命令 (絶対番地): 長さ。違えば 0 */
int gs_strong(const uint8_t *p, size_t n, size_t o)
{
	size_t i = o;
	if (i >= n || p[i] != 0x65)
		return 0;
	i++;
	if (i < n && (p[i] & 0xf0) == 0x40)
		i++;
	if (i + 3 > n)
		return 0;
	uint8_t op = p[i], modrm = p[i + 1], sib = p[i + 2];
	if ((modrm & 0xc7) != 0x04 || sib != 0x25)
		return 0;
	int imm = 0;
	switch (op) {
	case 0x8b: case 0x89: case 0x3b: case 0x39: case 0x33: case 0x85:
		break;
	case 0xc7:
	case 0x81:
		imm = 4;
		break;
	case 0x83:
		imm = 1;
		break;
	default:
		return 0;
	}
	if (op == 0xc7 && ((modrm >> 3) & 7))
		return 0;
	size_t len = (i - o) + 3 + 4 + (size_t)imm;
	return o + len <= n ? (int)len : 0;
}


/* int3 で真似られる形 (カーネルの user_ydk.c が真似る): 先頭が 0x65 の mov / cmp で、メモリの operand を持つもの */
int gs_int3_ok(const uint8_t *p, int len)
{
	struct gsinsn h;
	if (p[0] == 0x65 && gs_parse(p, len, &h) == 0 && h.npfx == 0 &&
	    (h.op[0] == 0x8b || h.op[0] == 0x89 || h.op[0] == 0xc7 || h.op[0] == 0x3b || h.op[0] == 0x39))
		return 1;
	/* mov %gs:(R),R (base と index の両方を持つ形も含む) */
	return p[0] == 0x65 && len <= 4 && len >= 3 && (p[1] & 0xf0) == 0x40 && p[2] == 0x8b;
}

/*
 * TSD を読み書きする形か: 絶対番地 (添字つきも) で変位が [GS_TSD_DISP_MIN, GS_TSD_DISP_MAX)、または base (と添字) だけで
 * 変位なし。段取り 3 の監査で、共有キャッシュの関数の先頭から制御の流れで届く %gs の命令はすべてこの形だった
 * (変位は -0x30〜0x738)。外れるもの (rbp+disp など) は難読化されたコードの間接の jmp の後ろの屑で、書き換えると
 * その後ろの本物の命令を壊す
 */
int gs_tsd_shaped(const uint8_t *p, int len)
{
	struct gsinsn g;
	if (gs_parse(p, len, &g) == 0) {
		if (g.base < 0) {
			int32_t d;
			memcpy(&d, p + g.disp_at, 4);
			return d >= GS_TSD_DISP_MIN && d < GS_TSD_DISP_MAX;
		}
		return g.disp_size == 0;
	}
	/* int3 で真似る mov %gs:(R),R (65 REX 8b ModRM の 4 バイト): mod が 0 で、SIB も rip 相対もない */
	return len == 4 && p[0] == 0x65 && (p[1] & 0xf0) == 0x40 && p[2] == 0x8b && (p[3] >> 6) == 0 && (p[3] & 7) != 4 &&
	       (p[3] & 7) != 5;
}

static int gs_plan_core(const uint8_t *p, int len, uint8_t *t, int *tlen, int short_ok)
{
	struct gsinsn g;
	*tlen = 0;
	/*
	 * base が rsp (SIB の base 100、REX.B 無し) の形はトランポリンにしない。作り直した operand では元の base が SIB の
	 * index に移るが、index の 100 は「index 無し」なので rsp が落ちる。GS_GENERIC では rsp もずれている
	 * (差分試験で見つけた: 65 48 8b 44 24 08 の mov %gs:8(%rsp),%rax。キャッシュには無い)。mov / cmp なら GS_INT3 に
	 * なり、カーネルの真似 (src/xnu-arch/user_ydk.c) は base 4 に保存したユーザーの rsp を使う。int3 は元のサイトに
	 * あるので、その rsp は元の命令が見る rsp と同じで正しい
	 */
	if (gs_parse(p, len, &g) != 0 || (len < 5 && !short_ok) || g.base == 4)
		return gs_int3_ok(p, len) ? GS_INT3 : GS_UNSUPPORTED;
	/* 速い形は汎用レジスターへの読み (8b、63、0f b6 b7 be bf) だけ (SSE の 0f 28 などを入れない) */
	int compact = (g.op[0] == 0x8b || g.op[0] == 0x63 ||
		       (g.op[0] == 0x0f && (g.op[1] == 0xb6 || g.op[1] == 0xb7 || g.op[1] == 0xbe || g.op[1] == 0xbf))) &&
		      g.npfx == 0 && !g.xmm &&
		      (g.reg & 7) != 4 && (g.reg & 7) != 5 && g.reg != (g.base >= 0 ? g.base : g.index);
	uint8_t ins[24];
	int n = 0;
	if (compact) {
		n += load_tsd_base(g.reg, t + n);
		n += gs_reencode(p, &g, g.reg, t + n);
		*tlen = n;
		return GS_COMPACT;
	}
	static const int cand[] = {3, 6, 7, 1, 0, 2};
	int implicit = (g.op[0] == 0xf6 || g.op[0] == 0xf7) && ((g.reg & 7) >= 4);
	/*
	 * 8 ビットの命令 (表の偶数の 1 バイトの opcode) で REX が無いと、reg の 4〜7 は ah ch dh bh (rax rcx rdx rbx の
	 * 8〜15 ビット)。S と重ねると pop S で結果が消える (差分試験で見つけた: 65 8a 3c 25 .. の mov %gs:N,%bh)
	 */
	int hibyte = g.regop && g.nop == 1 && !(g.op[0] & 1) && !g.rex && g.reg >= 4 ? g.reg - 4 : -1;
	int S = -1;
	for (int k = 0; k < 6 && S < 0; k++) {
		int r = cand[k];
		if ((g.regop && r == g.reg) || r == hibyte || r == g.base || r == g.index || (implicit && (r == 0 || r == 2)))
			continue;
		S = r;
	}
	if (S < 0)
		return gs_int3_ok(p, len) ? GS_INT3 : GS_UNSUPPORTED;
	static const uint8_t lea_down[] = {0x48, 0x8d, 0x64, 0x24, 0x80};
	static const uint8_t lea_up[] = {0x48, 0x8d, 0xa4, 0x24, 0x80, 0x00, 0x00, 0x00};
	memcpy(t + n, lea_down, 5);
	n += 5;
	t[n++] = (uint8_t)(0x50 + S);
	n += load_tsd_base(S, t + n);
	int m = gs_reencode(p, &g, S, ins);
	memcpy(t + n, ins, (size_t)m);
	n += m;
	t[n++] = (uint8_t)(0x58 + S);
	memcpy(t + n, lea_up, 8);
	n += 8;
	*tlen = n;
	return GS_GENERIC;
}

int gs_plan(const uint8_t *p, int len, uint8_t *t, int *tlen)
{
	return gs_plan_core(p, len, t, tlen, 0);
}

int gs_plan_short(const uint8_t *p, int len, uint8_t *t, int *tlen)
{
	int k = gs_plan_core(p, len, t, tlen, 1);
	return k == GS_COMPACT || k == GS_GENERIC ? k : GS_UNSUPPORTED;
}

/* --- sidt --- */

struct sidtop {
	int mod, rm, has_sib, nobase; /* nobase: SIB の base が 101 で mod が 0 (disp32 だけ) */
	uint8_t sib;
	int base, index; /* -1 なら無し (REX が無いので 0〜7) */
	int64_t disp;
};

static int sidt_parse(const uint8_t *p, int len, struct sidtop *s)
{
	memset(s, 0, sizeof *s);
	if (len < 3 || p[0] != 0x0f || p[1] != 0x01)
		return -1;
	uint8_t m = p[2];
	s->mod = m >> 6;
	s->rm = m & 7;
	if (s->mod == 3 || ((m >> 3) & 7) != 1)
		return -1;
	int i = 3;
	s->base = s->index = -1;
	if (s->rm == 4) {
		if (i >= len)
			return -1;
		s->sib = p[i++];
		s->has_sib = 1;
		if (((s->sib >> 3) & 7) != 4)
			s->index = (s->sib >> 3) & 7;
		if ((s->sib & 7) == 5 && s->mod == 0)
			s->nobase = 1;
		else
			s->base = s->sib & 7;
	} else if (s->rm == 5 && s->mod == 0) {
		return -1; /* rip 相対 (トランポリンに写すと番地が変わる。キャッシュに無い) */
	} else {
		s->base = s->rm;
	}
	int ds = s->mod == 1 ? 1 : (s->mod == 2 || s->nobase) ? 4 : 0;
	if (i + ds != len)
		return -1;
	if (ds == 1) {
		s->disp = (int8_t)p[i];
	} else if (ds == 4) {
		int32_t d;
		memcpy(&d, p + i, 4);
		s->disp = d;
	}
	return 0;
}

/*
 * movw $SIDT_LIMIT, d(EA); movl $base の下 32 ビット, d+2(EA); movl $base の上 32 ビット, d+6(EA)。EA の形 (base、
 * SIB) は元のまま、変位だけ足す (base があれば disp8 か disp32、無ければ disp32)。mov の即値はフラグを変えない
 */
int sidt_plan(const uint8_t *p, int len, uint8_t *t)
{
	struct sidtop s;
	if (sidt_parse(p, len, &s) != 0 || s.disp + 6 > INT32_MAX)
		return -1;
	int mod = s.nobase ? 0 : (s.disp >= -128 && s.disp + 6 <= 127) ? 1 : 2;
	static const struct {
		int off, size;
		uint32_t imm;
	} st[3] = {{0, 2, SIDT_LIMIT}, {2, 4, (uint32_t)SIDT_BASE}, {6, 4, (uint32_t)(SIDT_BASE >> 32)}};
	int n = 0;
	for (int k = 0; k < 3; k++) {
		if (st[k].size == 2)
			t[n++] = 0x66;
		t[n++] = 0xc7;
		t[n++] = (uint8_t)((mod << 6) | s.rm);
		if (s.has_sib)
			t[n++] = s.sib;
		int32_t d = (int32_t)(s.disp + st[k].off);
		if (mod == 1) {
			t[n++] = (uint8_t)(int8_t)d;
		} else {
			memcpy(t + n, &d, 4);
			n += 4;
		}
		memcpy(t + n, &st[k].imm, (size_t)st[k].size);
		n += st[k].size;
	}
	return n;
}

int sidt_stack_shaped(const uint8_t *p, int len)
{
	struct sidtop s;
	return sidt_parse(p, len, &s) == 0 && s.index < 0 && (s.base == 4 || s.base == 5);
}
