/*
 * SPDX-License-Identifier: MIT
 *
 * arm64 → x86_64 の JIT (jit.h、internal/design/arm64.md の段 5)。
 *
 * - 変換の単位はブロック: 1 つの入口から、戻らない分岐か 4 KB のページの終わりまで。条件分岐と BL の後も続ける。変換の結果はページの
 *   中身だけで決まる (ページの番地は REL_PC の所に後から足せる)。なので、そのまま AOT のファイルに取っておける
 * - ゲストのレジスタは、よく使う 11 本と V の 12 本をいつも同じホストのレジスタに置き、残りは struct a64_cpu の中 (rbp から)。
 *   ブロックの間で並べ替えが要らず、フォルトの時はどの命令でもすぐ元の形に戻せる。rax、rcx、rdx、xmm12〜15 は作業用
 * - NZCV は、できるだけ EFLAGS に置いたまま使う。EFLAGS を壊す前に、後で要る時だけ jf に書く
 * - BL と RET は call と ret にする (CPU の戻り先の予測が効く)。call の前にゲストの戻り番地を積み、RET で比べ、違えば表を引く。
 *   積みすぎたら全部捨てる (ゲストの戻り先は x30 にあるので、捨てても正しい)
 * - 変換しない命令は、レジスタを全部 cpu に書いてインタプリタ (a64_step) に渡す。浮動小数点で NaN が出た時もそうする
 * - コードの置き場は使い回さない。使い切ったら、新しいコードはインタプリタで走る
 */
#include "jit_int.h"
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <x86intrin.h>
#include <cpuid.h>

#define BITS(v, hi, lo) (((v) >> (lo)) & ((1u << ((hi) - (lo) + 1)) - 1))
#define BIT(v, n) (((v) >> (n)) & 1u)
#define RAS_BYTES (32 * 1024)

SRWLOCK jit_lock = SRWLOCK_INIT;
u8 *jit_base, *jit_ptr, *jit_end, *jit_stubs_end;
static u8 *jit_commit;
struct jpage *jit_pages;
int jit_feat;
struct a64_jstat a64_jstat;
int a64_jit_count;
u32 a64_jit_lo = 0, a64_jit_hi = 65536;
static struct a64_jthr *threads;

#define FEAT_GFNI 1
#define FEAT_SHA 2
#define FEAT_AES 4
#define FEAT_CLMUL 8

/* 共通の部分 (置き場の頭) の中の番地 */
static u8 *S_enter, *S_interp, *S_interpf, *S_link, *S_miss, *S_retmiss, *S_stop, *S_svc, *S_tbi;

/* --- 帳簿 --- */
#define META_RESERVE ((size_t)1 << 30)
static u8 *meta_base, *meta_ptr, *meta_commit, *meta_keep;
void *jit_meta(size_t n)
{
	n = (n + 15) & ~(size_t)15;
	if (meta_ptr + n > meta_base + META_RESERVE)
		return NULL;
	if (meta_ptr + n > meta_commit) {
		size_t k = ((size_t)(meta_ptr + n - meta_commit) + 0x3ffff) & ~(size_t)0x3ffff;
		if (!VirtualAlloc(meta_commit, k, MEM_COMMIT, PAGE_READWRITE))
			return NULL;
		meta_commit += k;
	}
	void *r = meta_ptr;
	meta_ptr += n;
	return r;
}
int jit_room(size_t n)
{
	if (jit_ptr + n > jit_end)
		return 0;
	if (jit_ptr + n > jit_commit) {
		size_t k = ((size_t)(jit_ptr + n - jit_commit) + 0x3ffff) & ~(size_t)0x3ffff;
		if (jit_commit + k > jit_end)
			k = (size_t)(jit_end - jit_commit);
		if (!VirtualAlloc(jit_commit, k, MEM_COMMIT, PAGE_EXECUTE_READWRITE))
			return 0;
		jit_commit += k;
	}
	return 1;
}

#define ENT_N (1u << 16)
#define PG_N (1u << 12)
/* x86_64 のプロセスの ydkproc を太らせないように、大きい表は JIT を始める時に取る */
static struct jent **ents;
static struct jpage **pgs;
struct tr;
static struct tr *trp;
static struct note {
	u32 key, insn;
	u64 n;
} *note;
static inline u32 hent(u64 pc)
{
	return (u32)((pc >> 2) * 0x9e3779b97f4a7c15ull >> 48);
}
static struct jent *ent_find(u64 pc)
{
	for (struct jent *e = ents[hent(pc)]; e; e = e->next)
		if (e->pc == pc)
			return e;
	return NULL;
}
/* 変換したページのある 2 MB の印 (番地の下の方だけで引く。消さない)。mmap や munmap のたびに全部のページを見ないために */
#define REG_N 65536
static volatile u8 regs[REG_N];
static int reg_maybe(u64 lo, u64 hi)
{
	if ((hi - lo) >> 21 >= REG_N)
		return 1;
	for (u64 r = lo >> 21; r <= (hi - 1) >> 21; r++)
		if (regs[r & (REG_N - 1)])
			return 1;
	return 0;
}
struct jpage *jit_page(u64 base, int make)
{
	struct jpage **h = &pgs[(base >> 12) * 0x9e3779b97f4a7c15ull >> 52];
	for (struct jpage *p = *h; p; p = p->next)
		if (p->base == base)
			return p;
	struct jpage *p = make ? jit_meta(sizeof *p) : NULL;
	if (!p)
		return NULL;
	*p = (struct jpage){.base = base, .next = *h, .all = jit_pages};
	*h = jit_pages = p;
	regs[base >> 21 & (REG_N - 1)] = 1;
	return p;
}

/* ブロックの一覧 (コードの番地の順)。フォルトの時は錠なしで引く */
#define BLK_MAX ((size_t)4 << 20)
static struct jblk **blks;
static size_t nblk, blk_commit;
static struct jblk *blk_at(const u8 *host)
{
	size_t lo = 0, hi = __atomic_load_n(&nblk, __ATOMIC_ACQUIRE);
	while (lo < hi) {
		size_t m = (lo + hi) / 2;
		if (blks[m]->host <= host)
			lo = m + 1;
		else
			hi = m;
	}
	struct jblk *b = lo ? blks[lo - 1] : NULL;
	return b && host < b->host + b->size ? b : NULL;
}

static void patch32(u8 *at, u32 v)
{
	__atomic_store_n((u32 *)(void *)at, v, __ATOMIC_RELEASE); /* 64 バイトの行をまたがない所に置いてある */
}
static void link_to(struct jlink *l, struct jent *e)
{
	u8 *site = l->from->host + l->site;
	l->to = e->b;
	l->in_next = e->b->in;
	e->b->in = l;
	patch32(site, (u32)(e->host - (site + 4)));
	a64_jstat.links++;
}
static void unlink_site(struct jlink *l)
{
	u8 *site = l->from->host + l->site;
	patch32(site, (u32)(l->from->host + l->stub - (site + 4)));
	l->to = NULL;
}
void jit_pristine(const struct jblk *b, u8 *out)
{
	memcpy(out, b->host, b->size);
	for (int k = 0; k < b->nlink; k++) {
		u32 v = b->link[k].stub - (b->link[k].site + 4);
		memcpy(out + b->link[k].site, &v, 4);
	}
}
void jit_publish(struct jblk *b)
{
	for (int k = 0; k < b->nent; k++) {
		u64 pc = b->pc + 4ull * b->ent[k].idx;
		if (ent_find(pc))
			continue;
		struct jent *e = jit_meta(sizeof *e);
		if (!e)
			break;
		struct jent **h = &ents[hent(pc)];
		*e = (struct jent){.pc = pc, .host = b->host + b->ent[k].off, .b = b, .next = *h};
		*h = e;
	}
	if ((nblk + 1) * sizeof *blks > blk_commit) {
		VirtualAlloc((u8 *)blks + blk_commit, 0x10000, MEM_COMMIT, PAGE_READWRITE);
		blk_commit += 0x10000;
	}
	blks[nblk] = b;
	__atomic_store_n(&nblk, nblk + 1, __ATOMIC_RELEASE);
	struct jpage *pg = jit_page(b->pc & ~0xfffull, 1);
	if (pg) {
		b->page_next = pg->first;
		pg->first = b;
		pg->nblk++;
		pg->fresh += !b->from_aot;
	}
	for (int k = 0; k < b->nlink; k++) {
		struct jent *e = ent_find(b->link[k].target);
		if (e)
			link_to(&b->link[k], e);
	}
	a64_jstat.blocks++;
	a64_jstat.insns += b->n;
	a64_jstat.code += b->size;
}

void jit_relink(struct jblk *b, u32 n)
{
	for (u32 i = 0; i < n; i++)
		for (int k = 0; k < b[i].nlink; k++) {
			struct jent *e = b[i].link[k].to ? NULL : ent_find(b[i].link[k].target);
			if (e)
				link_to(&b[i].link[k], e);
		}
}
int jit_has(u64 pc)
{
	return ent_find(pc) != NULL;
}

static void thr_flush(void)
{
	for (struct a64_jthr *j = threads; j; j = j->next)
		for (int k = 0; k < A64_JC_N; k++)
			__atomic_store_n(&j->jc[k].pc, 1, __ATOMIC_RELAXED);
}
/* b の入口だけを、飛び先の控えから消す */
static void thr_forget(const struct jblk *b)
{
	for (struct a64_jthr *j = threads; j; j = j->next)
		for (int k = 0; k < b->nent; k++) {
			u64 pc = b->pc + 4ull * b->ent[k].idx;
			if (__atomic_load_n(&j->jc[pc >> 2 & (A64_JC_N - 1)].pc, __ATOMIC_RELAXED) == pc)
				__atomic_store_n(&j->jc[pc >> 2 & (A64_JC_N - 1)].pc, 1, __ATOMIC_RELAXED);
		}
}
/*
 * 使い回し (a64_jit_rewind) で戻る所: 前もって入れ終えた時 (a64_jit_mark) の置き場の先。ここより前は、ゲストのものを含まない
 * (共有キャッシュの変換だけ)。前の分を消すか変えるかしたら broken を立て、戻る時に全部捨てる
 */
static struct {
	u8 *code, *meta;
	size_t nblk;
	struct a64_jstat st;
	int broken;
} keep0;
static u32 find_since; /* find: 前に AOT に書いた時の数 */

static void blk_kill(struct jblk *b)
{
	b->dead = 1;
	keep0.broken |= b->host < keep0.code;
	for (int k = 0; k < b->nent; k++) {
		u64 pc = b->pc + 4ull * b->ent[k].idx;
		for (struct jent **h = &ents[hent(pc)]; *h; h = &(*h)->next)
			if ((*h)->pc == pc && (*h)->b == b) {
				*h = (*h)->next;
				break;
			}
	}
	for (struct jlink *l = b->in; l; l = l->in_next)
		unlink_site(l);
	b->in = NULL;
	for (int k = 0; k < b->nlink; k++) {
		struct jlink *l = &b->link[k];
		if (!l->to)
			continue;
		for (struct jlink **h = &l->to->in; *h; h = &(*h)->in_next)
			if (*h == l) {
				*h = l->in_next;
				break;
			}
		unlink_site(l);
	}
	/* BL から戻る所 (lea 8(%rsp),%rsp の 5 バイト) を、外へ出る jmp に替える。古いコードの続きへ ret で戻らせない */
	for (int k = 0; k < b->nland; k++) {
		if (!jit_room(64))
			break;
		u8 *at = b->host + b->land[k].off, *s = jit_ptr;
		static const u8 lea[5] = {0x48, 0x8d, 0x64, 0x24, 0x08};
		memcpy(s, lea, 5);
		s[5] = 0x48;
		s[6] = 0xb8; /* mov $pc, %rax */
		u64 pc = b->pc + 4ull * b->land[k].idx;
		memcpy(s + 7, &pc, 8);
		s[15] = 0xe9;
		u32 d = (u32)(S_miss - (s + 20));
		memcpy(s + 16, &d, 4);
		jit_ptr += 32;
		union {
			u64 q;
			u8 b[8];
		} v;
		u8 *al = (u8 *)((uintptr_t)at & ~(uintptr_t)7);
		v.q = *(u64 *)(void *)al;
		d = (u32)(s - (at + 5));
		v.b[at - al] = 0xe9;
		memcpy(v.b + (at - al) + 1, &d, 4);
		__atomic_store_n((u64 *)(void *)al, v.q, __ATOMIC_SEQ_CST);
	}
}
void a64_jit_inval(u64 va, u64 len)
{
	if (!jit_base || !len)
		return;
	u64 lo = va & ~0xfffull, hi = (va + len + 0xfff) & ~0xfffull;
	int any = 0, excl = 0;
	if (!reg_maybe(lo, hi))
		return;
	if (a64_hot_state == 1 && lo < a64_hot_hi && hi > a64_hot_lo && InterlockedCompareExchange(&a64_hot_state, 0, 1) == 1) {
		/* 確かめる前に、そこへ別のものが置かれた: 前もって入れたものは全部捨てる */
		lo = lo < a64_hot_lo ? lo : a64_hot_lo;
		hi = hi > a64_hot_hi ? hi : a64_hot_hi;
	}
	AcquireSRWLockShared(&jit_lock);
again:
	if (hi - lo <= 64 * 4096) {
		for (u64 a = lo; a < hi; a += 4096) {
			struct jpage *p = jit_page(a, 0);
			any |= p && (p->first || p->aot_tried);
		}
	} else {
		for (struct jpage *p = jit_pages; p && !any; p = p->all)
			any = p->base - lo < hi - lo && (p->first || p->aot_tried);
	}
	if (any && !excl) {
		ReleaseSRWLockShared(&jit_lock);
		AcquireSRWLockExclusive(&jit_lock);
		any = 0;
		excl = 1;
		goto again;
	}
	if (any) {
		int few = hi - lo <= 64 * 4096;
		u64 at = lo;
		for (struct jpage *p = few ? NULL : jit_pages; few ? at < hi : p != NULL; p = few ? p : p->all) {
			if (few) {
				p = jit_page(at, 0);
				at += 4096;
			}
			if (!p || p->base - lo >= hi - lo || !(p->first || p->aot_tried))
				continue;
			for (struct jblk *b = p->first; b; b = b->page_next)
				blk_kill(b);
			p->first = NULL;
			p->nblk = p->fresh = 0;
			p->aot_tried = p->aot_tried == 2 ? 2 : 0;
			p->bytes = NULL;
			p->hot = 0;
		}
		thr_flush();
		a64_jstat.invals++;
	}
	if (excl)
		ReleaseSRWLockExclusive(&jit_lock);
	else
		ReleaseSRWLockShared(&jit_lock);
}
/*
 * 実行時にコードを作るプログラムのページ (on_ic_ivau が印を付けた後): va からの 64 バイトに掛かるブロックだけを捨てる。1: 済んだ。
 * JavaScriptCore は小さいコードを同じページに続けて置き、行ごとに IC IVAU を出す。ページの変換を全部捨て、飛び先の控えも全部消していた時は、
 * 新しいスクリプトを続けて走らせると、JIT の無い時の 10 倍の時間がかかった (2026-12-17)
 */
static int inval_line(u64 va)
{
	AcquireSRWLockShared(&jit_lock);
	struct jpage *p = jit_page(va & ~0xfffull, 0);
	int mine = p && p->aot_tried == 2 && !p->bytes && !p->hot, any = 0;
#define HIT(b) ((b)->pc < va + 64 && (b)->pc + 4ull * (b)->n > va)
	for (const struct jblk *b = mine ? p->first : NULL; b && !any; b = b->page_next)
		any = HIT(b);
	ReleaseSRWLockShared(&jit_lock);
	if (!any)
		return mine;
	AcquireSRWLockExclusive(&jit_lock);
	mine = p->aot_tried == 2 && !p->bytes && !p->hot;
	for (struct jblk **h = &p->first; mine && *h;) { /* ページの帳簿は消えない (a64_jit_rewind はスレッドが 1 本の時だけ) */
		struct jblk *b = *h;
		if (!HIT(b)) {
			h = &b->page_next;
			continue;
		}
		*h = b->page_next;
		p->nblk--;
		p->fresh -= !b->from_aot;
		blk_kill(b);
		thr_forget(b);
	}
#undef HIT
	a64_jstat.invals++;
	ReleaseSRWLockExclusive(&jit_lock);
	return mine;
}
static void on_ic_ivau(struct a64_cpu *c, u64 va)
{
	(void)c;
	va &= ~63ull;
	if (inval_line(va))
		return;
	a64_jit_inval(va, 64);
	/* 自分でコードを書くプログラム (JavaScriptCore など) のページは、AOT に取っておかない */
	AcquireSRWLockExclusive(&jit_lock);
	struct jpage *p = jit_page(va & ~0xfffull, 1);
	if (p) {
		p->aot_tried = 2;
		p->bytes = NULL;
	}
	ReleaseSRWLockExclusive(&jit_lock);
}

/* --- レジスタの置き場所 --- */
#define OFF_X(n) ((i32)(offsetof(struct a64_cpu, x) + 8 * (n))) /* 31 は SP (x の次に並んでいる) */
#define OFF_V(n) ((i32)(offsetof(struct a64_cpu, v) + 16 * (n)))
#define JO(f) ((i32)offsetof(struct a64_jthr, f))
_Static_assert(offsetof(struct a64_cpu, sp) == offsetof(struct a64_cpu, x) + 248, "sp");
static const signed char gmap[32] = {RDI, RSI, R8, R9, -1, -1, -1, -1, RBX, R10, R11, -1, -1, -1, -1, -1, -1, -1, -1, R14, R15, R12, -1, -1, -1, -1, -1, -1, -1, -1, -1, R13};
static const signed char vmap[32] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, -1, -1, -1, -1, -1, -1, 10, 11, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1};
#define SP 32 /* 命令の 31 番のうち、SP を指すもの */

/* EFLAGS の今の中身 */
enum {
	F_NONE, /* ゲストのフラグは無い (要るなら jf にある) */
	F_SUB,  /* CF は C の逆 */
	F_ADD,  /* CF は C */
	F_FPA,  /* ucomis a, b */
	F_FPB,  /* ucomis b, a */
};

#define MAXCOLD 128
struct tr {
	struct as a;
	const u32 *code; /* ブロックの頭の命令 */
	const u32 *page; /* ページの頭 */
	u64 pc0, pgbase;
	u32 n, k;        /* 命令の数、今の命令 */
	u8 cls[JIT_MAXI], live[JIT_MAXI + 1]; /* 命令のフラグの使い方、命令の前でフラグが要るか */
	int fl, saved, mk;
	u32 at[JIT_MAXI + 1]; /* 命令ごとのコードの位置 */
	u8 canon[JIT_MAXI];   /* そこを入口にできる */
	struct {
		u32 site;
		u64 target;
	} link[2 * JIT_MAXI + 4];
	u32 nlink;
	struct jpos land[JIT_MAXI];
	u32 nland;
	struct {
		u8 *from[3], *back; /* from: rel32 の後ろの番地 */
		int kind;
		u32 k;
		u64 pc;
	} cold[MAXCOLD];
	u32 ncold;
};
enum { COLD_INTERP, COLD_STOP, COLD_MISSCALL, COLD_RETMISS };

static inline u64 pc_of(const struct tr *t, u32 k)
{
	return t->pc0 + 4ull * k;
}
static struct opd G(unsigned n)
{
	unsigned i = n == SP ? 31 : n;
	return gmap[i] >= 0 ? R(gmap[i]) : Mem(RBP, OFF_X(i));
}
/* 値をレジスタで。31 は 0 */
static int greg(struct tr *t, unsigned n, int w, int scratch)
{
	if (n == 31) {
		x_movi(&t->a, scratch, 0);
		return scratch;
	}
	struct opd o = G(n);
	if (o.reg >= 0)
		return o.reg;
	x_mov(&t->a, w, scratch, o);
	return scratch;
}
static struct opd gopd(struct tr *t, unsigned n, int scratch)
{
	if (n == 31) {
		x_movi(&t->a, scratch, 0);
		return R(scratch);
	}
	return G(n);
}
static int dreg(unsigned n, int scratch)
{
	if (n == 31)
		return scratch;
	struct opd o = G(n);
	return o.reg >= 0 ? o.reg : scratch;
}
/* r の値を x[n] に。w が 0 なら下の 32 ビットだけ (上は 0) */
static void dput(struct tr *t, unsigned n, int w, int r)
{
	if (n == 31)
		return;
	struct opd o = G(n);
	if (o.reg >= 0) {
		if (o.reg != r)
			x_mov(&t->a, w, o.reg, R(r));
		return;
	}
	x_store(&t->a, W1, o, r);
}
/* 定数 */
static void dputi(struct tr *t, unsigned n, u64 v)
{
	if (n == 31)
		return;
	struct opd o = G(n);
	if (o.reg < 0 && (i64)v == (i32)v) {
		x_op(&t->a, W1, 0xc7, 0, o, 4);
		e32(&t->a, (u32)v);
		return;
	}
	int r = dreg(n, RAX);
	x_movi(&t->a, r, v);
	dput(t, n, W1, r);
}
static void dputpc(struct tr *t, unsigned n, u64 v)
{
	if (n == 31)
		return;
	int r = dreg(n, RAX);
	x_movpc(&t->a, r, v);
	dput(t, n, W1, r);
}

/* --- フラグ --- */
#define SETCC(a, cc, r) x_op(a, B8M, 0x0190 | (cc), 0, R(r), 0)
#define CMOV(a, w, cc, d, s) x_op(a, w, 0x0140 | (cc), d, s, 0)
/* EFLAGS のゲストのフラグを jf にも書く。EFLAGS の意味は変えない (CF の向きは引き算の形になる)。rax、rcx を使う */
static void fl_save(struct tr *t)
{
	struct as *a = &t->a;
	if (!t->fl || t->saved)
		return;
	if (t->fl == F_FPA || t->fl == F_FPB) {
		int b = t->fl == F_FPB;
		x_movi(a, RAX, b ? 0x8100 : 0);
		x_movi(a, RCX, b ? 0 : 0x8100);
		CMOV(a, 0, CC_B, RAX, R(RCX));
		x_movi(a, RCX, 0x4000);
		CMOV(a, 0, CC_E, RAX, R(RCX));
		x_movi(a, RCX, 1);
		CMOV(a, 0, CC_P, RAX, R(RCX));
	} else {
		if (t->fl == F_ADD) {
			e8(a, 0xf5); /* cmc */
			t->fl = F_SUB;
		}
		e8(a, 0x9f); /* lahf */
		SETCC(a, CC_O, RAX);
	}
	x_store(a, 0, Mem(RBP, JO(jf)), RAX);
	t->saved = 1;
}
static void fl_load(struct tr *t)
{
	struct as *a = &t->a;
	if (t->fl)
		return;
	x_mov(a, 0, RAX, Mem(RBP, JO(jf)));
	e8(a, 0x04); /* add $0x7f, %al: 1 なら OF */
	e8(a, 0x7f);
	e8(a, 0x9e); /* sahf */
	t->fl = F_SUB;
	t->saved = 1;
}
/* この命令は EFLAGS を壊す */
static void clob(struct tr *t)
{
	if (t->fl && t->live[t->k])
		fl_save(t);
	t->fl = F_NONE;
}
static void fl_set(struct tr *t, int kind)
{
	t->fl = kind;
	t->saved = 0;
}
/*
 * 条件 cond (AL と NV は呼ぶ前に除く) の x86 の条件。par: 1 なら「かつ PF でない」、2 なら「または PF」(比べたものが NaN の時)。
 * EFLAGS に無ければ読む (rax、rcx を使う)
 */
static int cc_of(struct tr *t, unsigned cond, int *par)
{
	static const u8 sub[16] = {CC_E, CC_NE, CC_AE, CC_B, CC_S, CC_NS, CC_O, CC_NO, CC_A, CC_BE, CC_GE, CC_L, CC_G, CC_LE, 0, 0};
	static const signed char fa[16] = {CC_E, CC_NE, -1, -1, -1, -1, CC_P, CC_NP, -1, -1, CC_AE, CC_B, CC_A, CC_BE, -1, -1};
	static const signed char fb[16] = {CC_E, CC_NE, CC_BE, CC_A, CC_A, CC_BE, CC_P, CC_NP, CC_B, CC_AE, -1, -1, -1, -1, -1, -1};
	*par = 0;
	if (t->fl == F_FPA || t->fl == F_FPB) {
		int cc = t->fl == F_FPA ? fa[cond] : fb[cond];
		if (cc >= 0) {
			*par = cond == 0 ? 1 : cond == 1 ? 2 : 0;
			return cc;
		}
		fl_save(t);
		t->fl = F_NONE;
	}
	fl_load(t);
	if (t->fl == F_ADD) {
		if (cond == 2)
			return CC_B;
		if (cond == 3)
			return CC_AE;
		if (cond == 8 || cond == 9) {
			e8(&t->a, 0xf5);
			t->fl = F_SUB;
		}
	}
	return sub[cond];
}

/* フラグの使い方: 1 読む、2 全部書く */
static int fl_class(u32 i)
{
	switch (BITS(i, 28, 24)) {
	case 0x11: return BIT(i, 29) ? 2 : 0;
	case 0x12: return !BIT(i, 23) && BITS(i, 30, 29) == 3 ? 2 : 0;
	case 0x0a: return BITS(i, 30, 29) == 3 ? 2 : 0;
	case 0x0b: return BIT(i, 29) ? 2 : 0;
	case 0x1a:
		switch (BITS(i, 23, 21)) {
		case 0: return BITS(i, 15, 10) ? 1 : 1 | (BIT(i, 29) ? 2 : 0);
		case 2: return 3;
		case 4: return 1;
		}
		return 0;
	case 0x14: return (i >> 24) == 0x54 || (i >> 24) == 0xd4 ? 1 : 0;
	case 0x15: {
		if (i >> 24 != 0xd5)
			return 0;
		if (BITS(i, 20, 5) == (3u << 14 | 3 << 11 | 4 << 7 | 2 << 3)) /* NZCV */
			return 1;
		return BITS(i, 20, 16) == 0 && BITS(i, 15, 12) == 4 ? 1 : 0; /* CFINV、XAFLAG、AXFLAG */
	}
	case 0x1e:
		if (BIT(i, 31) || !BIT(i, 21))
			return 0;
		if (BITS(i, 13, 10) == 8)
			return 2;
		if (BITS(i, 11, 10) == 1)
			return 3;
		if (BITS(i, 11, 10) == 3)
			return 1;
		return (i & 0xfffffc00) == 0x1e7e0000 ? 2 : 0; /* FJCVTZS */
	}
	return 0;
}
static int is_cond_branch(u32 i)
{
	return (i & 0xff000010) == 0x54000000 || (i & 0x7c000000) == 0x34000000; /* B.cond、CBZ / CBNZ / TBZ / TBNZ */
}
static u64 branch_target(u32 i, u64 pc)
{
	unsigned lo = (i & 0x7e000000) == 0x36000000 ? 14 : 19;
	if ((i & 0x7c000000) == 0x14000000)
		return pc + (u64)((i64)((u64)i << 38) >> 36);
	return pc + (u64)((i64)((u64)(i >> 5) << (64 - lo)) >> (64 - lo) << 2);
}
/* pc でフラグが要るか (分からなければ 1)。同じページの中だけを見る */
static int live_at(const struct tr *t, u64 pc, int depth)
{
	for (int n = 0; n < 24; n++, pc += 4) {
		if (pc - t->pgbase >= 4096)
			return 1;
		u32 i = t->page[(pc - t->pgbase) / 4];
		int c = fl_class(i);
		if (c & 1)
			return 1;
		if (c & 2)
			return 0;
		if (is_cond_branch(i)) {
			if (depth >= 2 || live_at(t, branch_target(i, pc), depth + 1))
				return 1;
			continue;
		}
		if ((i & 0xfc000000) == 0x14000000) { /* B */
			pc = branch_target(i, pc) - 4;
			continue;
		}
		/*
		 * 呼び出しと戻りでも残す: 手引きの決まりでは残らないが、コンパイラの括り出した関数 (cmp の後すぐ ret など) はフラグを
		 * 返したり受け取ったりする (共有キャッシュの Foundation に実際にある)
		 */
		if ((i & 0xfc000000) == 0x94000000 || i >> 25 == 0x6b || BITS(i, 28, 27) == 0)
			return 1;
	}
	return 1;
}

/* --- 出口 --- */
static u8 *link_site(struct tr *t, u64 target)
{
	struct as *a = &t->a;
	if (t->nlink < sizeof t->link / sizeof *t->link) {
		t->link[t->nlink].site = (u32)(a->p - a->start);
		t->link[t->nlink++].target = target;
	} else {
		a->over = 1;
	}
	e32(a, 0);
	return a->p;
}
/* つなぎ替えられる jmp / jcc / call。rel32 が 64 バイトの行をまたがないようにする */
static void x_link(struct tr *t, int cc, u64 target)
{
	struct as *a = &t->a;
	unsigned op = cc >= 0 ? 2 : 1, at = (unsigned)((uintptr_t)a->p + op) & 63;
	if (at > 60)
		x_nop(a, 64 - at);
	if (cc >= 0) {
		e8(a, 0x0f);
		e8(a, 0x80 | cc);
	} else {
		e8(a, 0xe9);
	}
	link_site(t, target);
}
static int cold(struct tr *t, int kind)
{
	if (t->ncold == MAXCOLD) {
		t->a.over = 1;
		return 0;
	}
	int c = (int)t->ncold++;
	memset(&t->cold[c], 0, sizeof t->cold[c]);
	t->cold[c].kind = kind;
	t->cold[c].k = t->k;
	t->cold[c].pc = pc_of(t, t->k);
	return c;
}
static void x_jcold(struct tr *t, int cc, int c)
{
	struct as *a = &t->a;
	if (cc >= 0) {
		e8(a, 0x0f);
		e8(a, 0x80 | cc);
	} else {
		e8(a, 0xe9);
	}
	e32(a, 0);
	for (int k = 0; k < 3; k++)
		if (!t->cold[c].from[k]) {
			t->cold[c].from[k] = a->p;
			return;
		}
	a->over = 1;
}
static void cold_back(struct tr *t, int c)
{
	t->cold[c].back = t->a.p;
}
/* target へ出る (フラグは、要るなら jf に)。後ろ向きなら止める頼みを見る */
static void exit_to(struct tr *t, u64 target)
{
	struct as *a = &t->a;
	if (t->fl && live_at(t, target, 0))
		fl_save(t);
	if (target <= pc_of(t, t->k)) {
		int c = cold(t, COLD_STOP);
		t->cold[c].pc = target;
		x_mov(a, W1, RAX, Mem(RBP, JO(stop)));
		x_alui(a, 0, A_CMP, Mem(RAX, 0), 0);
		x_jcold(t, CC_NE, c);
	}
	x_link(t, -1, target);
}
/* cc (par は cc_of の通り) なら target へ */
static void branch_if(struct tr *t, int cc, int par, u64 target)
{
	struct as *a = &t->a;
	int back = target <= pc_of(t, t->k);
	if (t->fl && live_at(t, target, 0)) {
		int f = t->fl;
		fl_save(t);
		if (f == F_ADD && (cc == CC_B || cc == CC_AE)) /* 向きが変わった */
			cc ^= 1;
	}
	if (!back) {
		if (par == 1) {
			u8 *s = x_jshort(a, CC_P);
			x_link(t, cc, target);
			x_here(a, s);
		} else {
			if (par == 2)
				x_link(t, CC_P, target);
			x_link(t, cc, target);
		}
		return;
	}
	u8 *s1 = NULL, *s2, *go = NULL;
	if (par == 1)
		s1 = x_jshort(a, CC_P);
	if (par == 2)
		go = x_jshort(a, CC_P);
	s2 = x_jshort(a, cc ^ 1);
	if (go)
		x_here(a, go);
	int c = cold(t, COLD_STOP);
	t->cold[c].pc = target;
	x_mov(a, W1, RAX, Mem(RBP, JO(stop)));
	x_alui(a, 0, A_CMP, Mem(RAX, 0), 0);
	x_jcold(t, CC_NE, c);
	x_link(t, -1, target);
	x_here(a, s2);
	if (s1)
		x_here(a, s1);
}

/* インタプリタに 1 命令を渡す */
static void do_interp(struct tr *t)
{
	if (t->live[t->k])
		fl_save(t);
	t->fl = F_NONE;
	x_movpc(&t->a, RAX, pc_of(t, t->k));
	x_calls(&t->a, t->cls[t->k] ? S_interpf : S_interp);
	t->saved = 1;
}

/* --- 整数 --- */
static void mask_reg(struct tr *t, int w, int d, int s, unsigned width, int tmp)
{
	struct as *a = &t->a;
	if (width == 8)
		x_op(a, B8M, 0x01b6, d, R(s), 0);
	else if (width == 16)
		x_op(a, 0, 0x01b7, d, R(s), 0);
	else if (width == 32)
		x_op(a, 0, 0x8b, d, R(s), 0);
	else if (width < 32) {
		x_op(a, 0, 0x8b, d, R(s), 0);
		x_alui(a, 0, A_AND, R(d), (i32)((1u << width) - 1));
	} else if (width < 64) {
		x_mov(a, W1, d, R(s));
		x_movi(a, tmp, (1ull << width) - 1);
		x_alu(a, W1, A_AND, d, R(tmp));
	} else {
		x_mov(a, w, d, R(s));
	}
}
static int dp_imm(struct tr *t, u32 i)
{
	struct as *a = &t->a;
	unsigned rd = BITS(i, 4, 0), rn = BITS(i, 9, 5);
	int w = (int)BIT(i, 31);
	u64 pc = pc_of(t, t->k);
	switch (BITS(i, 25, 23)) {
	case 0:
	case 1: {
		i64 imm = (i64)(((u64)BITS(i, 23, 5) << 2 | BITS(i, 30, 29)) << 43) >> 43;
		u64 v = w ? (pc & ~0xfffull) + ((u64)imm << 12) : pc + (u64)imm;
		/* ADRP + ADD は 1 つに */
		if (w && t->k + 1 < t->n && rd != 31) {
			u32 j = t->code[t->k + 1];
			if ((j & 0xffc00000) == 0x91000000 && BITS(j, 4, 0) == rd && BITS(j, 9, 5) == rd) {
				dputpc(t, rd, v + BITS(j, 21, 10));
				return 2;
			}
		}
		dputpc(t, rd, v);
		return 1;
	}
	case 2: {
		i32 imm = (i32)(BITS(i, 21, 10) << (BIT(i, 22) ? 12 : 0));
		int sub = (int)BIT(i, 30), s = (int)BIT(i, 29);
		unsigned n = rn == 31 ? SP : rn;
		if (!s) {
			unsigned d0 = rd == 31 ? SP : rd;
			int d = dreg(d0, RAX);
			struct opd o = G(n);
			if (o.reg < 0) {
				x_mov(a, w, d, o);
				o = R(d);
			}
			if (imm)
				x_lea(a, w, d, Mem(o.reg, sub ? -imm : imm));
			else if (d != o.reg || !w)
				x_op(a, w, 0x8b, d, o, 0);
			dput(t, d0, W1, d);
			return 1;
		}
		clob(t);
		if (rd == 31 && sub) {
			struct opd o = G(n);
			if (!imm && o.reg >= 0)
				x_test(a, w, o.reg, o.reg);
			else
				x_alui(a, w, A_CMP, o, imm);
		} else {
			int d = dreg(rd, RAX);
			x_mov(a, w, d, G(n));
			x_alui(a, w, sub ? A_SUB : A_ADD, R(d), imm);
			dput(t, rd, W1, d);
		}
		fl_set(t, sub ? F_SUB : F_ADD);
		return 1;
	}
	case 4: {
		u64 m;
		unsigned opc = BITS(i, 30, 29);
		if ((!w && BIT(i, 22)) || !a64_bitmask(BIT(i, 22), BITS(i, 15, 10), BITS(i, 21, 16), 1, &m, NULL))
			return 0;
		if (!w)
			m = (u32)m;
		unsigned d0 = opc != 3 && rd == 31 ? SP : rd;
		if (rn == 31 && opc != 3) {
			dputi(t, d0, opc == 0 ? 0 : m);
			return 1;
		}
		if (opc == 0 && (m == 0xff || m == 0xffff || m == 0xffffffff)) { /* フラグを変えない */
			int d = dreg(d0, RAX), s = greg(t, rn, 0, RAX);
			mask_reg(t, 0, d, s, m == 0xff ? 8 : m == 0xffff ? 16 : 32, RCX);
			dput(t, d0, W1, d);
			return 1;
		}
		clob(t);
		int fits = w ? (i64)m == (i32)m : 1;
		int op = opc == 1 ? A_OR : opc == 2 ? A_XOR : A_AND;
		if (opc == 0 && m == (u32)m && (i32)m >= 0)
			fits = 1;
		if (opc == 3 && rd == 31 && fits) {
			x_op(a, w, 0xf7, 0, gopd(t, rn, RAX), 4);
			e32(a, (u32)m);
		} else {
			int d = dreg(d0, RAX);
			if (!fits)
				x_movi(a, RCX, m);
			struct opd s = gopd(t, rn, RAX);
			x_mov(a, w, d, s);
			if (fits)
				x_alui(a, w, op, R(d), (i32)m);
			else
				x_alu(a, w, op, d, R(RCX));
			dput(t, d0, W1, d);
		}
		if (opc == 3)
			fl_set(t, F_ADD); /* and の後は CF も OF も 0 */
		return 1;
	}
	case 5: {
		unsigned hw = BITS(i, 22, 21), opc = BITS(i, 30, 29);
		if (opc == 1 || (!w && hw > 1))
			return 0;
		u64 v = (u64)BITS(i, 20, 5) << (hw * 16);
		if (opc == 3) {
			if (rd == 31)
				return 1;
			clob(t);
			int d = dreg(rd, RAX);
			x_mov(a, w, d, G(rd));
			x_movi(a, RCX, w ? ~(0xffffull << (hw * 16)) : (u32) ~(0xffffu << (hw * 16)));
			x_alu(a, w, A_AND, d, R(RCX));
			if (v == (u32)v && (i32)v >= 0) {
				x_alui(a, w, A_OR, R(d), (i32)v);
			} else {
				x_movi(a, RCX, v);
				x_alu(a, w, A_OR, d, R(RCX));
			}
			dput(t, rd, W1, d);
			return 1;
		}
		if (opc == 0)
			v = ~v;
		if (!w)
			v = (u32)v;
		int used = 1;
		while (t->k + (u32)used < t->n) { /* 続く MOVK もまとめる */
			u32 j = t->code[t->k + (u32)used];
			if ((j & 0x7f80001f) != (0x72800000 | rd) || (int)BIT(j, 31) != w || (!w && BITS(j, 22, 21) > 1))
				break;
			unsigned h = BITS(j, 22, 21) * 16;
			v = (v & ~(0xffffull << h)) | (u64)BITS(j, 20, 5) << h;
			used++;
		}
		dputi(t, rd, v);
		return used;
	}
	case 6: {
		unsigned opc = BITS(i, 30, 29), r = BITS(i, 21, 16), s = BITS(i, 15, 10), bits = w ? 64 : 32;
		if (opc == 3 || BIT(i, 22) != (u32)w || r >= bits || s >= bits)
			return 0;
		if (rd == 31)
			return 1;
		int d = dreg(rd, RAX);
		if (opc == 1) { /* BFM */
			unsigned width = s >= r ? s - r + 1 : s + 1, pos = s >= r ? 0 : bits - r;
			if (width == bits) {
				x_mov(a, w, RAX, gopd(t, rn, RAX));
				dput(t, rd, w, RAX);
				return 1;
			}
			clob(t);
			u64 m = width == 64 ? ~0ull : (1ull << width) - 1;
			x_mov(a, w, RAX, gopd(t, rn, RAX));
			if (s >= r && r)
				x_shi(a, w, 5, RAX, r);
			mask_reg(t, w, RAX, RAX, width, RCX);
			if (pos)
				x_shi(a, w, 4, RAX, pos);
			x_movi(a, RCX, w ? ~(m << pos) : (u32) ~(m << pos));
			x_alu(a, w, A_AND, RCX, G(rd));
			x_alu(a, w, A_OR, RAX, R(RCX));
			dput(t, rd, W1, RAX);
			return 1;
		}
		if (s >= r) {
			unsigned width = s - r + 1;
			if (r == 0 && (width == 8 || width == 16 || width == 32)) {
				struct opd o = gopd(t, rn, RAX);
				if (opc == 2)
					x_op(a, width == 8 ? B8M : 0, width == 8 ? 0x01b6 : width == 16 ? 0x01b7 : 0x8b, d, o, 0);
				else if (width == 32 && !w)
					x_op(a, 0, 0x8b, d, o, 0);
				else
					x_op(a, w | (width == 8 ? B8M : 0), width == 8 ? 0x01be : width == 16 ? 0x01bf : 0x63, d, o, 0);
				dput(t, rd, W1, d);
				return 1;
			}
			clob(t);
			x_op(a, w, 0x8b, d, gopd(t, rn, RAX), 0);
			if (opc == 2) {
				if (s == bits - 1) {
					if (r)
						x_shi(a, w, 5, d, r);
				} else if (width < 32 || (w && width == 32)) {
					if (r)
						x_shi(a, w, 5, d, r);
					mask_reg(t, w, d, d, width, RCX);
				} else {
					x_shi(a, w, 4, d, bits - 1 - s);
					x_shi(a, w, 5, d, bits - width);
				}
			} else {
				if (s != bits - 1)
					x_shi(a, w, 4, d, bits - 1 - s);
				if (bits != width)
					x_shi(a, w, 7, d, bits - width);
			}
		} else {
			unsigned width = s + 1, sh = bits - r;
			clob(t);
			x_op(a, w, 0x8b, d, gopd(t, rn, RAX), 0);
			if (opc == 2) {
				if (width + sh < bits) {
					if (width <= 32) {
						mask_reg(t, w, d, d, width, RCX);
						x_shi(a, w, 4, d, sh);
					} else {
						x_shi(a, w, 4, d, bits - width);
						x_shi(a, w, 5, d, bits - width - sh);
					}
				} else {
					x_shi(a, w, 4, d, sh);
				}
			} else {
				x_shi(a, w, 4, d, bits - width);
				if (bits - width != sh)
					x_shi(a, w, 7, d, bits - width - sh);
			}
		}
		dput(t, rd, W1, d);
		return 1;
	}
	case 7: {
		unsigned lsb = BITS(i, 15, 10), bits = w ? 64 : 32, rm = BITS(i, 20, 16);
		if (BITS(i, 30, 29) || BIT(i, 21) || BIT(i, 22) != (u32)w || lsb >= bits)
			return 0;
		if (rd == 31)
			return 1;
		if (rn == rm) { /* ROR */
			int d = dreg(rd, RAX);
			v_op(a, w, 0, 0xf203f0, d, 0, gopd(t, rm, RAX), 1); /* rorx */
			e8(a, lsb);
			dput(t, rd, W1, d);
			return 1;
		}
		clob(t);
		x_op(a, w, 0x8b, RAX, gopd(t, rm, RAX), 0);
		if (lsb) {
			int h = greg(t, rn, w, RCX);
			x_op(a, w, 0x01ac, h, R(RAX), 1); /* shrd */
			e8(a, lsb);
		}
		dput(t, rd, W1, RAX);
		return 1;
	}
	}
	return 0;
}

/* シフトしたレジスタを op で読める形にする。シフトがあれば scratch に入れる (EFLAGS を壊す) */
static struct opd shifted(struct tr *t, int w, unsigned rm, unsigned type, unsigned n, int scratch)
{
	struct as *a = &t->a;
	if (!n)
		return gopd(t, rm, scratch);
	if (type == 3) {
		v_op(a, w, 0, 0xf203f0, scratch, 0, gopd(t, rm, scratch), 1);
		e8(a, n);
		return R(scratch);
	}
	static const u8 op[3] = {4, 5, 7};
	x_op(a, w, 0x8b, scratch, gopd(t, rm, scratch), 0);
	x_shi(a, w, op[type], scratch, n);
	return R(scratch);
}
/* d0 = a op b (ADD、SUB、論理)。rn は 31 で 0、SP で SP。b は rcx か、ゲストのレジスタの置き場所 */
static void alu3(struct tr *t, int w, int op, unsigned rd, unsigned rn, struct opd b)
{
	struct as *a = &t->a;
	int d = dreg(rd, RAX);
	if (b.reg == d && d != RAX) {
		struct opd n = G(rn == 31 ? 0 : rn);
		if (op != A_SUB && rn != 31) {
			x_alu(a, w, op, d, n);
			dput(t, rd, W1, d);
			return;
		}
		d = RAX;
	}
	if (rn == 31)
		x_movi(a, d, 0);
	else
		x_mov(a, w, d, G(rn));
	x_alu(a, w, op, d, b);
	dput(t, rd, W1, d);
}
static int dp_1src(struct tr *t, u32 i)
{
	struct as *a = &t->a;
	unsigned rd = BITS(i, 4, 0), rn = BITS(i, 9, 5), op = BITS(i, 15, 10);
	int w = (int)BIT(i, 31);
	if (BITS(i, 20, 16) == 1 && w) {
		if (op < 8)
			return 1;
		if (op >= 18 || rn != 31)
			return 0;
		if (op >= 16 && rd != 31) { /* XPACI、XPACD */
			clob(t);
			u64 m = op == 16 ? 0xffff800000000000ull : 0x00ff800000000000ull;
			x_mov(a, W1, RAX, G(rd));
			x_movi(a, RCX, m);
			x_mov(a, W1, RDX, R(RAX));
			x_alu(a, W1, A_OR, RDX, R(RCX));
			v_op(a, 1, 0, 0x02f2, RCX, RCX, R(RAX), 0); /* andn: rcx = ~rcx & rax */
			x_op(a, W1, 0x01ba, 4, R(RAX), 1);           /* bt $55, %rax */
			e8(a, 55);
			CMOV(a, W1, CC_B, RCX, R(RDX));
			dput(t, rd, W1, RCX);
		}
		return 1;
	}
	if (BITS(i, 20, 16))
		return 0;
	if (rd == 31)
		return op <= 5 && (op != 3 || w);
	int d = dreg(rd, RAX);
	switch (op) {
	case 0: /* RBIT */
		if (!(jit_feat & FEAT_GFNI))
			return 0;
		v_op(a, w, 0, 0x66016e, 12, 0, gopd(t, rn, RAX), 0); /* vmovd / vmovq */
		v_op(a, 1, 0, 0x6603ce, 12, 12, Mem(B_POOL, 0), 1); /* gf2p8affineqb: バイトの中のビットを逆に */
		e8(a, 0);
		v_op(a, w, 0, 0x66017e, 12, 0, R(d), 0);
		x_op(a, w, 0x01c8 | (d & 7), 0, R(d), 0);
		a->p--; /* bswap には modrm が無い */
		break;
	case 1: /* REV16 */
		if (w)
			return 0;
		x_op(a, 0, 0x8b, d, gopd(t, rn, RAX), 0);
		x_op(a, 0, 0x01c8 | (d & 7), 0, R(d), 0);
		a->p--;
		v_op(a, 0, 0, 0xf203f0, d, 0, R(d), 1);
		e8(a, 16);
		break;
	case 2:
	case 3:
		if (op == 3 && !w)
			return 0;
		x_op(a, w, 0x8b, d, gopd(t, rn, RAX), 0);
		x_op(a, w, 0x01c8 | (d & 7), 0, R(d), 0);
		a->p--;
		if (op == 2 && w) {
			v_op(a, 1, 0, 0xf203f0, d, 0, R(d), 1);
			e8(a, 32);
		}
		break;
	case 4:
		clob(t);
		x_op(a, w, 0xf301bd, d, gopd(t, rn, RAX), 0); /* lzcnt */
		break;
	default:
		return 0;
	}
	dput(t, rd, W1, d);
	return 1;
}
static int dp_2src(struct tr *t, u32 i)
{
	struct as *a = &t->a;
	unsigned rd = BITS(i, 4, 0), op = BITS(i, 15, 10), rn = BITS(i, 9, 5), rm = BITS(i, 20, 16);
	int w = (int)BIT(i, 31);
	switch (op) {
	case 2:
	case 3: {
		if (rd == 31)
			return 1;
		clob(t);
		x_op(a, w, 0x8b, RAX, gopd(t, rn, RAX), 0);
		x_op(a, w, 0x8b, RCX, gopd(t, rm, RCX), 0);
		if (op == 2) {
			x_test(a, w, RCX, RCX);
			u8 *nz = x_jshort(a, CC_NE);
			x_movi(a, RAX, 0);
			u8 *e = x_jshort(a, -1);
			x_here(a, nz);
			x_movi(a, RDX, 0);
			x_op(a, w, 0xf7, 6, R(RCX), 0);
			x_here(a, e);
		} else {
			x_lea(a, w, RDX, Mem(RCX, 1)); /* 0 → 1、-1 → 0 */
			x_alui(a, w, A_CMP, R(RDX), 1);
			u8 *go = x_jshort(a, CC_A);
			x_op(a, w, 0x01af, RAX, R(RCX), 0); /* 0 か、符号を逆に */
			u8 *e = x_jshort(a, -1);
			x_here(a, go);
			if (w)
				e8(a, 0x48);
			e8(a, 0x99); /* cqo / cdq */
			x_op(a, w, 0xf7, 7, R(RCX), 0);
			x_here(a, e);
		}
		dput(t, rd, W1, RAX);
		return 1;
	}
	case 8: case 9: case 10: {
		static const u32 sh[3] = {0x6602f7, 0xf202f7, 0xf302f7};
		if (rd == 31)
			return 1;
		int d = dreg(rd, RAX), n = greg(t, rm, w, RCX);
		v_op(a, w, 0, sh[op - 8], d, n, gopd(t, rn, RAX), 0);
		dput(t, rd, W1, d);
		return 1;
	}
	case 11:
		if (rd == 31)
			return 1;
		clob(t);
		x_op(a, w, 0x8b, RCX, gopd(t, rm, RCX), 0);
		x_op(a, w, 0x8b, RAX, gopd(t, rn, RAX), 0);
		x_op(a, w, 0xd3, 1, R(RAX), 0);
		dput(t, rd, W1, RAX);
		return 1;
	case 20: case 21: case 22: case 23: { /* CRC32C */
		unsigned sz = op & 3;
		if ((sz == 3) != w)
			return 0;
		x_op(a, 0, 0x8b, RAX, gopd(t, rn, RAX), 0);
		int s = greg(t, rm, W1, RCX);
		if (sz == 1)
			e8(a, 0x66);
		x_op(a, w | (sz == 0 ? B8M : 0), sz == 0 ? 0xf202f0 : 0xf202f1, RAX, R(s), 0);
		dput(t, rd, W1, RAX);
		return 1;
	}
	}
	return 0;
}
static int dp_reg(struct tr *t, u32 i)
{
	struct as *a = &t->a;
	unsigned rd = BITS(i, 4, 0), rn = BITS(i, 9, 5), rm = BITS(i, 20, 16);
	int w = (int)BIT(i, 31);
	if (BITS(i, 28, 24) == 0x0a) {
		unsigned n = BITS(i, 15, 10), opc = BITS(i, 30, 29), type = BITS(i, 23, 22);
		int inv = (int)BIT(i, 21);
		if (!w && n > 31)
			return 0;
		if (opc != 3 && rd == 31)
			return 1;
		if (opc == 1 && rn == 31 && !n) { /* MOV、MVN */
			int d = dreg(rd, RAX);
			x_op(a, w, 0x8b, d, gopd(t, rm, RAX), 0);
			if (inv)
				x_op(a, w, 0xf7, 2, R(d), 0); /* not はフラグを変えない */
			dput(t, rd, W1, d);
			return 1;
		}
		clob(t);
		if (opc == 3 && rd == 31 && !inv) {
			struct opd b = shifted(t, w, rm, type, n, RCX);
			int x = greg(t, rn, w, RAX);
			x_op(a, w, 0x85, x, b, 0);
		} else {
			struct opd b = shifted(t, w, rm, type, n, RCX);
			if (inv) {
				if (b.reg != RCX) {
					x_op(a, w, 0x8b, RCX, b, 0);
					b = R(RCX);
				}
				x_op(a, w, 0xf7, 2, b, 0);
			}
			alu3(t, w, opc == 1 ? A_OR : opc == 2 ? A_XOR : A_AND, rd, rn, b);
		}
		if (opc == 3)
			fl_set(t, F_ADD);
		return 1;
	}
	if (BITS(i, 28, 24) == 0x0b) {
		int sub = (int)BIT(i, 30), s = (int)BIT(i, 29);
		struct opd b;
		unsigned n = rn;
		if (BIT(i, 21)) {
			unsigned sh = BITS(i, 12, 10), opt = BITS(i, 15, 13);
			static const u32 ext[8] = {0x01b6, 0x01b7, 0x8b, 0x8b, 0x01be, 0x01bf, 0x63, 0x8b};
			if (BITS(i, 23, 22) || sh > 4)
				return 0;
			if (rn == 31)
				n = SP;
			unsigned d0 = rd == 31 && !s ? SP : rd;
			int wide = (opt >= 3 && w) || (opt & 3) == 3, lea = !sub && !s && sh < 4;
			if (!lea)
				clob(t); /* 作業用のレジスタを使う前に */
			if (opt == 6 && !w) /* 32 ビットの中では符号は要らない */
				x_op(a, 0, 0x8b, RCX, gopd(t, rm, RCX), 0);
			else
				x_op(a, (wide ? W1 : 0) | ((opt & 3) == 0 ? B8M : 0), ext[opt], RCX, gopd(t, rm, RCX), 0);
			if (lea) {
				int d = dreg(d0, RAX), x = greg(t, n, W1, RAX);
				x_lea(a, w, d, (struct opd){.reg = -1, .base = x, .idx = RCX, .scale = (int)sh});
				dput(t, d0, W1, d);
				return 1;
			}
			if (sh)
				x_shi(a, w, 4, RCX, sh);
			if (s && sub && rd == 31) {
				x_alu(a, w, A_CMP, greg(t, n, w, RAX), R(RCX));
			} else {
				alu3(t, w, sub ? A_SUB : A_ADD, d0, n, R(RCX));
			}
			if (s)
				fl_set(t, sub ? F_SUB : F_ADD);
			return 1;
		}
		unsigned sh = BITS(i, 15, 10), type = BITS(i, 23, 22);
		if (type == 3 || (!w && sh > 31))
			return 0;
		if (!s && rd == 31)
			return 1;
		if (!sub && !s && rn != 31 && rm != 31 && (!sh || (type == 0 && sh <= 3))) {
			int d = dreg(rd, RAX), x = greg(t, rn, W1, RAX), y = greg(t, rm, W1, RCX);
			x_lea(a, w, d, (struct opd){.reg = -1, .base = x, .idx = y, .scale = (int)sh});
			dput(t, rd, W1, d);
			return 1;
		}
		clob(t);
		b = shifted(t, w, rm, type, sh, RCX);
		if (s && sub && rd == 31) {
			x_alu(a, w, A_CMP, greg(t, rn, w, RAX), b);
		} else if (sub && rn == 31) { /* NEG */
			int d = dreg(rd, RAX);
			x_op(a, w, 0x8b, d, b, 0);
			x_op(a, w, 0xf7, 3, R(d), 0); /* CF は 0 - x の借り。SUB と同じ */
			dput(t, rd, W1, d);
		} else {
			alu3(t, w, sub ? A_SUB : A_ADD, rd, rn, b);
		}
		if (s)
			fl_set(t, sub ? F_SUB : F_ADD);
		return 1;
	}
	if (BITS(i, 28, 24) == 0x1b) {
		unsigned ra = BITS(i, 14, 10), op = BITS(i, 23, 21), o0 = BIT(i, 15);
		if (BITS(i, 30, 29) || (op && !w))
			return 0;
		if (op == 2 || op == 6) {
			if (o0)
				return 0;
			if (rd == 31)
				return 1;
			clob(t);
			x_op(a, W1, 0x8b, RAX, gopd(t, rn, RAX), 0);
			x_op(a, W1, 0xf7, op == 2 ? 5 : 4, gopd(t, rm, RCX), 0);
			dput(t, rd, W1, RDX);
			return 1;
		}
		if (op != 0 && op != 1 && op != 5)
			return 0;
		if (rd == 31)
			return 1;
		clob(t);
		if (op == 0) {
			x_op(a, w, 0x8b, RAX, gopd(t, rn, RAX), 0);
			x_op(a, w, 0x01af, RAX, gopd(t, rm, RCX), 0);
		} else {
			int sg = op == 1;
			x_op(a, sg ? W1 : 0, sg ? 0x63 : 0x8b, RAX, gopd(t, rn, RAX), 0);
			x_op(a, sg ? W1 : 0, sg ? 0x63 : 0x8b, RCX, gopd(t, rm, RCX), 0);
			x_op(a, W1, 0x01af, RAX, R(RCX), 0);
		}
		if (o0) {
			if (ra == 31) {
				x_op(a, w, 0xf7, 3, R(RAX), 0);
				dput(t, rd, W1, RAX);
			} else {
				x_op(a, w, 0x8b, RCX, G(ra), 0);
				x_alu(a, w, A_SUB, RCX, R(RAX));
				dput(t, rd, W1, RCX);
			}
		} else {
			if (ra != 31)
				x_alu(a, w, A_ADD, RAX, G(ra));
			dput(t, rd, W1, RAX);
		}
		return 1;
	}
	if (BITS(i, 28, 24) != 0x1a)
		return 0;
	switch (BITS(i, 23, 21)) {
	case 0: { /* ADC、SBC */
		if (BITS(i, 15, 10))
			return 0;
		int sub = (int)BIT(i, 30), s = (int)BIT(i, 29);
		if (t->fl == F_FPA || t->fl == F_FPB) {
			fl_save(t);
			t->fl = F_NONE;
		}
		fl_load(t);
		if (!s && t->live[t->k + 1])
			fl_save(t);
		struct opd m = gopd(t, rm, RCX);
		x_op(a, w, 0x8b, RAX, gopd(t, rn, RAX), 0);
		if ((t->fl == F_ADD) == sub) /* adc は CF = C、sbb は CF = C の逆が要る */
			e8(a, 0xf5);
		x_alu(a, w, sub ? A_SBB : A_ADC, RAX, m);
		dput(t, rd, W1, RAX);
		if (s)
			fl_set(t, sub ? F_SUB : F_ADD);
		else
			t->fl = F_NONE;
		return 1;
	}
	case 2: { /* CCMN、CCMP */
		if (!BIT(i, 29) || BIT(i, 10) || BIT(i, 4))
			return 0;
		int sub = (int)BIT(i, 30), par = 0;
		unsigned cond = BITS(i, 15, 12), nz = BITS(i, 3, 0);
		u32 els = (nz >> 3 & 1) << 15 | (nz >> 2 & 1) << 14 | (~nz >> 1 & 1) << 8 | (nz & 1);
		int cc = cond >= 14 ? -1 : cc_of(t, cond, &par);
		u8 *f1 = NULL, *f2 = NULL, *th = NULL;
		/* 条件が偽なら、即値のフラグ */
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
		if (BIT(i, 11)) {
			if (sub && rn != 31) {
				x_alui(a, w, A_CMP, G(rn), (i32)rm);
			} else {
				x_op(a, w, 0x8b, RAX, gopd(t, rn, RAX), 0);
				x_alui(a, w, sub ? A_CMP : A_ADD, R(RAX), (i32)rm);
			}
		} else {
			struct opd m = gopd(t, rm, RCX);
			if (sub) {
				x_alu(a, w, A_CMP, greg(t, rn, w, RAX), m);
			} else {
				x_op(a, w, 0x8b, RAX, gopd(t, rn, RAX), 0);
				x_alu(a, w, A_ADD, RAX, m);
			}
		}
		if (!sub)
			e8(a, 0xf5);
		if (cc >= 0) {
			u8 *e = x_jshort(a, -1);
			x_here(a, f1);
			if (f2)
				x_here(a, f2);
			x_op(a, 0, 0x8b, RAX, R(RDX), 0);
			e8(a, 0x04);
			e8(a, 0x7f);
			e8(a, 0x9e);
			x_here(a, e);
		}
		fl_set(t, F_SUB);
		return 1;
	}
	case 4: {
		if (BIT(i, 29) || BIT(i, 11))
			return 0;
		unsigned cond = BITS(i, 15, 12);
		int inv = (int)BIT(i, 30), inc = (int)BIT(i, 10), par = 0;
		if (rd == 31)
			return 1;
		if (cond >= 14) {
			int d = dreg(rd, RAX);
			x_op(a, w, 0x8b, d, gopd(t, rn, RAX), 0);
			dput(t, rd, W1, d);
			return 1;
		}
		int cc = cc_of(t, cond, &par);
		if (rn == 31 && rm == 31 && !par) {
			if (!inv && inc) { /* CSET */
				int d = dreg(rd, RAX);
				SETCC(a, cc ^ 1, RAX);
				x_op(a, B8M, 0x01b6, d, R(RAX), 0);
				dput(t, rd, W1, d);
				return 1;
			}
			if (!inv) {
				dputi(t, rd, 0);
				return 1;
			}
		}
		/* 偽の時の値を rax に */
		x_op(a, w, 0x8b, RAX, gopd(t, rm, RAX), 0);
		if (inv)
			x_op(a, w, 0xf7, 2, R(RAX), 0);
		if (inc)
			x_lea(a, w, RAX, Mem(RAX, 1));
		struct opd n = gopd(t, rn, RCX);
		if (par == 1) { /* ZF かつ PF でない時に n */
			x_op(a, w, 0x8b, RDX, n, 0);
			CMOV(a, w, CC_NE, RDX, R(RAX));
			CMOV(a, w, CC_P, RDX, R(RAX));
			dput(t, rd, W1, RDX);
			return 1;
		}
		CMOV(a, w, cc, RAX, n);
		if (par == 2)
			CMOV(a, w, CC_P, RAX, n);
		dput(t, rd, W1, RAX);
		return 1;
	}
	case 6:
		if (BIT(i, 29))
			return 0;
		return BIT(i, 30) ? dp_1src(t, i) : dp_2src(t, i);
	}
	return 0;
}

#include "jit_simd.h"

/* --- メモリ --- */
/* 番地を置くレジスタ (置き場所が cpu の中なら scratch に読む) */
static int base_reg(struct tr *t, unsigned rn, int scratch)
{
	return greg(t, rn == 31 ? SP : rn, W1, scratch);
}
static void mark(struct tr *t)
{
	t->mk = t->fl;
}
/* 読む。結果は 64 ビットまで広げてある */
static void x_load(struct as *a, int d, struct opd m, unsigned sz, int sign, int w)
{
	switch (sz) {
	case 0: x_op(a, sign ? w : 0, sign ? 0x01be : 0x01b6, d, m, 0); break;
	case 1: x_op(a, sign ? w : 0, sign ? 0x01bf : 0x01b7, d, m, 0); break;
	case 2: x_op(a, sign ? W1 : 0, sign ? 0x63 : 0x8b, d, m, 0); break;
	default: x_op(a, W1, 0x8b, d, m, 0); break;
	}
}
static void x_storesz(struct as *a, struct opd m, int s, unsigned sz)
{
	switch (sz) {
	case 0: x_op(a, B8R, 0x88, s, m, 0); break;
	case 1: x_op(a, 0, 0x660089, s, m, 0); break;
	case 2: x_op(a, 0, 0x89, s, m, 0); break;
	default: x_op(a, W1, 0x89, s, m, 0); break;
	}
}
static void store_g(struct tr *t, struct opd m, unsigned rt, unsigned sz, int scratch)
{
	struct as *a = &t->a;
	if (rt == 31) {
		static const u32 op[4] = {0xc6, 0x6600c7, 0xc7, 0xc7};
		int il = sz == 0 ? 1 : sz == 1 ? 2 : 4;
		x_op(a, sz == 3 ? W1 : 0, op[sz], 0, m, il);
		for (int k = 0; k < il; k++)
			e8(a, 0);
		return;
	}
	x_storesz(a, m, greg(t, rt, W1, scratch), sz);
}
static void wback(struct tr *t, unsigned rn, int b, i64 off)
{
	unsigned n = rn == 31 ? SP : rn;
	int d = dreg(n, RAX);
	x_lea(&t->a, W1, d, Mem(b, (i32)off));
	dput(t, n, W1, d);
}
/* 1 つの読み書き。m は rax より後に書き換えられない番地 */
static void one(struct tr *t, u32 i, struct opd m)
{
	unsigned sz = BITS(i, 31, 30), opc = BITS(i, 23, 22), rt = BITS(i, 4, 0);
	mark(t);
	if (BIT(i, 26)) {
		if (opc & 2)
			sz = 4;
		if (opc & 1)
			v_load(t, rt, m, sz);
		else
			v_store(t, rt, m, sz);
		return;
	}
	if (opc == 0) {
		store_g(t, m, rt, sz, RCX);
		return;
	}
	int d = dreg(rt, RCX);
	x_load(&t->a, d, m, sz, opc >= 2, opc == 2 ? W1 : 0);
	dput(t, rt, W1, d);
}
/*
 * x の 2 つ組を 16 バイト 1 回で読み書きする。FEAT_LSE2 (M1 以降) では、16 の倍数の番地の LDP / STP は途中が見えない。Objective-C の呼び出しの表は
 * (番地, 名前) の組をこれで書き、錠なしで読むので、2 回に分けると名前だけ新しい組が見えて番地 0 へ飛んだ。x86 の 16 バイトの読み書きは、
 * 番地が揃っていれば 1 回 (AVX のある CPU。Intel の手引きが約束するのは vmovdqa だが、揃った番地の vmovdqu は同じ動き)。自分のスタックは
 * ほかから見えないので、速い 2 回のまま (sp と x29)
 */
static void pair_x(struct tr *t, struct opd m, unsigned rt, unsigned rt2, int load)
{
	struct as *a = &t->a;
	if (load) {
		int d0 = dreg(rt, RCX), d1 = dreg(rt2, RDX);
		v_op(a, 0, 0, 0xf3016f, 12, 0, m, 0);       /* vmovdqu xmm12, m */
		v_op(a, 1, 0, 0x66017e, 12, 0, R(d0), 0);   /* vmovq d0, xmm12 */
		v_op(a, 1, 0, 0x660316, 12, 0, R(d1), 1);   /* vpextrq d1, xmm12, 1 */
		e8(a, 1);
		dput(t, rt, W1, d0);
		dput(t, rt2, W1, d1);
		return;
	}
	if (rt == 31 && rt2 == 31) {
		v_op(a, 0, 0, 0x6601ef, 12, 12, R(12), 0);  /* vpxor */
	} else {
		int s0 = greg(t, rt, W1, RCX), s1 = greg(t, rt2, W1, RDX);
		v_op(a, 1, 0, 0x66016e, 12, 0, R(s0), 0);   /* vmovq xmm12, s0 */
		v_op(a, 1, 0, 0x660322, 12, 12, R(s1), 1);  /* vpinsrq xmm12, xmm12, s1, 1 */
		e8(a, 1);
	}
	v_op(a, 0, 0, 0xf3017f, 12, 0, m, 0);               /* vmovdqu m, xmm12 */
}
/* w の 2 つ組を 8 バイト 1 回で (訳は上と同じ)。フラグは壊さない */
static void pair_w(struct tr *t, struct opd m, unsigned rt, unsigned rt2, int load, int sign)
{
	struct as *a = &t->a;
	if (load) {
		int d0 = dreg(rt, RCX), d1 = dreg(rt2, RDX);
		x_op(a, W1, 0x8b, RCX, m, 0);
		v_op(a, 1, 0, 0xf203f0, RDX, 0, R(RCX), 1); /* rorx rdx, rcx, 32 */
		e8(a, 32);
		x_op(a, sign ? W1 : 0, sign ? 0x63 : 0x8b, d0, R(RCX), 0);
		x_op(a, sign ? W1 : 0, sign ? 0x63 : 0x8b, d1, R(RDX), 0);
		dput(t, rt, W1, d0);
		dput(t, rt2, W1, d1);
		return;
	}
	int s0 = greg(t, rt, W1, RCX), s1 = greg(t, rt2, W1, RDX);
	v_op(a, 0, 0, 0x66016e, 12, 0, R(s0), 0);           /* vmovd xmm12, s0 */
	v_op(a, 0, 0, 0x660322, 12, 12, R(s1), 1);          /* vpinsrd xmm12, xmm12, s1, 1 */
	e8(a, 1);
	v_op(a, 0, 0, 0x6601d6, 12, 0, m, 0);               /* vmovq m, xmm12 */
}
static int ldst_pair(struct tr *t, u32 i)
{
	struct as *a = &t->a;
	unsigned opc = BITS(i, 31, 30), type = BITS(i, 24, 23), rt2 = BITS(i, 14, 10), rn = BITS(i, 9, 5), rt = BITS(i, 4, 0);
	int v = (int)BIT(i, 26), load = (int)BIT(i, 22);
	unsigned sz = v ? 2 + opc : opc == 2 ? 3 : 2;
	if (opc == 3 || (!v && opc == 1 && (!load || type == 0)))
		return 0;
	i32 off = ((i32)(BITS(i, 21, 15) << 25) >> 25) * (1 << sz);
	int wb = type & 1;
	if (load && (rt == rt2 || (!v && wb && (rt == rn || rt2 == rn) && rn != 31)))
		return 0;
	int b = base_reg(t, rn, RAX);
	i32 at = type == 1 ? 0 : off;
	struct opd m0 = Mem(b, at), m1 = Mem(b, at + (1 << sz));
	mark(t);
	if (v) {
		if (load) {
			/* 2 つとも読んでから書く */
			int d0 = vmap[rt] >= 0 ? vmap[rt] : 12, d1 = vmap[rt2] >= 0 ? vmap[rt2] : 13;
			v_load_to(t, d0, m0, sz);
			v_load_to(t, d1, m1, sz);
			v_put(t, rt, d0);
			v_put(t, rt2, d1);
		} else {
			v_store(t, rt, m0, sz);
			v_store(t, rt2, m1, sz);
		}
	} else if (rn != 31 && rn != 29) {
		if (sz == 3)
			pair_x(t, m0, rt, rt2, load);
		else
			pair_w(t, m0, rt, rt2, load, opc == 1);
	} else if (load) {
		/* 後ろのフォルトでやり直せるように、番地のレジスタを壊す形なら作業用に読む */
		int d0 = dreg(rt, RCX), d1 = dreg(rt2, RDX);
		if (d0 == b)
			d0 = RCX;
		x_load(a, d0, m0, sz, opc == 1, W1);
		x_load(a, d1, m1, sz, opc == 1, W1);
		dput(t, rt, W1, d0);
		dput(t, rt2, W1, d1);
	} else {
		store_g(t, m0, rt, sz, RCX);
		store_g(t, m1, rt2, sz, RCX);
	}
	if (wb)
		wback(t, rn, b, off);
	return 1;
}
static int atomic_op(struct tr *t, u32 i)
{
	struct as *a = &t->a;
	unsigned sz = BITS(i, 31, 30), rs = BITS(i, 20, 16), op = BITS(i, 14, 12), rn = BITS(i, 9, 5), rt = BITS(i, 4, 0);
	int w = sz == 3 ? W1 : 0, b8 = sz == 0 ? B8R : 0;
	u32 pf = sz == 1 ? 0x660000 : 0;
	if (BIT(i, 15)) {
		if (op == 4 && rs == 31 && BIT(i, 23) && !BIT(i, 22)) { /* LDAPR */
			int b = base_reg(t, rn, RAX), d = dreg(rt, RCX);
			mark(t);
			x_load(a, d, Mem(b, 0), sz, 0, 0);
			dput(t, rt, W1, d);
			return 1;
		}
		if (op != 0)
			return 0;
		int b = base_reg(t, rn, RDX); /* SWP */
		x_op(a, sz == 0 ? B8M : w, sz == 0 ? 0x01b6 : sz == 1 ? 0x01b7 : 0x8b, RAX, gopd(t, rs, RAX), 0);
		mark(t);
		x_op(a, w | b8, pf | (sz == 0 ? 0x86 : 0x87), RAX, Mem(b, 0), 0);
		dput(t, rt, W1, RAX);
		return 1;
	}
	if (op > 3)
		return 0;
	clob(t);
	mark(t);
	int b = base_reg(t, rn, RDX);
	struct opd m = Mem(b, 0);
	if (op == 0) {
		if (rt == 31) {
			int s = greg(t, rs, W1, RAX);
			e8(a, 0xf0);
			x_op(a, w | b8, pf | (sz == 0 ? 0x00 : 0x01), s, m, 0);
			return 1;
		}
		x_op(a, sz == 0 ? B8M : w, sz == 0 ? 0x01b6 : sz == 1 ? 0x01b7 : 0x8b, RAX, gopd(t, rs, RAX), 0);
		e8(a, 0xf0);
		x_op(a, w | b8, pf | (sz == 0 ? 0x01c0 : 0x01c1), RAX, m, 0);
		dput(t, rt, W1, RAX);
		return 1;
	}
	static const u8 k[4] = {0, A_AND, A_XOR, A_OR};
	if (rt == 31) {
		x_mov(a, W1, RAX, gopd(t, rs, RAX));
		if (op == 1)
			x_op(a, W1, 0xf7, 2, R(RAX), 0);
		e8(a, 0xf0);
		x_op(a, w | b8, pf | (u32)(k[op] << 3 | (sz == 0 ? 0 : 1)), RAX, m, 0);
		return 1;
	}
	x_load(a, RAX, m, sz, 0, 0);
	u8 *again = a->p;
	x_mov(a, W1, RCX, gopd(t, rs, RCX));
	if (op == 1)
		x_op(a, W1, 0xf7, 2, R(RCX), 0);
	x_alu(a, W1, k[op], RCX, R(RAX));
	e8(a, 0xf0);
	x_op(a, w | b8, pf | (sz == 0 ? 0x01b0 : 0x01b1), RCX, m, 0);
	e8(a, 0x75);
	e8(a, (u8)(again - (a->p + 1)));
	dput(t, rt, W1, RAX);
	return 1;
}
static int ldst_excl(struct tr *t, u32 i)
{
	struct as *a = &t->a;
	unsigned sz = BITS(i, 31, 30), rs = BITS(i, 20, 16), rt2 = BITS(i, 14, 10), rn = BITS(i, 9, 5), rt = BITS(i, 4, 0);
	int o2 = (int)BIT(i, 23), load = (int)BIT(i, 22), o1 = (int)BIT(i, 21);
	int w = sz == 3 ? W1 : 0, b8 = sz == 0 ? B8R : 0;
	u32 pf = sz == 1 ? 0x660000 : 0;
	if (o2 && !o1) {
		if (load) {
			int b = base_reg(t, rn, RAX), d = dreg(rt, RCX);
			mark(t);
			x_load(a, d, Mem(b, 0), sz, 0, 0);
			dput(t, rt, W1, d);
		} else { /* STLR: 後の読みに追い越されないように xchg で */
			int b = base_reg(t, rn, RDX);
			x_mov(a, W1, RAX, gopd(t, rt, RAX));
			mark(t);
			x_op(a, w | b8, pf | (sz == 0 ? 0x86 : 0x87), RAX, Mem(b, 0), 0);
		}
		return 1;
	}
	if (o2 && o1) { /* CAS */
		if (rt2 != 31)
			return 0;
		clob(t);
		mark(t);
		int b = base_reg(t, rn, RDX), n = greg(t, rt, W1, RCX);
		x_op(a, sz == 0 ? B8M : w, sz == 0 ? 0x01b6 : sz == 1 ? 0x01b7 : 0x8b, RAX, gopd(t, rs, RAX), 0);
		e8(a, 0xf0);
		x_op(a, w | b8, pf | (sz == 0 ? 0x01b0 : 0x01b1), n, Mem(b, 0), 0);
		dput(t, rs, W1, RAX);
		return 1;
	}
	if (o1)
		return 0; /* CASP、LDXP、STXP */
	if (load) {
		int b = base_reg(t, rn, RCX);
		mark(t);
		x_load(a, RAX, Mem(b, 0), sz, 0, 0);
		x_store(a, W1, Mem(RBP, JO(cpu.ex_addr)), b);
		x_store(a, W1, Mem(RBP, JO(cpu.ex_val)), RAX);
		x_op(a, 0, 0xc7, 0, Mem(RBP, JO(cpu.ex_size)), 4);
		e32(a, 1u << sz);
		dput(t, rt, W1, RAX);
		return 1;
	}
	/* STXR: 覚えた番地と大きさが同じで、中身が覚えた時のままなら書く */
	clob(t);
	mark(t);
	int b = base_reg(t, rn, RDX);
	x_movi(a, RCX, 1); /* 失敗 */
	x_alui(a, 0, A_CMP, Mem(RBP, JO(cpu.ex_size)), 1 << sz);
	u8 *f1 = x_jshort(a, CC_NE);
	x_alu(a, W1, A_CMP, b, Mem(RBP, JO(cpu.ex_addr)));
	u8 *f2 = x_jshort(a, CC_NE);
	x_mov(a, W1, RAX, Mem(RBP, JO(cpu.ex_val)));
	int s = greg(t, rt, W1, RCX);
	e8(a, 0xf0);
	x_op(a, w | b8, pf | (sz == 0 ? 0x01b0 : 0x01b1), s, Mem(b, 0), 0);
	SETCC(a, CC_NE, RCX);
	x_op(a, B8M, 0x01b6, RCX, R(RCX), 0);
	x_here(a, f1);
	x_here(a, f2);
	x_op(a, 0, 0xc7, 0, Mem(RBP, JO(cpu.ex_size)), 4);
	e32(a, 0);
	dput(t, rs, W1, RCX);
	return 1;
}
static int ldst_reg(struct tr *t, u32 i)
{
	struct as *a = &t->a;
	unsigned sz = BITS(i, 31, 30), opc = BITS(i, 23, 22), rn = BITS(i, 9, 5), rt = BITS(i, 4, 0);
	int v = (int)BIT(i, 26);
	if (!BIT(i, 24) && BIT(i, 21)) {
		if (BITS(i, 11, 10) == 0)
			return v ? 0 : atomic_op(t, i);
		if (BIT(i, 10)) { /* LDRAA、LDRAB */
			if (v || sz != 3 || (BIT(i, 11) && rt == rn))
				return 0;
			i32 off = ((i32)((BIT(i, 22) << 9 | BITS(i, 20, 12)) << 22) >> 22) * 8;
			int b = base_reg(t, rn, RAX), d = dreg(rt, RCX);
			mark(t);
			x_load(a, d, Mem(b, off), 3, 0, 0);
			if (BIT(i, 11))
				wback(t, rn, b, off);
			dput(t, rt, W1, d);
			return 1;
		}
	}
	int prfm = 0;
	if (v) {
		if ((opc & 2) && sz)
			return 0;
	} else if (sz == 3 && opc == 2) {
		prfm = 1;
	} else if (opc == 3 && sz >= 2) {
		return 0;
	}
	unsigned scale = v && (opc & 2) ? 4 : sz;
	if (BIT(i, 24)) {
		if (!prfm)
			one(t, i, Mem(base_reg(t, rn, RAX), (i32)(BITS(i, 21, 10) << scale)));
		return 1;
	}
	if (BIT(i, 21)) {
		unsigned opt = BITS(i, 15, 13), rm = BITS(i, 20, 16), sh = BIT(i, 12) ? scale : 0;
		if (!(opt & 2))
			return 0;
		if (prfm)
			return 1;
		if (sh == 4)
			clob(t);
		int b = base_reg(t, rn, RAX), x;
		if (opt == 2 || opt == 6) {
			x = RCX;
			x_op(a, opt == 6 ? W1 : 0, opt == 6 ? 0x63 : 0x8b, RCX, gopd(t, rm, RCX), 0);
		} else {
			x = greg(t, rm, W1, RCX);
		}
		if (sh == 4) {
			x_mov(a, W1, RCX, R(x));
			x_shi(a, W1, 4, RCX, 4);
			x = RCX;
			sh = 0;
		}
		/* 番地に rcx を使うので、書く値は rdx に読む */
		struct opd m = {.reg = -1, .base = b, .idx = x, .scale = (int)sh};
		mark(t);
		if (!v && opc == 0)
			store_g(t, m, rt, sz, RDX);
		else if (v && !(opc & 1) && vmap[rt] < 0 && scale < 4)
			v_store_s(t, rt, m, scale, RDX);
		else
			one(t, i, m);
		return 1;
	}
	i32 off = (i32)(BITS(i, 20, 12) << 23) >> 23;
	unsigned mode = BITS(i, 11, 10);
	if (mode == 0 || mode == 2) {
		if (mode == 2 && (v || prfm))
			return 0;
		if (!prfm)
			one(t, i, Mem(base_reg(t, rn, RAX), off));
		return 1;
	}
	if (prfm || (!v && rt == rn && rn != 31))
		return 0;
	int b = base_reg(t, rn, RAX);
	one(t, i, Mem(b, mode == 3 ? off : 0));
	wback(t, rn, b, off);
	return 1;
}
static int ldst(struct tr *t, u32 i)
{
	struct as *a = &t->a;
	switch (BITS(i, 29, 27)) {
	case 1:
		if (!BIT(i, 26))
			return BIT(i, 24) ? 0 : ldst_excl(t, i);
		return BIT(i, 31) ? 0 : ldst_struct(t, i);
	case 3: {
		unsigned opc = BITS(i, 31, 30), rt = BITS(i, 4, 0);
		if (BIT(i, 24)) { /* LDAPUR、STLUR */
			unsigned o = BITS(i, 23, 22);
			if (BIT(i, 26) || BIT(i, 21) || BITS(i, 11, 10) || (o >= 2 && opc == 3) || (o == 3 && opc == 2) || !o)
				return 0;
			one(t, i, Mem(base_reg(t, BITS(i, 9, 5), RAX), (i32)(BITS(i, 20, 12) << 23) >> 23));
			return 1;
		}
		if (BIT(i, 26) && opc == 3)
			return 0;
		if (!BIT(i, 26) && opc == 3)
			return 1;
		x_movpc(a, RAX, pc_of(t, t->k) + (u64)((i64)((u64)BITS(i, 23, 5) << 45) >> 43));
		mark(t);
		if (BIT(i, 26)) {
			v_load(t, rt, Mem(RAX, 0), opc + 2);
		} else {
			int d = dreg(rt, RCX);
			x_load(a, d, Mem(RAX, 0), opc == 1 ? 3 : 2, opc == 2, W1);
			dput(t, rt, W1, d);
		}
		return 1;
	}
	case 5: return ldst_pair(t, i);
	case 7: return ldst_reg(t, i);
	}
	return 0;
}

/* --- 分岐とシステム。-1: ブロックの終わり --- */
#define JC_PC ((i32)offsetof(struct a64_jthr, jc))
#define JC_HOST (JC_PC + 8)
/* rcx = 表の位置 (× 4 して使う)。rax の番地で */
static void x_jcidx(struct as *a)
{
	x_op(a, 0, 0x8b, RCX, R(RAX), 0);
	x_alui(a, 0, A_AND, R(RCX), (A64_JC_N - 1) << 2);
}
static struct opd jc_opd(i32 disp)
{
	return (struct opd){.reg = -1, .base = RBP, .idx = RCX, .scale = 2, .disp = disp};
}
/* call の前: 積みすぎを見て、ゲストの戻り番地を x30 とスタックに置く。rdx を使う */
static void ras_push(struct tr *t)
{
	struct as *a = &t->a;
	x_alu(a, W1, A_CMP, RSP, Mem(RBP, JO(ras_lim)));
	x_jcold(t, CC_B, cold(t, COLD_STOP)); /* いったん抜けると捨てられる。この命令からやり直す */
	x_movpc(a, RDX, pc_of(t, t->k + 1));
	dput(t, 30, W1, RDX);
	e8(a, 0x52); /* push %rdx */
}
/* 戻る所の lea が 8 バイトの境目をまたがないように。before: call の命令の長さ */
static void land_align(struct tr *t, unsigned before)
{
	unsigned at = (unsigned)((uintptr_t)t->a.p + before) & 7;
	if (at > 3)
		x_nop(&t->a, 8 - at);
}
static void ras_land(struct tr *t)
{
	struct as *a = &t->a;
	t->land[t->nland].off = (u32)(a->p - a->start);
	t->land[t->nland++].idx = t->k + 1;
	x_lea(a, W1, RSP, Mem(RSP, 8));
	t->fl = F_NONE;
	t->saved = 1;
}
static int branch(struct tr *t, u32 i)
{
	struct as *a = &t->a;
	u64 pc = pc_of(t, t->k);
	if (BITS(i, 30, 26) == 5) {
		u64 to = branch_target(i, pc);
		if (!BIT(i, 31)) {
			exit_to(t, to);
			return -1;
		}
		clob(t);
		ras_push(t);
		/* rel32 が 64 バイトの行を、戻る所が 8 バイトの境目をまたがない所に */
		while (((uintptr_t)a->p + 1) % 64 > 60 || ((uintptr_t)a->p + 5) % 8 > 3)
			x_nop(a, 1);
		e8(a, 0xe8);
		link_site(t, to);
		ras_land(t);
		return 1;
	}
	if (BITS(i, 30, 25) == 0x1a) { /* CBZ、CBNZ */
		unsigned rt = BITS(i, 4, 0);
		int w = (int)BIT(i, 31), nz = (int)BIT(i, 24);
		u64 to = branch_target(i, pc);
		if (rt == 31) {
			if (!nz) {
				exit_to(t, to);
				return -1;
			}
			return 1;
		}
		clob(t);
		struct opd o = G(rt);
		if (o.reg >= 0)
			x_test(a, w, o.reg, o.reg);
		else
			x_alui(a, w, A_CMP, o, 0);
		branch_if(t, nz ? CC_NE : CC_E, 0, to);
		return 1;
	}
	if (BITS(i, 30, 25) == 0x1b) { /* TBZ、TBNZ */
		unsigned rt = BITS(i, 4, 0), b = BIT(i, 31) << 5 | BITS(i, 23, 19);
		int nz = (int)BIT(i, 24);
		u64 to = branch_target(i, pc);
		if (rt == 31) {
			if (!nz) {
				exit_to(t, to);
				return -1;
			}
			return 1;
		}
		clob(t);
		struct opd o = G(rt);
		if (b == 31 || b == 63) {
			if (o.reg >= 0)
				x_test(a, b == 63, o.reg, o.reg);
			else
				x_alui(a, b == 63, A_CMP, o, 0);
			branch_if(t, nz ? CC_S : CC_NS, 0, to);
		} else if (b < 31 || o.reg < 0) {
			if (b > 31) { /* メモリの上の 4 バイト */
				o.disp += 4;
				b -= 32;
			}
			x_op(a, 0, 0xf7, 0, o, 4); /* test $imm32 */
			e32(a, 1u << b);
			branch_if(t, nz ? CC_NE : CC_E, 0, to);
		} else {
			x_op(a, W1, 0x01ba, 4, o, 1); /* bt */
			e8(a, b);
			branch_if(t, nz ? CC_B : CC_AE, 0, to);
		}
		return 1;
	}
	switch (i >> 24) {
	case 0x54: {
		if (BIT(i, 4))
			return 0;
		u64 to = branch_target(i, pc);
		unsigned cond = BITS(i, 3, 0);
		if (cond >= 14) {
			exit_to(t, to);
			return -1;
		}
		int par, cc = cc_of(t, cond, &par);
		branch_if(t, cc, par, to);
		return 1;
	}
	case 0xd4:
		if (BITS(i, 23, 21) == 0 && BITS(i, 4, 0) == 1) {
			if (t->live[t->k])
				fl_save(t);
			x_movpc(a, RAX, pc + 4);
			x_jmps(a, S_svc);
			return -1;
		}
		return 0;
	case 0xd5: {
		unsigned op0 = BITS(i, 20, 19), op1 = BITS(i, 18, 16), crn = BITS(i, 15, 12), crm = BITS(i, 11, 8), op2 = BITS(i, 7, 5), rt = BITS(i, 4, 0);
		if (BITS(i, 23, 22))
			return 0;
		if (op0 == 3 && BIT(i, 21) && op1 == 3 && crn == 13 && crm == 0 && (op2 == 2 || op2 == 3)) { /* TPIDR_EL0、TPIDRRO_EL0 */
			int d = dreg(rt, RAX);
			if (rt != 31) {
				x_mov(a, W1, d, Mem(RBP, op2 == 2 ? JO(cpu.tpidr_el0) : JO(cpu.tpidrro_el0)));
				dput(t, rt, W1, d);
			}
			return 1;
		}
		if (op0 == 3 && op1 == 3 && crn == 4 && crm == 2 && (op2 == 5 || op2 == 6)) { /* DIT、SSBS: 無いので 0 */
			if (BIT(i, 21))
				dputi(t, rt, 0);
			return 1;
		}
		if (op0 == 0 && !BIT(i, 21) && rt == 31 && op1 == 3) {
			if (crn == 4 && (op2 == 1 || op2 == 2))
				return 1;
			if (crn == 2)
				return 1;
			if (crn == 3 && (op2 == 4 || op2 == 5)) {
				if ((crm & 3) == 3 || crm == 0) {
					clob(t);
					e8(a, 0xf0); /* lock orl $0, (%rsp) */
					x_alui(a, 0, A_OR, Mem(RSP, 0), 0);
				}
				return 1;
			}
			if (crn == 3 && (op2 == 6 || op2 == 7)) { /* ISB: 次からは新しいコードかもしれない */
				exit_to(t, pc + 4);
				return -1;
			}
		}
		if (op0 == 1 && !BIT(i, 21) && op1 == 3 && crn == 7 && op2 == 1) {
			if (crm == 4) { /* DC ZVA */
				clob(t);
				x_mov(a, W1, RAX, gopd(t, rt, RAX));
				x_alui(a, W1, A_AND, R(RAX), -64);
				v_op(a, 0, 0, 0x6601ef, 12, 12, R(12), 0);
				for (int k = 0; k < 4; k++)
					v_op(a, 0, 0, 0x0111, 12, 0, Mem(RAX, 16 * k), 0);
				return 1;
			}
			if (crm >= 10 && crm <= 14)
				return 1;
		}
		return 0;
	}
	}
	if (i >> 25 == 0x6b && BITS(i, 20, 16) == 31) {
		unsigned opc = BITS(i, 24, 21), op3 = BITS(i, 15, 10), op4 = BITS(i, 4, 0), rn = BITS(i, 9, 5);
		if (opc <= 2 && op3 == 0 && op4 == 0)
			;
		else if (opc <= 1 && (op3 & 0x3e) == 2 && op4 == 31)
			;
		else if (opc == 2 && (op3 & 0x3e) == 2 && op4 == 31 && rn == 31)
			rn = 30;
		else if ((opc == 8 || opc == 9) && (op3 & 0x3e) == 2)
			;
		else
			return 0;
		opc &= 7;
		if (opc == 2) { /* RET */
			clob(t);
			x_mov(a, W1, RAX, gopd(t, rn, RAX));
			x_alu(a, W1, A_CMP, RAX, Mem(RSP, 8));
			x_jcold(t, CC_NE, cold(t, COLD_RETMISS));
			e8(a, 0xc3);
			return -1;
		}
		if (opc == 1) { /* BLR */
			clob(t);
			x_mov(a, W1, RAX, gopd(t, rn, RAX));
			ras_push(t);
			x_jcidx(a);
			x_alu(a, W1, A_CMP, RAX, jc_opd(JC_PC));
			int c = cold(t, COLD_MISSCALL);
			x_jcold(t, CC_NE, c);
			struct opd h = jc_opd(JC_HOST);
			land_align(t, 7);
			x_op(a, 0, 0xff, 2, h, 0);
			cold_back(t, c);
			ras_land(t);
			return 1;
		}
		clob(t);
		x_mov(a, W1, RAX, gopd(t, rn, RAX));
		x_mov(a, W1, RDX, Mem(RBP, JO(stop)));
		x_alui(a, 0, A_CMP, Mem(RDX, 0), 0);
		e8(a, 0x0f);
		e8(a, 0x85);
		e_srel(a, S_miss, 0);
		x_jcidx(a);
		x_alu(a, W1, A_CMP, RAX, jc_opd(JC_PC));
		e8(a, 0x0f);
		e8(a, 0x85);
		e_srel(a, S_miss, 0);
		x_op(a, 0, 0xff, 4, jc_opd(JC_HOST), 0);
		return -1;
	}
	return 0;
}

/* --- ブロック --- */
static int ends_block(u32 i)
{
	if ((i & 0xfc000000) == 0x14000000)
		return 1;
	if (i >> 24 == 0xd4)
		return 1;
	if (i >> 25 == 0x6b)
		return BITS(i, 22, 21) != 1;
	if ((i & 0xfffff01f) == 0xd503301f && BITS(i, 7, 5) >= 6)
		return 1;
	return BITS(i, 28, 27) == 0; /* 知らない命令 */
}
/* page は 4 KB の中身。できなければ NULL */
struct jblk *jit_translate(u64 pc, const u32 *page)
{
	struct tr *t = trp; /* jit_lock の中 */
	u64 t0 = __rdtsc();
	if (nblk >= BLK_MAX || !jit_room(128 * 1024)) {
		a64_jstat.full++;
		return NULL;
	}
	u32 first = (u32)(pc & 0xfff) / 4, max = JIT_MAXI;
retry:
	jit_ptr = (u8 *)(((uintptr_t)jit_ptr + 15) & ~(uintptr_t)15);
	t->a = (struct as){.p = jit_ptr, .start = jit_ptr, .pool = jit_base};
	t->page = page;
	t->code = page + first;
	t->pc0 = pc;
	t->pgbase = pc & ~0xfffull;
	t->nlink = t->nland = t->ncold = 0;
	t->fl = F_NONE;
	t->saved = 1;
	u32 n = 0;
	while (n < max && first + n < 1024) {
		u32 i = t->code[n];
		t->cls[n++] = (u8)fl_class(i);
		if (ends_block(i))
			break;
	}
	t->n = n;
	/* フラグが要る所を後ろから */
	u32 last = t->code[n - 1];
	int l = 0;
	if (!ends_block(last))
		l = live_at(t, pc + 4ull * n, 0);
	else if ((last & 0xfc000000) == 0x14000000)
		l = live_at(t, branch_target(last, pc + 4ull * (n - 1)), 0);
	else if ((last & 0xfffff01f) == 0xd503301f) /* ISB、SB */
		l = live_at(t, pc + 4ull * n, 0);
	else
		l = 1;
	t->live[n] = (u8)l;
	for (u32 k = n; k-- > 0;) {
		u32 i = t->code[k];
		int c = t->cls[k];
		if ((i & 0xfc000000) == 0x94000000 || (i >> 25 == 0x6b && BITS(i, 22, 21) == 1))
			l = 1;
		else if (!(c & 1) && is_cond_branch(i) && !l)
			l = live_at(t, branch_target(i, pc + 4ull * k), 0);
		l = (c & 1) || (l && !(c & 2));
		t->live[k] = (u8)l;
	}
	u16 map[JIT_MAXI];
	u32 done = 0;
	int r = 1;
	memset(t->canon, 0, sizeof t->canon);
	for (t->k = 0; t->k < n;) {
		u32 k = t->k, i = t->code[k];
		u8 *s = t->a.p;
		t->at[k] = (u32)(s - t->a.start);
		t->canon[k] = !t->live[k] || !t->fl;
		t->mk = F_NONE;
		int pass = 0;
		if (a64_jit_lo > 0 || a64_jit_hi < 65536) {
			u32 h = ((u32)(pc_of(t, k) & 0xffffff) >> 2) * 2654435761u >> 16;
			pass = h < a64_jit_lo || h >= a64_jit_hi;
			if (!pass && a64_jit_hi - a64_jit_lo == 1)
				fprintf(stderr, "a64jit: 絞った命令 %08x (pc %#llx)\n", i, (unsigned long long)pc_of(t, k));
		}
		switch (pass && (BITS(i, 28, 26) != 5 || ((i >> 24) == 0xd5 && !ends_block(i))) ? 0 : BITS(i, 28, 25)) {
		case 8: case 9: r = dp_imm(t, i); break;
		case 10: case 11: r = branch(t, i); break;
		case 4: case 6: case 12: case 14: r = ldst(t, i); break;
		case 5: case 13: r = dp_reg(t, i); break;
		case 7: case 15: r = simd(t, i); break;
		default: r = 0;
		}
		if (r == 0) {
			if (t->a.p != s && !t->a.over) {
				/* 途中まで書いてから断った: 書いたものを捨てる (フラグの状態は変えていない約束) */
				t->a.p = s;
				while (t->a.nrel && (t->a.rel[t->a.nrel - 1] & ~REL_PC) >= t->at[k])
					t->a.nrel--;
			}
			do_interp(t);
			r = ends_block(i) ? -1 : 1;
			if (r < 0) {
				e8(&t->a, 0x0f); /* 戻らないはず */
				e8(&t->a, 0x0b);
			}
		}
		u32 used = r < 0 ? 1 : (u32)r;
		map[k] = (u16)((t->a.p - s) << 4 | t->mk);
		for (u32 m = 1; m < used; m++) {
			map[k + m] = 0;
			t->at[k + m] = (u32)(t->a.p - t->a.start);
		}
		t->k += used;
		done = t->k;
		if (r < 0)
			break;
	}
	t->at[done] = (u32)(t->a.p - t->a.start);
	if (r >= 0) { /* 続きは別のブロック */
		t->k = done - 1;
		if (t->fl && live_at(t, pc + 4ull * done, 0))
			fl_save(t);
		x_link(t, -1, pc + 4ull * done);
	}
	/* めったに通らない所 */
	for (u32 c = 0; c < t->ncold; c++) {
		struct as *a = &t->a;
		for (int f = 0; f < 3 && t->cold[c].from[f]; f++) {
			u32 d = (u32)(a->p - t->cold[c].from[f]);
			memcpy(t->cold[c].from[f] - 4, &d, 4);
		}
		switch (t->cold[c].kind) {
		case COLD_INTERP:
			x_movpc(a, RAX, t->cold[c].pc);
			x_calls(a, t->cls[t->cold[c].k] ? S_interpf : S_interp); /* フラグも書く命令 (FJCVTZS) */
			e8(a, 0xe9);
			e32(a, (u32)(t->cold[c].back - (a->p + 4)));
			break;
		case COLD_STOP:
			x_movpc(a, RAX, t->cold[c].pc);
			x_jmps(a, S_stop);
			break;
		case COLD_MISSCALL:
			x_calls(a, S_miss);
			e8(a, 0xe9);
			e32(a, (u32)(t->cold[c].back - (a->p + 4)));
			break;
		default:
			x_jmps(a, S_retmiss);
		}
	}
	struct jlink *lk = t->nlink ? jit_meta(t->nlink * sizeof *lk) : NULL;
	for (u32 c = 0; c < t->nlink; c++) {
		struct as *a = &t->a;
		u32 stub = (u32)(a->p - a->start), d = stub - (t->link[c].site + 4);
		memcpy(a->start + t->link[c].site, &d, 4);
		x_calls(a, S_link);
		e32(a, c);
		add_rel(a, REL_PC);
		e64(a, t->link[c].target);
		if (lk)
			lk[c] = (struct jlink){.site = t->link[c].site, .stub = stub, .target = t->link[c].target};
	}
	if (t->a.over == 2) {
		fprintf(stderr, "a64jit: 短い分岐が届かない (pc %#llx)\n", (unsigned long long)pc);
		abort();
	}
	if (t->a.over) {
		if (max == 1) {
			a64_jstat.full++;
			return NULL;
		}
		max = max > 8 ? max / 4 : 1;
		goto retry;
	}
	/* 入口: 頭、BL の後、中へ戻る分岐の先 */
	struct jpos ent[JIT_MAXI];
	u32 ne = 0;
	u8 want[JIT_MAXI] = {1};
	for (u32 c = 0; c < t->nland; c++)
		if (t->land[c].idx < done)
			want[t->land[c].idx] = 1;
	for (u32 c = 0; c < t->nlink; c++) {
		u64 d = (t->link[c].target - pc) / 4;
		if (t->link[c].target >= pc && d < done && t->canon[d])
			want[d] = 1;
	}
	for (u32 k = 0; k < done; k++)
		if (want[k] && (k == 0 || t->canon[k]))
			ent[ne++] = (struct jpos){t->at[k], k};
	struct jblk *b = jit_meta(sizeof *b);
	u16 *mp = jit_meta(done * sizeof *mp);
	struct jpos *e2 = jit_meta(ne * sizeof *e2), *l2 = t->nland ? jit_meta(t->nland * sizeof *l2) : NULL;
	u32 *rl = t->a.nrel ? jit_meta(t->a.nrel * sizeof *rl) : NULL;
	if (!b || !mp || !e2 || (t->nland && !l2) || (t->a.nrel && !rl) || (t->nlink && !lk)) {
		a64_jstat.full++;
		return NULL;
	}
	memcpy(mp, map, done * sizeof *mp);
	memcpy(e2, ent, ne * sizeof *e2);
	if (l2)
		memcpy(l2, t->land, t->nland * sizeof *l2);
	if (rl)
		memcpy(rl, t->a.rel, t->a.nrel * sizeof *rl);
	*b = (struct jblk){.pc = pc, .host = t->a.start, .size = (u32)(t->a.p - t->a.start), .n = (u16)done, .nlink = (u16)t->nlink, .nent = (u16)ne,
			   .nland = (u16)t->nland, .nrel = (u16)t->a.nrel, .map = mp, .link = lk, .ent = e2, .land = l2, .rel = rl};
	for (u32 c = 0; c < t->nlink; c++)
		lk[c].from = b;
	jit_ptr = t->a.p;
	jit_publish(b);
	a64_jstat.trans_tsc += __rdtsc() - t0;
	return b;
}

/* --- 走る --- */
static u32 to_jf(u32 nz)
{
	return (nz >> 31) << 15 | (nz >> 30 & 1) << 14 | (~nz >> 29 & 1) << 8 | (nz >> 28 & 1);
}
static u32 to_nzcv(u32 jf)
{
	return (jf >> 15 & 1) << 31 | (jf >> 14 & 1) << 30 | (~jf >> 8 & 1) << 29 | (jf & 1) << 28;
}
static u32 mx_of(u32 fpcr)
{
	static const u32 rc[4] = {0, _MM_ROUND_UP, _MM_ROUND_DOWN, _MM_ROUND_TOWARD_ZERO};
	return 0x1f80 | rc[fpcr >> 22 & 3] | (fpcr >> 24 & 1 ? _MM_FLUSH_ZERO_ON | 0x40 : 0);
}
static u32 mx_sticky(u32 mx)
{
	return (mx & 1) | (mx >> 1 & 2); /* IE → IOC、ZE → DZC */
}

/* インタプリタで 1 命令 (S_interp から) */
static __attribute__((used)) u32 jit_step(struct a64_jthr *j)
{
	struct a64_cpu *c = &j->cpu;
	u32 mx = _mm_getcsr(), i = *(const volatile u32 *)(uintptr_t)c->pc;
	if ((i & 0xffdfffc0) == 0xd51b4400) { /* MRS / MSR FPCR、FPSR */
		c->fpsr |= mx_sticky(mx);
		enum a64_stop r = a64_step(c);
		_mm_setcsr(mx_of(c->fpcr));
		return r;
	}
	a64_jstat.steps++;
	if (a64_jit_count) {
		extern void a64_jit_note(u32 insn);
		a64_jit_note(i);
	}
	enum a64_stop r = a64_step(c);
	_mm_setcsr(mx);
	return r;
}
static __attribute__((used)) u32 jit_stepf(struct a64_jthr *j)
{
	j->cpu.nzcv = to_nzcv(j->jf);
	u32 r = jit_step(j);
	j->jf = to_jf(j->cpu.nzcv);
	return r;
}

/* pc のコードを見つけるか作る。無理なら NULL。ゲストのメモリを読むのは錠の外 */
static u8 *find(struct a64_jthr *j, u64 pc, struct jlink *l)
{
	u8 *h = NULL;
	if (a64_hot_state == 1 && pc - a64_hot_lo < a64_hot_hi - a64_hot_lo)
		a64_hot_check();
	AcquireSRWLockShared(&jit_lock);
	struct jent *e = ent_find(pc);
	if (e)
		h = e->host;
	if (h && !l) {
		j->jc[pc >> 2 & (A64_JC_N - 1)].host = (u64)(uintptr_t)h;
		__atomic_store_n(&j->jc[pc >> 2 & (A64_JC_N - 1)].pc, pc, __ATOMIC_RELEASE);
	}
	ReleaseSRWLockShared(&jit_lock);
	if (h && !l)
		return h;
	u64 *page = (u64 *)(((uintptr_t)j->page + 63) & ~(uintptr_t)63);
	if (!h) {
		const volatile u64 *g = (const volatile u64 *)(uintptr_t)(pc & ~0xfffull);
		(void)*(const volatile u32 *)(uintptr_t)pc; /* 無いページなら、ここで pc の番地のフォルトになる */
		for (int k = 0; k < 512; k++)
			page[k] = g[k];
	}
	AcquireSRWLockExclusive(&jit_lock);
	e = ent_find(pc);
	if (!e && !h) {
		struct jpage *pg = jit_page(pc & ~0xfffull, 1);
		if (pg && pg->bytes && memcmp(pg->bytes, page, 4096)) {
			/* 知らないうちに中身が変わっていた: 前の変換と混ぜて取っておけない */
			pg->bytes = NULL;
			pg->aot_tried = 2;
			keep0.broken |= (u8 *)pg < keep0.meta;
		}
		if (pg && !pg->aot_tried && a64_aot_on()) {
			pg->aot_tried = 1;
			pg->bytes = jit_meta(4096);
			if (pg->bytes)
				memcpy(pg->bytes, page, 4096);
			if (a64_aot_load(pg, (const u8 *)page))
				e = ent_find(pc);
		}
		if (!e && jit_translate(pc, (const u32 *)(const void *)page))
			e = ent_find(pc);
	}
	if (e) {
		h = e->host;
		if (l) {
			if (!l->from->dead && !l->to && l->target == pc)
				link_to(l, e);
		} else {
			j->jc[pc >> 2 & (A64_JC_N - 1)].host = (u64)(uintptr_t)h;
			__atomic_store_n(&j->jc[pc >> 2 & (A64_JC_N - 1)].pc, pc, __ATOMIC_RELEASE);
		}
	} else {
		h = NULL;
	}
	int save = a64_aot_on() && !l && a64_jstat.blocks - a64_jstat.aot_blocks - find_since > 20000;
	if (save)
		find_since = (u32)(a64_jstat.blocks - a64_jstat.aot_blocks);
	ReleaseSRWLockExclusive(&jit_lock);
	if (save) /* 長く動くプロセスは、終わりを待たずに */
		a64_aot_save((u64)4 << 20);
	return h;
}
/* 共通の部分から: cpu.pc の続きのコードの番地を返す。data は S_link の後ろに置いた番号 (無ければ NULL)。0 なら status で抜ける */
static __attribute__((used)) u8 *jit_resolve(struct a64_jthr *j, const u8 *data)
{
	struct a64_cpu *c = &j->cpu;
	a64_jstat.resolves++;
	if (*j->stop) {
		j->status = A64_LIMIT;
		return NULL;
	}
	if (c->pc & 3) {
		j->status = A64_ALIGN;
		return NULL;
	}
	struct jlink *l = NULL;
	if (data) {
		struct jblk *b = blk_at(data);
		u32 k;
		memcpy(&k, data, 4);
		if (b && k < b->nlink)
			l = &b->link[k];
	}
	u8 *h = find(j, c->pc, l);
	if (!h)
		j->status = A64_OK; /* インタプリタで */
	return h;
}

void a64_jit_abandon(struct a64_jthr *j)
{
	j->in_jit = 0;
	if (j->host_mxcsr)
		_mm_setcsr(j->host_mxcsr);
}
enum a64_stop a64_jit_run(struct a64_jthr *j)
{
	struct a64_cpu *c = &j->cpu;
	typedef u32 (*enter_fn)(struct a64_jthr *, u8 *);
	if (c->pc & 3)
		return A64_ALIGN;
	if (*j->stop)
		return A64_LIMIT;
	u8 *h = find(j, c->pc, NULL);
	if (!h)
		return a64_run(c, 4096);
	j->jf = to_jf(c->nzcv);
	j->host_mxcsr = _mm_getcsr();
	j->mxcsr = mx_of(c->fpcr);
	__atomic_signal_fence(__ATOMIC_SEQ_CST);
	j->in_jit = 1;
	u32 r = ((enter_fn)(void *)S_enter)(j, h);
	c->nzcv = to_nzcv(j->jf);
	c->fpsr |= mx_sticky(j->mxcsr);
	__atomic_signal_fence(__ATOMIC_SEQ_CST);
	j->in_jit = 0;
	return r == A64_OK ? A64_LIMIT : (enum a64_stop)r;
}

int a64_jit_fault(struct a64_jthr *j, const void *context)
{
	const CONTEXT *x = context;
	struct a64_cpu *c = &j->cpu;
	if (!j->in_jit)
		return 0;
	const u8 *rip = (const u8 *)(uintptr_t)x->Rip;
	c->nzcv = to_nzcv(j->jf);
	c->fpsr |= mx_sticky(x->MxCsr);
	if (rip < jit_stubs_end || rip >= jit_end)
		return 0; /* 共通の部分から呼んだ関数の中: cpu は揃っている */
	const struct jblk *b = blk_at(rip);
	if (!b)
		return 0;
	u32 off = (u32)(rip - b->host), at = 0, k = 0;
	while (k < b->n && at + (b->map[k] >> 4) <= off)
		at += b->map[k++] >> 4;
	if (k == b->n)
		return 0;
	u32 f = (u32)x->EFlags, cf = f & 1, pf = f >> 2 & 1, zf = f >> 6 & 1, jf = (f >> 7 & 1) << 15 | zf << 14 | (f >> 11 & 1);
	switch (b->map[k] & 15) {
	case F_SUB: c->nzcv = to_nzcv(jf | cf << 8); break;
	case F_ADD: c->nzcv = to_nzcv(jf | (cf ^ 1) << 8); break;
	case F_FPA: c->nzcv = to_nzcv(pf ? 1 : zf ? 0x4000 : cf ? 0x8100 : 0); break;
	case F_FPB: c->nzcv = to_nzcv(pf ? 1 : zf ? 0x4000 : cf ? 0 : 0x8100); break;
	}
	c->pc = b->pc + 4ull * k;
	const DWORD64 *g = &x->Rax;
	for (int r = 0; r < 32; r++) {
		if (gmap[r] >= 0)
			*(r == 31 ? &c->sp : &c->x[r]) = g[(int)gmap[r]];
		if (vmap[r] >= 0)
			memcpy(&c->v[r], &(&x->Xmm0)[(int)vmap[r]], 16);
	}
	return 1;
}

/*
 * 印の付いた番地 (TBI。interp.c の UA) は x86 では使えない形なので、変換したコードは #GP になる。その命令だけをインタプリタに渡し、次の命令から続ける。
 * 番地が本当に悪い時は、インタプリタの中でもう一度例外になる (その時は in_jit でもコードの外なので 0 を返す)
 */
int a64_jit_tbi(struct a64_jthr *j, void *context)
{
	CONTEXT *x = context;
	if (!a64_jit_fault(j, x))
		return 0;
	a64_jstat.tbi++;
	j->jf = to_jf(j->cpu.nzcv);
	x->Rip = (u64)(uintptr_t)S_tbi;
	return 1;
}

u64 jit_stamp(void)
{
	static const char when[] = __DATE__ " " __TIME__;
	u64 h = 0xcbf29ce484222325ull;
	for (const char *p = when; *p; p++)
		h = (h ^ (u8)*p) * 0x100000001b3ull;
	u8 *const s[] = {S_interp, S_interpf, S_link, S_miss, S_retmiss, S_stop, S_svc};
	for (size_t k = 0; k < sizeof s / sizeof *s; k++)
		h = (h ^ (u64)(s[k] - jit_base)) * 0x100000001b3ull;
	return h;
}

/* --- 共通の部分 --- */
static void spill(struct as *a, int load)
{
	for (int r = 0; r < 32; r++)
		if (gmap[r] >= 0)
			x_op(a, W1, load ? 0x8b : 0x89, gmap[r], Mem(RBP, OFF_X(r)), 0);
	for (int r = 0; r < 32; r++)
		if (vmap[r] >= 0)
			v_op(a, 0, 0, load ? 0x0110 : 0x0111, vmap[r], 0, Mem(RBP, OFF_V(r)), 0);
}
static void call_c(struct as *a, const void *fn)
{
	x_mov(a, W1, RCX, R(RBP));
	e8(a, 0x48);
	e8(a, 0xb8);
	e64(a, (u64)(uintptr_t)fn);
	e8(a, 0xff);
	e8(a, 0xd0);
}
static void make_stubs(void)
{
	struct as A = {.p = jit_base, .start = jit_base, .pool = jit_base}, *a = &A;
	/* 定数 (jit_simd.h の P_*) */
	memcpy(a->p, pool_data, sizeof pool_data);
	a->p += (sizeof pool_data + 63) & ~(size_t)63;
	static const u8 sv[8] = {RBX, RBP, RSI, RDI, R12, R13, R14, R15};
	/* u32 S_enter(j, 入口) */
	S_enter = a->p;
	for (int k = 0; k < 8; k++)
		x_op(a, 0, 0xff, 6, R(sv[k]), 0);
	x_lea(a, W1, RSP, Mem(RSP, -168));
	for (int k = 0; k < 10; k++)
		v_op(a, 0, 0, 0x0111, 6 + k, 0, Mem(RSP, 16 * k), 0);
	x_mov(a, W1, RBP, R(RCX));
	x_store(a, W1, Mem(RBP, JO(host_rsp)), RSP);
	/* 戻り番地を積む所。いちばん下には、どの番地とも合わない 1 を置く */
	x_lea(a, W1, RSP, Mem(RSP, -32));
	x_op(a, W1, 0xc7, 0, Mem(RSP, 8), 4);
	e32(a, 1);
	x_store(a, W1, Mem(RBP, JO(ras_base)), RSP);
	x_lea(a, W1, RAX, Mem(RSP, -RAS_BYTES));
	x_store(a, W1, Mem(RBP, JO(ras_lim)), RAX);
	x_op(a, 0, 0x01ae, 2, Mem(RBP, JO(mxcsr)), 0);
	x_mov(a, W1, RAX, R(RDX));
	spill(a, 1);
	x_op(a, 0, 0xff, 4, R(RAX), 0);

	u8 *leave_; /* status を返して抜ける (cpu は揃っている) */
	leave_ = a->p = (u8 *)(((uintptr_t)a->p + 15) & ~(uintptr_t)15);
	x_mov(a, W1, RSP, Mem(RBP, JO(host_rsp)));
	x_op(a, 0, 0x01ae, 3, Mem(RBP, JO(mxcsr)), 0);
	x_op(a, 0, 0x01ae, 2, Mem(RBP, JO(host_mxcsr)), 0);
	x_mov(a, 0, RAX, Mem(RBP, JO(status)));
	for (int k = 0; k < 10; k++)
		v_op(a, 0, 0, 0x0110, 6 + k, 0, Mem(RSP, 16 * k), 0);
	x_lea(a, W1, RSP, Mem(RSP, 168));
	for (int k = 7; k >= 0; k--)
		x_op(a, 0, 0x8f, 0, R(sv[k]), 0);
	e8(a, 0xc3);

	u8 *bad = a->p; /* eax = status */
	x_store(a, 0, Mem(RBP, JO(status)), RAX);
	x_jmps(a, leave_);
	for (int f = 0; f < 2; f++) {
		a->p = (u8 *)(((uintptr_t)a->p + 15) & ~(uintptr_t)15);
		*(f ? &S_interpf : &S_interp) = a->p;
		x_store(a, W1, Mem(RBP, JO(cpu.pc)), RAX);
		spill(a, 0);
		x_lea(a, W1, RSP, Mem(RSP, -40));
		call_c(a, f ? (const void *)jit_stepf : (const void *)jit_step);
		x_lea(a, W1, RSP, Mem(RSP, 40));
		x_test(a, 0, RAX, RAX);
		e8(a, 0x0f);
		e8(a, 0x85);
		e_srel(a, bad, 0);
		spill(a, 1);
		e8(a, 0xc3);
	}
	for (int f = 0; f < 2; f++) { /* S_stop、S_svc: rax = pc */
		a->p = (u8 *)(((uintptr_t)a->p + 15) & ~(uintptr_t)15);
		*(f ? &S_svc : &S_stop) = a->p;
		x_store(a, W1, Mem(RBP, JO(cpu.pc)), RAX);
		spill(a, 0);
		x_op(a, 0, 0xc7, 0, Mem(RBP, JO(status)), 4);
		e32(a, f ? A64_SVC : A64_LIMIT);
		x_jmps(a, leave_);
	}
	/* 続きを探す: rcx = j、rdx = 番号の場所 */
	a->p = (u8 *)(((uintptr_t)a->p + 15) & ~(uintptr_t)15);
	u8 *go = a->p;
	spill(a, 0);
	u8 *go2 = a->p;
	x_lea(a, W1, RSP, Mem(RSP, -32));
	call_c(a, (const void *)jit_resolve);
	x_lea(a, W1, RSP, Mem(RSP, 32));
	x_test(a, W1, RAX, RAX);
	e8(a, 0x0f);
	e8(a, 0x84);
	e_srel(a, leave_, 0);
	spill(a, 1);
	x_op(a, 0, 0xff, 4, R(RAX), 0);

	a->p = (u8 *)(((uintptr_t)a->p + 15) & ~(uintptr_t)15);
	S_link = a->p; /* call の後ろに、つなぐ所の番号 (4 バイト) と行き先 (8 バイト) */
	e8(a, 0x5a);   /* pop %rdx */
	x_mov(a, W1, RAX, Mem(RDX, 4));
	x_store(a, W1, Mem(RBP, JO(cpu.pc)), RAX);
	x_jmps(a, go);

	a->p = (u8 *)(((uintptr_t)a->p + 15) & ~(uintptr_t)15);
	S_retmiss = a->p; /* rax = 戻り先。積んだものとは違った: 全部捨てて表を引く */
	x_mov(a, W1, RSP, Mem(RBP, JO(ras_base)));
	x_mov(a, W1, RDX, Mem(RBP, JO(stop)));
	x_alui(a, 0, A_CMP, Mem(RDX, 0), 0);
	u8 *m1 = x_jshort(a, CC_NE);
	x_jcidx(a);
	x_alu(a, W1, A_CMP, RAX, jc_opd(JC_PC));
	u8 *m2 = x_jshort(a, CC_NE);
	x_op(a, 0, 0xff, 4, jc_opd(JC_HOST), 0);
	x_here(a, m1);
	x_here(a, m2);
	S_miss = a->p; /* rax = 行き先 */
	x_store(a, W1, Mem(RBP, JO(cpu.pc)), RAX);
	x_movi(a, RDX, 0);
	x_jmps(a, go);
	a->p = (u8 *)(((uintptr_t)a->p + 15) & ~(uintptr_t)15);
	S_tbi = a->p; /* a64_jit_tbi が例外から向ける。cpu は揃っている: 1 命令をインタプリタで進め、続きを探す */
	x_lea(a, W1, RSP, Mem(RSP, -32));
	call_c(a, (const void *)jit_stepf);
	x_lea(a, W1, RSP, Mem(RSP, 32));
	x_test(a, 0, RAX, RAX);
	e8(a, 0x0f);
	e8(a, 0x85);
	e_srel(a, bad, 0);
	x_movi(a, RDX, 0);
	x_jmps(a, go2);
	if (a->over == 2)
		abort();
	jit_stubs_end = jit_ptr = (u8 *)(((uintptr_t)a->p + 63) & ~(uintptr_t)63);
}

int a64_jit_init(u64 hint, size_t size)
{
	unsigned r[4];
	if (jit_base)
		return 1;
	__cpuid(1, r[0], r[1], r[2], r[3]);
	if ((r[2] & (1u << 12 | 1u << 27 | 1u << 28 | 1u << 20)) != (1u << 12 | 1u << 27 | 1u << 28 | 1u << 20))
		return 0; /* FMA、OSXSAVE、AVX、SSE4.2 */
	int feat = (r[2] >> 25 & 1 ? FEAT_AES : 0) | (r[2] >> 1 & 1 ? FEAT_CLMUL : 0);
	__cpuid_count(7, 0, r[0], r[1], r[2], r[3]);
	if ((r[1] & (1u << 3 | 1u << 5 | 1u << 8)) != (1u << 3 | 1u << 5 | 1u << 8)) /* BMI1、AVX2、BMI2 */
		return 0;
	feat |= (r[2] >> 8 & 1 ? FEAT_GFNI : 0) | (r[1] >> 29 & 1 ? FEAT_SHA : 0);
	jit_feat = feat;
	/* コード、帳簿、ブロックの一覧を続けて 1 つの予約に (ほかの割り当てと混ざると、ゲストの番地とぶつかりうる) */
	size_t all = size + META_RESERVE + BLK_MAX * sizeof *blks;
	u8 *p = hint ? VirtualAlloc((void *)(uintptr_t)hint, all, MEM_RESERVE, PAGE_NOACCESS) : NULL;
	if (!p)
		p = VirtualAlloc(NULL, all, MEM_RESERVE, PAGE_NOACCESS);
	if (!p)
		return 0;
	meta_base = meta_ptr = meta_commit = p + size;
	blks = (struct jblk **)(void *)(p + size + META_RESERVE);
	ents = jit_meta(ENT_N * sizeof *ents);
	pgs = jit_meta(PG_N * sizeof *pgs);
	trp = jit_meta(sizeof *trp);
	note = jit_meta(4096 * sizeof *note);
	meta_keep = meta_ptr;
	if (!ents || !pgs || !trp || !note)
		return 0;
	jit_ptr = jit_commit = p;
	jit_end = p + size;
	if (!jit_room(0x10000))
		return 0;
	jit_base = p;
	make_stubs();
	return 1;
}
void a64_jit_thread(struct a64_jthr *j, const volatile int32_t *stop)
{
	static const volatile int32_t never;
	j->stop = stop ? stop : &never;
	j->cpu.icache_inval = on_ic_ivau;
	j->in_jit = 0;
	AcquireSRWLockExclusive(&jit_lock);
	for (int k = 0; k < A64_JC_N; k++)
		j->jc[k].pc = 1;
	if (!j->listed) {
		j->listed = 1;
		j->next = threads;
		threads = j;
	}
	ReleaseSRWLockExclusive(&jit_lock);
}
u64 a64_jit_base(void)
{
	return (u64)(uintptr_t)jit_base;
}
void a64_jit_reset(void)
{
	AcquireSRWLockExclusive(&jit_lock);
	memset(ents, 0, ENT_N * sizeof *ents);
	memset(pgs, 0, PG_N * sizeof *pgs);
	jit_pages = NULL;
	nblk = 0;
	meta_ptr = meta_keep;
	jit_ptr = jit_stubs_end;
	thr_flush();
	ReleaseSRWLockExclusive(&jit_lock);
}

/* --- 使い回し (ydkproc を次のゲストのプロセスに渡す。a64run.c の ydk_a64_clean) --- */
void a64_jit_mark(void)
{
	AcquireSRWLockExclusive(&jit_lock);
	keep0.code = jit_ptr;
	keep0.meta = meta_ptr;
	keep0.nblk = nblk;
	keep0.st = a64_jstat;
	keep0.broken = 0;
	ReleaseSRWLockExclusive(&jit_lock);
}
/* [from, to) を 0 にする。1 MB より先は Windows に返す */
static int wipe(u8 *from, u8 *to, u8 **commit)
{
	u8 *k = (u8 *)(((uintptr_t)from + (1 << 20) + 4095) & ~(uintptr_t)4095);
	if (*commit > k) {
		if (!VirtualFree(k, (size_t)(*commit - k), MEM_DECOMMIT))
			return 0;
		*commit = k;
	}
	to = to > k ? k : to;
	if (to > from)
		memset(from, 0, (size_t)(to - from));
	return 1;
}
int a64_jit_rewind(int keep)
{
	if (!jit_base || !keep0.code)
		return -1;
	AcquireSRWLockExclusive(&jit_lock);
	u8 *const code = jit_ptr, *const meta = meta_ptr;
	keep = keep && !keep0.broken;
	if (keep) {
#define NEWER(p) ((const u8 *)(p) >= keep0.meta)
		/* 表も一覧も頭に足していくので、新しいものは頭に固まっている */
		for (u32 h = 0; h < ENT_N; h++)
			while (ents[h] && NEWER(ents[h]))
				ents[h] = ents[h]->next;
		for (u32 h = 0; h < PG_N; h++)
			while (pgs[h] && NEWER(pgs[h]))
				pgs[h] = pgs[h]->next;
		while (jit_pages && NEWER(jit_pages))
			jit_pages = jit_pages->all;
		for (struct jpage *p = jit_pages; p; p = p->all) {
			while (p->first && NEWER(p->first))
				p->first = p->first->page_next;
			p->nblk = p->fresh = 0;
			for (const struct jblk *b = p->first; b; b = b->page_next)
				p->nblk++;
		}
		/* 残すブロックと、消すブロックの間のつなぎ */
		for (size_t i = 0; i < keep0.nblk; i++) {
			struct jblk *b = blks[i];
			for (int k = 0; k < b->nlink; k++)
				if (b->link[k].to && NEWER(b->link[k].to))
					unlink_site(&b->link[k]);
			for (struct jlink **h = &b->in; *h;)
				if (NEWER(*h))
					*h = (*h)->in_next;
				else
					h = &(*h)->in_next;
		}
#undef NEWER
		nblk = keep0.nblk;
		jit_ptr = keep0.code;
		meta_ptr = keep0.meta;
		a64_jstat = keep0.st;
	} else {
		memset(ents, 0, ENT_N * sizeof *ents);
		memset(pgs, 0, PG_N * sizeof *pgs);
		jit_pages = NULL;
		nblk = 0;
		jit_ptr = jit_stubs_end;
		meta_ptr = meta_keep;
		a64_jstat = (struct a64_jstat){0};
	}
	memset((void *)(uintptr_t)regs, 0, sizeof regs);
	for (struct jpage *p = jit_pages; p; p = p->all)
		regs[p->base >> 21 & (REG_N - 1)] = 1;
	threads = NULL;
	find_since = 0;
	int ok = wipe(jit_ptr, code, &jit_commit) && wipe(meta_ptr, meta, &meta_commit);
	ReleaseSRWLockExclusive(&jit_lock);
	return ok ? keep : -1;
}

/* --- 数える --- */
void a64_jit_note(u32 i)
{
	/* レジスタの番号と即値を落とした形で数える */
	unsigned g = BITS(i, 28, 25);
	u32 key = g == 7 || g == 15 ? (BIT(i, 21) ? i & 0xffe0fc00 : i & 0xffe0fc00) : (g & 5) == 4 ? i & 0xffe0fc00 : i & 0xffe0fc00;
	if ((g == 7 || g == 15) && BITS(i, 11, 10) == 2 && BIT(i, 21))
		key = i & 0xfffffc00;
	if ((i >> 24 & 0xfe) == 0xd4)
		key = i & 0xffffffe0;
	u32 h = key * 2654435761u >> 20;
	for (int k = 0; k < 4096; k++, h = (h + 1) & 4095) {
		if (!note[h].key)
			note[h].key = key, note[h].insn = i;
		if (note[h].key == key) {
			note[h].n++;
			return;
		}
	}
}
void a64_jit_print(void *file)
{
	FILE *f = file;
	const struct a64_jstat *s = &a64_jstat;
	fprintf(f, "a64jit: ブロック %llu、命令 %llu、コード %llu KB、変換 %.2f ms、探す %llu、つなぐ %llu、インタプリタへ %llu、捨てる %llu、あふれ %llu、印の付いた番地 %llu\n",
		(unsigned long long)s->blocks, (unsigned long long)s->insns, (unsigned long long)s->code >> 10, (double)s->trans_tsc / 3.9e6, (unsigned long long)s->resolves,
		(unsigned long long)s->links, (unsigned long long)s->steps, (unsigned long long)s->invals, (unsigned long long)s->full, (unsigned long long)s->tbi);
	fprintf(f, "a64jit: AOT: ページ %llu、ブロック %llu、無かったページ %llu、書いたページ %llu、%.2f ms、前もって入れたページ %llu (状態 %ld)\n", (unsigned long long)s->aot_pages,
		(unsigned long long)s->aot_blocks, (unsigned long long)s->aot_miss, (unsigned long long)s->aot_saved, (double)s->aot_tsc / 3.9e6,
		(unsigned long long)s->hot_pages, a64_hot_state);
	for (int k = 0; a64_jit_count && k < 40; k++) {
		int best = -1;
		for (int h = 0; h < 4096; h++)
			if (note[h].n && (best < 0 || note[h].n > note[best].n))
				best = h;
		if (best < 0)
			break;
		fprintf(f, "a64jit: 渡した %10llu  %08x (例 %08x)\n", (unsigned long long)note[best].n, note[best].key, note[best].insn);
		note[best].n = 0;
	}
	fflush(f);
}
