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
 * - コードの置き場は区画に分けて使い回す (下の「区画」)。区画が 1 つ (先に変換する道具) なら使い回さず、使い切ったら、新しいコードはインタプリタで走る
 */
#include "jit_int.h"
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <x86intrin.h>
#include <cpuid.h>

#define BITS(v, hi, lo) (((v) >> (lo)) & ((1u << ((hi) - (lo) + 1)) - 1))
#define BIT(v, n) (((v) >> (n)) & 1u)
/*
 * 戻り番地を積む所の大きさ。64 KB の境目のすぐ下に置くので (S_enter)、空きがあるかは rsp のビット RAS_BIT で分かる (1: ある。ras_push)。
 * 境目にそろえる分、ホストのスタックを最大 64 KB 余計に使う
 */
#define RAS_BIT 15
#define RAS_BYTES (1 << RAS_BIT)

SRWLOCK jit_lock = SRWLOCK_INIT;
u8 *jit_base, *jit_ptr, *jit_end, *jit_stubs_end, *jit_aux, *jit_linkcall;
/* 基点 (jit.h の a64_jit_bbase)。変換したコードは、スレッドの状態にある写し (a64_jthr.bbase) を読む */
u64 jit_bbase, jit_bbase_bin;
int jit_bemit;
/*
 * 0 でなければ: 基点からこの大きさの内が、開いた共有キャッシュの分のファイルの範囲 (a64_dsc_attach が入れる。小さくはならない)。ファイルのコードは、
 * 範囲の内への BL の前で戻り番地の積みすぎを見ないので、ここでふつうに変換するブロックは、頭で見る (ras_check)
 */
u64 jit_bspan;
int jit_dmap;
static u8 *jit_commit;
struct jpage *jit_pages;
int jit_feat;
static int jit_f16c; /* F16C (半精度の変換)。鍵 (jit_feat) には入れない: AVX2 のある CPU にはいつもある。無ければインタプリタに渡すだけ */
struct a64_jstat a64_jstat;
int a64_jit_count;
u32 a64_jit_lo = 0, a64_jit_hi = 65536;
int (*a64_jit_cut)(uint64_t pc);
int a64_jit_cut_ext;
int (*a64_jit_canlink)(uint64_t pc);
unsigned a64_jit_pmax;
static struct a64_jthr *threads;
static void bbase_set(struct a64_jthr *j)
{
	j->bbase[0] = jit_bbase;
	j->bbase[1] = jit_bbase + ((u64)1 << 32);
	j->bbase2 = jit_bbase + ((u64)2 << 32);
	j->bbase_bin = jit_bbase_bin;
}
/*
 * 基点を決める (jit.h)。走っているスレッドの写しも、ここで書く: 基点から作ったコードは、この後で置かれる (a64_dsc_attach の後の a64_aot_load) ので、
 * そのコードに入るスレッドは、先に書いたこの値を読む (x86 では、1 つのスレッドの書き込みは、書いた順にほかから見える)
 */
void a64_jit_bbase(u64 base, int emit)
{
	AcquireSRWLockExclusive(&jit_lock);
	jit_bbase = base;
	jit_bemit = emit;
	for (struct a64_jthr *j = threads; j; j = j->next)
		bbase_set(j);
	ReleaseSRWLockExclusive(&jit_lock);
}
void a64_jit_bbase_bin(u64 base)
{
	AcquireSRWLockExclusive(&jit_lock);
	const int changed = jit_bbase_bin != base;
	jit_bbase_bin = base;
	for (struct a64_jthr *j = threads; j; j = j->next) {
		j->bbase_bin = base;
		if (changed) {
			if (j->jc_decom) {
				for (int k = 0; k < 182; k++)
					j->jc[k].pc = 0;
				for (int k = 4023; k < A64_JC_N; k++)
					j->jc[k].pc = 0;
			} else {
				memset(j->jc, 0, sizeof j->jc);
			}
		}
	}
	ReleaseSRWLockExclusive(&jit_lock);
}

#define FEAT_GFNI 1
#define FEAT_SHA 2
#define FEAT_AES 4
#define FEAT_CLMUL 8

/* 共通の部分 (置き場の頭) の中の番地 */
static u8 *S_enter, *S_interp, *S_interpf, *S_link, *S_miss, *S_retmiss, *S_retmiss30, *S_stop, *S_stopk, *S_svc, *S_tbi, *S_callmiss, *S_svcfast;
static int (*svc_fast_cb)(struct a64_jthr *);
static void stubs_set(struct a64_jthr *j)
{
	j->stubs[JS_INTERP] = (u64)(uintptr_t)S_interp;
	j->stubs[JS_INTERPF] = (u64)(uintptr_t)S_interpf;
	j->stubs[JS_STOP] = (u64)(uintptr_t)S_stop;
	j->stubs[JS_STOPK] = (u64)(uintptr_t)S_stopk;
	j->stubs[JS_SVC] = (u64)(uintptr_t)S_svc;
	j->stubs[JS_MISS] = (u64)(uintptr_t)S_miss;
	j->stubs[JS_RETMISS] = (u64)(uintptr_t)S_retmiss;
	j->stubs[JS_RETMISS30] = (u64)(uintptr_t)S_retmiss30;
	j->stubs[JS_LINK] = (u64)(uintptr_t)S_link;
	j->stubs[JS_LINKCALL] = (u64)(uintptr_t)jit_linkcall;
	j->stubs[JS_CALLMISS] = (u64)(uintptr_t)S_callmiss;
}
int jit_stub_id(const u8 *target)
{
	u8 *const s[JS_N] = {S_interp, S_interpf, S_stop, S_stopk, S_svc, S_miss, S_retmiss, S_retmiss30, S_link, jit_linkcall, S_callmiss};
	for (int k = 0; k < JS_N; k++)
		if (target == s[k])
			return k;
	return -1;
}

/* --- 帳簿 --- */
/*
 * 区画 (2026-12-25)。コードの置き場、帳簿の置き場、ブロックの一覧を同じ数に分け、1 つずつ前から詰めて使う。前は 1 つだけで、捨てた変換の場所を使い直さなかった
 * ので、コードを書き換え続けるプログラム (Safari の JavaScript) は 1 GB を使い切り、その後の新しいコードはずっとインタプリタで走った。
 *
 * - ブロックのコード、帳簿 (jblk、jent、jlink、map など)、別の区画の遠くへつなぐ中継 (link_to_host) は、どれもそのブロックの区画の中。ページの帳簿
 *   (jpage) と表だけは、消えない置き場 (perm) に
 * - 区画を替える時に、ほとんど死んだ区画と、空きが少なければ生きているコードの一番少ない区画を「引退」させる: 残りのブロックを捨てる (要れば、また変換する)
 * - 引退した区画のコードを、まだ走っているスレッドや、戻り番地を積んでいるスレッドがいるかもしれない。どちらも a64_jit_run の中だけなので、引退の時に数
 *   jit_epoch を進め、どのスレッドも a64_jit_run の外にいるか、進めた後に入った (a64_jthr.act) と分かってから使い直す。中に居続けるスレッドは、
 *   止める印 (stop) を差し替えて、次の切れ目で一度外へ出す
 * - 錠なしで引くもの (blk_at。フォルトの時) は、そのスレッドが a64_jit_run の中にいて、その区画は使い直されないので正しい
 */
#define SEG_MAX 256
#define META_RESERVE ((size_t)1 << 30)
#define PERM_RESERVE ((size_t)64 << 20)
#define BLK_MAX ((size_t)4 << 20)
int a64_jit_segs = 1;
enum { SEG_FREE, SEG_USED, SEG_RETIRED };
static struct jseg {
	u8 *code, *cptr, *ccommit, *cend; /* コード。code は使い直す時の頭 (前もって入れたものの後ろ) */
	u8 *tbase, *tptr, *tcommit, *tend; /* 遠くへの中継 (cend の後ろ) */
	u8 *mbase, *meta, *mptr, *mcommit, *mend; /* 帳簿。mbase は区画の頭、meta は使い直す時の頭 */
	size_t b0, bn0, nb, bcommit; /* ブロックの一覧: 頭、使い直す時に残す数、今の数、コミットしたバイト */
	u64 epoch, live;             /* 引退した時の数、生きているブロックのコードの大きさ */
	int state;
} *seg;
static int nseg = 1, seg_cur, seg_hi;
static size_t seg_code, seg_blk, seg_sm, seg_tail;
static u8 *seg_base, *seg_meta0;
static volatile LONG64 jit_epoch = 1;
static u8 *jit_lim, *meta_lim; /* 今の区画の終わり (jit_end は置き場の全部の終わり) */
static u8 *perm_ptr, *perm_commit, *perm_end, *perm_keep;
static u8 *meta_ptr, *meta_commit;
static int seg_ensure(int i)
{
	if (i < seg_hi)
		return 1;
	if (i < 0 || i >= nseg)
		return 0;
	for (int k = seg_hi; k <= i; k++) {
		if (!VirtualAlloc(&seg[k], sizeof seg[k], MEM_COMMIT, PAGE_READWRITE))
			return 0;
		struct jseg *g = &seg[k];
		g->code = g->cptr = g->ccommit = seg_base + seg_code * (size_t)k;
		g->cend = g->tbase = g->tptr = g->tcommit = g->code + seg_code - seg_tail;
		g->tend = g->cend + seg_tail;
		g->mbase = g->meta = g->mptr = g->mcommit = seg_meta0 + seg_sm * (size_t)k;
		g->mend = g->meta + seg_sm;
		g->b0 = seg_blk * (size_t)k;
		g->state = SEG_FREE;
	}
	seg_hi = i + 1;
	return 1;
}
static struct jseg *seg_of(const u8 *host)
{
	return &seg[(size_t)(host - jit_base) / seg_code];
}
/* 置き場・帳簿のコミット単位 (既定 64 KB。YDK_A64_JIT_CHUNK_KB=256 で前の形) */
static size_t jit_chunk_mask(void)
{
	static size_t m;
	if (!m) {
		const char *e = getenv("YDK_A64_JIT_CHUNK_KB");
		size_t kb = e && *e ? (size_t)strtoull(e, NULL, 10) : 64;
		if (kb < 4 || kb > 1024 || (kb & (kb - 1)))
			kb = 64;
		m = (kb << 10) - 1;
	}
	return m;
}
static void *bump(size_t n, u8 **ptr, u8 **commit, u8 *end)
{
	n = (n + 15) & ~(size_t)15;
	if (*ptr + n > end)
		return NULL;
	if (*ptr + n > *commit) {
		const size_t mask = jit_chunk_mask();
		size_t k = ((size_t)(*ptr + n - *commit) + mask) & ~mask;
		if (k > (size_t)(end - *commit))
			k = (size_t)(end - *commit);
		if (!VirtualAlloc(*commit, k, MEM_COMMIT, PAGE_READWRITE))
			return NULL;
		*commit += k;
	}
	void *r = *ptr;
	*ptr += n;
	return r;
}
void *jit_meta(size_t n)
{
	return bump(n, &meta_ptr, &meta_commit, meta_lim);
}
/* 区画が替わっても消えないもの (ページの帳簿と表) */
static void *perm(size_t n)
{
	return nseg > 1 ? bump(n, &perm_ptr, &perm_commit, perm_end) : jit_meta(n);
}
int jit_room(size_t n)
{
	if (jit_ptr + n > jit_lim)
		return 0;
	if (jit_ptr + n > jit_commit) {
		const size_t mask = jit_chunk_mask();
		size_t k = ((size_t)(jit_ptr + n - jit_commit) + mask) & ~mask;
		if (jit_commit + k > jit_lim)
			k = (size_t)(jit_lim - jit_commit);
		if (!VirtualAlloc(jit_commit, k, MEM_COMMIT, PAGE_EXECUTE_READWRITE))
			return 0;
		jit_commit += k;
	}
	return 1;
}

/*
 * 入口の表 (pc → コード)。桶の数は ent_n0 (既定 4,096 = 32 KB。YDK_A64_ENT_BITS=16 または YDK_A64_ENTGROW=0 で 65,536) から始めて、
 * 入口がそれを超えたら倍にする (ENT_MAX まで)。錠 (jit_lock) の中でだけ引くので、排他で持って広げればよい
 */
#define ENT_BITS_DEF 12
#define ENT_MAX (1u << 22)
#define PG_N (1u << 12)
/* x86_64 のプロセスの ydkproc を太らせないように、大きい表は JIT を始める時に取る */
static struct jent **ents;
static u32 ent_bits0 = ENT_BITS_DEF, ent_n0 = 1u << ENT_BITS_DEF;
static u32 ent_n = 1u << ENT_BITS_DEF, ent_sh = 64 - ENT_BITS_DEF;
static size_t ent_cnt;
static struct {
	u64 n, tsc, tmax;
} entst;
static struct jpage **pgs;
struct tr;
static struct tr *trp;
static struct note {
	u32 key, insn;
	u64 n;
} *note;
static inline u32 hent(u64 pc)
{
	return (u32)((pc >> 2) * 0x9e3779b97f4a7c15ull >> ent_sh);
}
static struct jent *ent_find(u64 pc)
{
	for (struct jent *e = ents[hent(pc)]; e; e = e->next)
		if (e->pc == pc)
			return e;
	return NULL;
}
/*
 * 桶を倍にする。桶 i の中身は 2i と 2i + 1 に分かれるので、後ろから順に、その場で移せる。連なりの順 (新しいものが前) は変えない (a64_jit_rewind の約束)
 */
static __attribute__((noinline, cold)) void ents_grow(void)
{
	static int on = -1;
	if (on < 0) {
		const char *e = getenv("YDK_A64_ENTGROW");
		on = !(e && *e == '0');
	}
	if (!on || !VirtualAlloc(ents + ent_n, ent_n * sizeof *ents, MEM_COMMIT, PAGE_READWRITE))
		return;
	const u64 t0 = __rdtsc();
	ent_sh--;
	for (u32 i = ent_n; i-- > 0;) {
		struct jent *e = ents[i], *half[2] = {NULL, NULL}, **tail[2] = {&half[0], &half[1]};
		for (; e; e = e->next) {
			const u32 k = hent(e->pc) & 1;
			*tail[k] = e;
			tail[k] = &e->next;
		}
		*tail[0] = *tail[1] = NULL;
		ents[2 * i] = half[0];
		ents[2 * i + 1] = half[1];
	}
	ent_n *= 2;
	const u64 dt = __rdtsc() - t0;
	entst.n++;
	entst.tsc += dt;
	entst.tmax = dt > entst.tmax ? dt : entst.tmax;
}
/* 桶の数を初めに戻す (使い回す時。中身は残す) */
static void ents_shrink(void)
{
	if (ent_n == ent_n0)
		return;
	const u32 k = 64 - ent_bits0 - ent_sh;
	for (u32 i = 0; i < ent_n; i++) {
		struct jent *e = ents[i], *nx;
		ents[i] = NULL;
		for (; e; e = nx) {
			nx = e->next;
			e->next = ents[i >> k];
			ents[i >> k] = e;
		}
	}
	VirtualFree(ents + ent_n0, (ent_n - ent_n0) * sizeof *ents, MEM_DECOMMIT);
	ent_n = ent_n0;
	ent_sh = 64 - ent_bits0;
}
/* 変換したページのある 2 MB の印 (ビット配列 8 KB。番地の下の方だけで引く)。mmap や munmap のたびに全部のページを見ないために */
#define REG_N 65536
static volatile u64 regs[REG_N / 64];
static inline int reg_has(u64 r)
{
	const u64 i = r & (REG_N - 1);
	return (int)((regs[i >> 6] >> (i & 63)) & 1);
}
static inline void reg_set(u64 base)
{
	const u64 i = (base >> 21) & (REG_N - 1);
	regs[i >> 6] |= 1ull << (i & 63);
}
static inline void reg_clr(u64 base)
{
	const u64 i = (base >> 21) & (REG_N - 1);
	regs[i >> 6] &= ~(1ull << (i & 63));
}
static int reg_maybe(u64 lo, u64 hi)
{
	if ((hi - lo) >> 21 >= REG_N)
		return 1;
	for (u64 r = lo >> 21; r <= (hi - 1) >> 21; r++)
		if (reg_has(r))
			return 1;
	return 0;
}
struct jpage *jit_page(u64 base, int make)
{
	struct jpage **h = &pgs[(base >> 12) * 0x9e3779b97f4a7c15ull >> 52];
	for (struct jpage *p = *h; p; p = p->next)
		if (p->base == base)
			return p;
	struct jpage *p = make ? perm(sizeof *p) : NULL;
	if (!p)
		return NULL;
	*p = (struct jpage){.base = base, .next = *h, .all = jit_pages};
	*h = jit_pages = p;
	reg_set(base);
	return p;
}

/* ブロックの一覧 (区画ごとに、コードの番地の順)。フォルトの時は錠なしで引く */
static struct jblk **blks;
static struct jblk *blk_at(const u8 *host)
{
	if (host < jit_base || host >= jit_end)
		return NULL;
	const struct jseg *s = seg_of(host);
	struct jblk *const *v = blks + s->b0;
	size_t lo = 0, hi = __atomic_load_n(&s->nb, __ATOMIC_ACQUIRE);
	while (lo < hi) {
		size_t m = (lo + hi) / 2;
		if (v[m]->host <= host)
			lo = m + 1;
		else
			hi = m;
	}
	struct jblk *b = lo ? v[lo - 1] : NULL;
	return b && host < b->host + b->size ? b : NULL;
}

static void patch32(u8 *at, u32 v)
{
	__atomic_store_n((u32 *)(void *)at, v, __ATOMIC_RELEASE); /* 64 バイトの行をまたがない所に置いてある */
}
/* l の飛び先を host へつなぐ。rel32 が届かない時 (jit_base → direct map の +16 GB) は 14 B の trampoline を経由する */
static void link_to_host(struct jlink *l, u8 *host, struct jblk *to)
{
	u8 *site = l->from->host + l->site;
	i64 diff = (i64)(host - (site + 4));
	if (diff != (i32)diff) {
		u8 *tr;
		if (nseg > 1) { /* つなぐ元のブロックと一緒に消えるように、その区画に置く。尽きたら、つながない (毎回引く) */
			struct jseg *s = seg_of(l->from->host);
			tr = s->tptr;
			if (tr + 16 > s->tend)
				return;
			if (tr + 16 > s->tcommit) {
				if (!VirtualAlloc(s->tcommit, 0x4000, MEM_COMMIT, PAGE_EXECUTE_READWRITE))
					return;
				s->tcommit += 0x4000;
			}
		} else {
			if (!jit_room(32))
				return;
			tr = (u8 *)(((uintptr_t)jit_ptr + 15) & ~(uintptr_t)15);
		}
		tr[0] = 0xff;
		tr[1] = 0x25;
		memset(tr + 2, 0, 4);
		u64 addr = (u64)(uintptr_t)host;
		memcpy(tr + 6, &addr, 8);
		*(nseg > 1 ? &seg_of(l->from->host)->tptr : &jit_ptr) = tr + (nseg > 1 ? 16 : 14);
		diff = (i64)(tr - (site + 4));
		if (diff != (i32)diff)
			return;
	}
	if (to) {
		l->to = to;
		l->in_next = to->in;
		to->in = l;
	}
	patch32(site, (u32)(i32)diff);
	a64_jstat.links++;
}
static void link_to(struct jlink *l, struct jent *e)
{
	link_to_host(l, e->host, e->b);
}
static int jit_loc_at(const u8 *rip, struct jloc *out)
{
	if (rip >= jit_stubs_end && rip < jit_end) {
		const struct jblk *b = blk_at(rip);
		if (!b)
			return 0;
		*out = (struct jloc){.pc = b->pc, .host = b->host, .size = b->size, .n = b->n, .map = b->map, .promo = b->promo, .npromo = b->npromo, .dmap = 0};
		return 1;
	}
	return a64_dmap_loc(rip, out);
}
static void unlink_site(struct jlink *l)
{
	u8 *site = l->from->host + l->site;
	patch32(site, (u32)((l->stub ? l->from->host + l->stub : jit_linkcall) - (site + 4)));
	l->to = NULL;
}
/* つなぐ前の形のコード。call の site は 0 (AOT に書く時は、ここに行き先を入れる: aot.c の call_pack。置く時に、共通の口 jit_linkcall へ向ける) */
void jit_pristine(const struct jblk *b, u8 *out)
{
	memcpy(out, b->host, b->size);
	for (int k = 0; k < b->nlink; k++) {
		u32 v = b->link[k].stub ? b->link[k].stub - (b->link[k].site + 4) : 0;
		memcpy(out + b->link[k].site, &v, 4);
	}
}
void jit_publish(struct jblk *b)
{
	struct jeit it = {0};
	if (ent_cnt >= ent_n && ent_n < ENT_MAX)
		ents_grow();
	for (u32 idx, off; jent_next(b, &it, &idx, &off);) {
		u64 pc = b->pc + 4ull * idx;
		if (ent_find(pc))
			continue;
		struct jent *e = jit_meta(sizeof *e);
		if (!e)
			break;
		struct jent **h = &ents[hent(pc)];
		*e = (struct jent){.pc = pc, .host = b->host + off, .b = b, .next = *h};
		*h = e;
		ent_cnt++;
	}
	struct jseg *s = &seg[seg_cur];
	if ((s->nb + 1) * sizeof *blks > s->bcommit) {
		VirtualAlloc((u8 *)(blks + s->b0) + s->bcommit, 0x10000, MEM_COMMIT, PAGE_READWRITE);
		s->bcommit += 0x10000;
	}
	blks[s->b0 + s->nb] = b;
	__atomic_store_n(&s->nb, s->nb + 1, __ATOMIC_RELEASE);
	s->live += b->size;
	struct jpage *pg = jit_page(b->pc & ~0xfffull, 1);
	if (pg) {
		b->page_next = pg->first;
		pg->first = b;
		pg->nblk++;
		pg->fresh += !b->from_aot;
	}
	if (!jit_dmap)
		for (int k = 0; k < b->nlink; k++) {
			struct jent *e = ent_find(b->link[k].target);
			if (e)
				link_to(&b->link[k], e);
			else if (a64_dmap_active()) {
				u8 *dh = a64_dmap_find(b->link[k].target);
				if (dh)
					link_to_host(&b->link[k], dh, NULL);
			}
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

#define JC_DECOM_OFF 0x2000u
#define JC_DECOM_LEN 0xf000u
#define JC_PRE_N 182
#define JC_POST_I 4023
_Static_assert(offsetof(struct a64_jthr, jc) + JC_PRE_N * sizeof(((struct a64_jthr *)0)->jc[0]) <= JC_DECOM_OFF &&
		       offsetof(struct a64_jthr, jc) + JC_POST_I * sizeof(((struct a64_jthr *)0)->jc[0]) >= JC_DECOM_OFF + JC_DECOM_LEN,
	       "jc_decom bounds");

void a64_jc_ensure(struct a64_jthr *j)
{
	if (__builtin_expect(!j->jc_decom, 1))
		return;
	AcquireSRWLockExclusive(&jit_lock);
	if (j->jc_decom) {
		if (VirtualAlloc((u8 *)j + JC_DECOM_OFF, JC_DECOM_LEN, MEM_COMMIT, PAGE_READWRITE)) {
			j->jc[JC_PRE_N].pc = 1;
			j->jc[JC_POST_I - 1].pc = 1;
			j->jc_decom = 0;
		}
	}
	ReleaseSRWLockExclusive(&jit_lock);
}

static void thr_flush(void)
{
	for (struct a64_jthr *j = threads; j; j = j->next) {
		if (j->jc_decom) {
			for (int k = 0; k < JC_PRE_N; k++)
				__atomic_store_n(&j->jc[k].pc, 1, __ATOMIC_RELAXED);
			for (int k = JC_POST_I; k < A64_JC_N; k++)
				__atomic_store_n(&j->jc[k].pc, 1, __ATOMIC_RELAXED);
			continue;
		}
		for (int k = 0; k < A64_JC_N; k++)
			__atomic_store_n(&j->jc[k].pc, 1, __ATOMIC_RELAXED);
	}
}
/* b の入口だけを、飛び先の控えから消す */
static void thr_forget(const struct jblk *b)
{
	for (struct a64_jthr *j = threads; j; j = j->next)
		for (u32 k = 0; k < b->n; k++) {
			u64 pc = b->pc + 4ull * k;
			u32 idx = (u32)(pc >> 2) & (A64_JC_N - 1);
			if (j->jc_decom && idx >= JC_PRE_N && idx < JC_POST_I)
				continue;
			if ((b->ent[k >> 3] >> (k & 7) & 1) && __atomic_load_n(&j->jc[idx].pc, __ATOMIC_RELAXED) == pc)
				__atomic_store_n(&j->jc[idx].pc, 1, __ATOMIC_RELAXED);
		}
}
/*
 * 使い回し (a64_jit_rewind) で戻る所: 前もって入れ終えた時 (a64_jit_mark) の置き場の先。ここより前は、ゲストのものを含まない
 * (共有キャッシュの変換だけ)。前の分を消すか変えるかしたら broken を立て、戻る時に全部捨てる
 */
static struct {
	u8 *code, *meta, *perm;
	size_t nblk; /* 区画 seg の中の数 */
	size_t nent;
	int seg;
	u64 live; /* その分のコードの大きさ */
	struct a64_jstat st;
	int broken;
} keep0;
/* 戻る所より後に作ったページの帳簿か */
static int page_newer(const struct jpage *p)
{
	return (const u8 *)p >= (nseg > 1 ? keep0.perm : keep0.meta);
}
static u32 find_since; /* find: 前に AOT に書いた時の数 */

static void blk_kill(struct jblk *b)
{
	b->dead = 1;
	seg_of(b->host)->live -= b->size;
	if (b->host < keep0.code) {
		keep0.broken = 1;
		if (seg_of(b->host) == &seg[keep0.seg])
			keep0.live -= b->size;
	}
	for (u32 k = 0; k < b->n; k++) {
		u64 pc = b->pc + 4ull * k;
		if (!(b->ent[k >> 3] >> (k & 7) & 1))
			continue;
		for (struct jent **h = &ents[hent(pc)]; *h; h = &(*h)->next)
			if ((*h)->pc == pc && (*h)->b == b) {
				*h = (*h)->next;
				ent_cnt--;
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
	/*
	 * BL / BLR から戻る所 (pop の 1 バイト。map に JMAP_CALL か JMAP_CALLR と書いてある命令のコードの終わり) を hlt に替える。古いコードの続きへ ret で
	 * 戻らせない: 戻ると特権命令の例外になり、a64_jit_priv が続きの pc を S_miss へ渡す。1 バイトなので、場所を選ばずに書き換えられる
	 * (2026-12-19 まで: 5 バイトの lea を、外へ出る 32 バイトの口への jmp に替えていた。8 バイトの境目をまたがないように nop で合わせていた)
	 */
	struct jmit mp = {b->map, 0};
	u32 end = 0;
	for (u32 k = 0; k < b->n; k++) {
		u32 form;
		end += jmap_get(&mp, &form);
		if (JMAP_ISCALL(form))
			__atomic_store_n(b->host + end - 1, JLAND_DEAD, __ATOMIC_SEQ_CST);
	}
}
/* ページの変換を全部捨てる */
static void page_drop(struct jpage *p)
{
	for (struct jblk *b = p->first; b; b = b->page_next)
		blk_kill(b);
	p->first = NULL;
	p->nblk = p->fresh = 0;
	p->aot_tried = p->aot_tried == 2 ? 2 : 0;
	p->bytes = NULL;
	p->khash = 0;
	p->hot = p->dsc = 0;
}

/* --- 区画の入れ替え (どれも jit_lock を排他で持って) --- */
static struct {
	u64 switches, retired, reused, killed, wait, tsc, tmax;
} segst;
/* 止める印の差し替え (a64_jthr.stop): 次の切れ目で a64_jit_run の外へ出る。入り直す時に戻す */
static const volatile int32_t seg_kick = 1;
static void seg_open(int i)
{
	struct jseg *s = &seg[i];
	s->state = SEG_USED;
	s->live = i == keep0.seg ? keep0.live : 0;
	seg_cur = i;
	jit_ptr = s->code;
	jit_commit = s->ccommit;
	jit_lim = s->cend;
	meta_ptr = s->meta;
	meta_commit = s->mcommit;
	meta_lim = s->mend;
}
static void seg_close(void)
{
	struct jseg *s = &seg[seg_cur];
	s->cptr = jit_ptr;
	s->ccommit = jit_commit;
	s->mptr = meta_ptr;
	s->mcommit = meta_commit;
}
static void seg_retire(int i)
{
	struct jseg *s = &seg[i];
	for (size_t k = s->bn0; k < s->nb; k++) {
		struct jblk *b = blks[s->b0 + k];
		if (b->dead)
			continue;
		segst.killed++;
		struct jpage *p = jit_page(b->pc & ~0xfffull, 0);
		if (p && p->aot_tried != 2) { /* 取り置きのあるページは、丸ごと (また入れる時に、全部入るように) */
			page_drop(p);
		} else if (p) {
			for (struct jblk **h = &p->first; *h; h = &(*h)->page_next)
				if (*h == b) {
					*h = b->page_next;
					p->nblk--;
					p->fresh -= !b->from_aot;
					break;
				}
		}
		if (!b->dead)
			blk_kill(b);
	}
	/* 中身の写しがこの区画の帳簿にあるページは、ハッシュだけを残す (a64_aot_same) */
	for (struct jpage *p = jit_pages; p; p = p->all)
		if (p->bytes >= s->meta && p->bytes < s->mend) {
			p->khash = a64_page_hash(p->bytes);
			p->bytes = NULL;
		}
	thr_flush();
	s->state = SEG_RETIRED;
	s->epoch = (u64)InterlockedIncrement64(&jit_epoch);
	for (struct a64_jthr *j = threads; j; j = j->next) {
		const u64 act = __atomic_load_n(&j->act, __ATOMIC_SEQ_CST);
		if (act && act < s->epoch)
			__atomic_store_n(&j->stop, &seg_kick, __ATOMIC_RELEASE);
	}
	segst.retired++;
}
/* 引退した区画のうち、もう誰も中にいないものを空ける。空いている区画の数 */
static int seg_reap(void)
{
	u64 oldest = ~0ull;
	int n = 0;
	for (const struct a64_jthr *j = threads; j; j = j->next) {
		const u64 act = __atomic_load_n(&j->act, __ATOMIC_SEQ_CST);
		if (act && act < oldest)
			oldest = act;
	}
	for (int i = 0; i < seg_hi; i++) {
		struct jseg *s = &seg[i];
		if (s->state == SEG_RETIRED && s->epoch <= oldest) {
			__atomic_store_n(&s->nb, s->bn0, __ATOMIC_RELEASE);
			s->tptr = s->tbase;
			s->state = SEG_FREE;
			segst.reused++;
		}
		n += s->state == SEG_FREE;
	}
	return n + (nseg - seg_hi);
}
static int seg_switch(void)
{
	const u64 t0 = __rdtsc();
	const int low = nseg / 8 > 2 ? nseg / 8 : 2;
	seg_close();
	int nfree = seg_reap(), away = 0;
	for (int i = 0; i < seg_hi; i++) {
		away += seg[i].state == SEG_RETIRED;
		if (seg[i].state == SEG_USED && i != seg_cur && i >= keep0.seg && seg[i].live < seg_code / 8) {
			seg_retire(i);
			away++;
		}
	}
	for (int n = 0; n < 2 && nfree + away < low; n++) {
		int best = -1;
		for (int i = keep0.seg; i < seg_hi; i++)
			if (seg[i].state == SEG_USED && i != seg_cur && (best < 0 || seg[i].live < seg[best].live))
				best = i;
		if (best < 0)
			break;
		seg_retire(best);
		away++;
	}
	int f = -1;
	for (int i = 0; i < seg_hi && f < 0; i++)
		if (seg[i].state == SEG_FREE)
			f = i;
	if (f < 0 && seg_hi < nseg && seg_ensure(seg_hi))
		f = seg_hi - 1;
	if (f >= 0)
		seg_open(f);
	else
		segst.wait++;
	const u64 dt = __rdtsc() - t0;
	segst.switches++;
	segst.tsc += dt;
	segst.tmax = dt > segst.tmax ? dt : segst.tmax;
	return f >= 0;
}
/* コード code バイト、帳簿 meta バイト、ブロック n 個が、今の区画に入るようにする (入らなければ区画を替える)。無理なら 0 */
int jit_space(size_t code, size_t meta, size_t n)
{
	for (int k = 0; k < 2; k++) {
		if (seg[seg_cur].nb + n <= seg_blk && jit_ptr + code <= jit_lim && (nseg == 1 || meta_ptr + meta <= meta_lim))
			return jit_room(code);
		if (nseg == 1 || k || !seg_switch())
			return 0;
	}
	return 0;
}
static void jit_inval(u64 va, u64 len, int code);
void a64_jit_inval(u64 va, u64 len)
{
	jit_inval(va, len, 0);
}
void a64_jit_inval_code(u64 va, u64 len)
{
	jit_inval(va, len, 1);
}
static void jit_inval(u64 va, u64 len, int code)
{
	if (!jit_base || !len)
		return;
	u64 lo = va & ~0xfffull, hi = (va + len + 0xfff) & ~0xfffull;
	int any = 0, excl = 0;
	if (code ? a64_dmap_patch(lo, hi) : a64_dmap_inval(lo, hi)) {
		AcquireSRWLockExclusive(&jit_lock);
		thr_flush();
		a64_jstat.invals++;
		ReleaseSRWLockExclusive(&jit_lock);
	}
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
			page_drop(p);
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
	a64_jit_inval_code(va, 64);
	/* 自分でコードを書くプログラム (JavaScriptCore など) のページは、AOT に取っておかない */
	AcquireSRWLockExclusive(&jit_lock);
	struct jpage *p = jit_page(va & ~0xfffull, 1);
	if (p) {
		p->aot_tried = 2;
		p->bytes = NULL;
		p->khash = 0;
	}
	ReleaseSRWLockExclusive(&jit_lock);
}

/* --- レジスタの置き場所 --- */
/*
 * rbp は a64_jthr の頭 + JBIAS を指す (2026-12-19)。頭の 32 バイト (jf、stop、基点の 2 つ。jit.h) と x0〜x27 が 1 バイトのずれ (-128〜127) で届く。
 * x28 から先は届かない: x29、x30、SP は常駐なので、メモリの方を触るのは共通の部分 (spill) だけ。x28 は 4 バイトのずれになる (使う所は少ない)
 */

#define JBIAS 128
#define OFF_X(n) ((i32)(offsetof(struct a64_jthr, cpu) + offsetof(struct a64_cpu, x) + 8 * (n)) - JBIAS) /* 31 は SP (x の次に並んでいる) */
#define OFF_V(n) ((i32)(offsetof(struct a64_jthr, cpu) + offsetof(struct a64_cpu, v) + 16 * (n)) - JBIAS)
#define JO(f) ((i32)offsetof(struct a64_jthr, f) - JBIAS)
_Static_assert(offsetof(struct a64_cpu, sp) == offsetof(struct a64_cpu, x) + 248, "sp");
_Static_assert(JO(jf) == -128 && JO(stop) == -120 && JO(bbase) == -112 && OFF_X(0) == -96 && OFF_X(27) == 120, "1 バイトのずれ");
/*
 * 常駐させるレジスタ (2026-12-19 に選び直した: x0 x1 x8 x9 x16 x17 x19 x20 x29 x30 と SP。前は x0〜x3 x8〜x10 x19〜x21 と SP)。
 * 1 本ずつ常駐にしてコードの大きさを測った順 (arm64.md の「常駐させるレジスタの選び直し」)。REX の要らない rbx、rsi、rdi は、32 ビットの計算の多い x8 と x0、
 * push が 1 バイトで済む x30 に (BL のたびに積む)。基点にすると SIB が要る r12 は、基点になることの少ない x16 に
 */
static const signed char gmap[32] = {
	[0] = RDI, [1] = R8,   [2] = -1,   [3] = -1,  [4] = -1,  [5] = -1,  [6] = -1,  [7] = -1,  [8] = RSI, [9] = R9,  [10] = -1,
	[11] = -1, [12] = -1,  [13] = -1,  [14] = -1, [15] = -1, [16] = R12, [17] = R10, [18] = -1, [19] = R14, [20] = R15, [21] = -1,
	[22] = -1, [23] = -1,  [24] = -1,  [25] = -1, [26] = -1, [27] = -1, [28] = -1, [29] = R11, [30] = RBX, [31] = R13,
};
static signed char cur_gmap[32];
static int cur_promo_on;
static int loop_promo_on(void)
{
	static int v = -1;
	if (v < 0) {
		const char *e = getenv("YDK_A64_LOOP_PROMO");
		v = e && *e && strcmp(e, "0") != 0 ? 1 : 0;
	}
	return v;
}
static int reg_alloc_on(void)
{
	static int v = -1;
	if (v < 0) {
		const char *e = getenv("YDK_A64_REG_ALLOC");
		v = e && *e ? (strcmp(e, "0") != 0 ? 1 : 0) : 1;
	}
	return v;
}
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

#define MAXCOLD 1024
#define MAX_LOOPS 64
struct loop_plan {
	u32 l0, l1;
	u16 lo_off, hi_off;
	u8 *body_ptr;
	u8 n, active;
	u8 ro_mask, wf_mask;
	u8 orig[JPROMO_MAX], hot[JPROMO_MAX];
};
enum {
	EK_ENT = 1,      /* ページをまとめた時の、中の入口 (ここでフラグの形を揃える) */
	EK_SKIP = 2,     /* 変換しない命令 (終わりの命令と次の入口の間。コードは無い) */
	EK_CALL = 4,     /* 頭で、戻り番地の積みすぎを見る (ras_check)。呼ばれる入口 (a64_jit_cut のビット 1) と、jit_bspan の内の、まとめていないブロックの頭 */
	EK_EXT = 8,      /* ページ外・関数先頭・終端直後からの入口 (ループ内部分岐と区別) */
	EK_LOOPJOIN = 16,/* 昇格ループ内の前向き分岐の合流点 (ここでフラグの形を揃える) */
};
struct tr {
	struct as a;
	const u32 *code; /* ブロックの頭の命令 */
	const u32 *page; /* ページの頭 */
	u64 pc0, pgbase;
	u32 n, k;        /* 命令の数、今の命令 */
	u32 lim;         /* 先の命令を見てまとめる時の限り (次の入口か終わり) */
	int pm;          /* ページをまとめて変換している (JIT_MAXP) */
	int nobind;      /* 今の出口は結ばない (ISB: 捨てたコードの続きへ行かせない) */
	u8 cls[JIT_MAXP], live[JIT_MAXP + 1]; /* 命令のフラグの使い方、命令の前でフラグが要るか */
#ifdef A64_FLAGCHECK
	u8 live0[JIT_MAXP + 1]; /* 確かめの版: a64_jit_flagq を聞かない時の live */
#endif
	u8 ek[JIT_MAXP + 1];
	u8 tbi[JIT_MAXP];
	int fl, saved, mk;
	u32 at[JIT_MAXP + 1]; /* 命令ごとのコードの位置 */
	u8 canon[JIT_MAXP];   /* そこを入口にできる */
	struct {
		u32 site;
		u64 target;
	} link[2 * JIT_MAXP + 4];
	u32 nlink;
	struct { /* 中の前向きの分岐: rel32 の場所と、行き先の命令の番号 */
		u32 site, idx;
	} loc[2 * JIT_MAXP + 4];
	u32 nloc;
	/* ループ領域レジスタ昇格 (YDK_A64_LOOP_PROMO=1) */
	struct loop_plan loops[MAX_LOOPS];
	u32 nloops;
	int cur_loop;
	int has_loop_bad;
	u8 loop_bad[JIT_MAXP];
	/* jit_translate の作業の場所 (スタックに置くと、走る時の枠が JIT_MAXP の分だけ大きくなる。C の関数は戻り番地を積むスタックの上で走る) */
	u16 map[JIT_MAXP]; /* 長さ << 4 | 形。終わりに jmap_put で詰める */
	u8 mapbuf[4 * JIT_MAXP];
	u8 want[JIT_MAXP];
	struct {
		u8 *from[3], *back; /* from: rel32 の後ろの番地 */
		int kind;
		int loop;
		u32 k;
		u64 pc;
	} cold[MAXCOLD];
	u32 ncold;
};
enum { COLD_INTERP, COLD_STOP, COLD_MISSCALL, COLD_MISS, COLD_EXIT };

static inline u64 pc_of(const struct tr *t, u32 k)
{
	return t->pc0 + 4ull * k;
}
static inline struct opd G(unsigned n)
{
	unsigned i = n == SP ? 31 : n;
	signed char r = __builtin_expect(cur_promo_on, 0) ? cur_gmap[i] : gmap[i];
	return r >= 0 ? R(r) : Mem(RBP, OFF_X(i));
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
static void gload(struct tr *t, int w, int d, unsigned n)
{
	if (n == 31)
		x_movi(&t->a, d, 0);
	else
		x_mov(&t->a, w, d, G(n));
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
static void movpc(struct tr *t, int d, u64 v);
static void one(struct tr *t, u32 i, struct opd m);
static void dputpc(struct tr *t, unsigned n, u64 v)
{
	if (n == 31)
		return;
	int r = dreg(n, RAX);
	movpc(t, r, v);
	dput(t, n, W1, r);
}

#ifdef A64_FLAGCHECK
/*
 * 確かめの版 (-DA64_FLAGCHECK、2026-12-20): a64_jit_flagq で「要らない」とした所で、前の決まり (聞かない) ならしまっていた時は、jf に毒 (ビット 31) を書く。
 * 読む所 (fl_load、インタプリタに 1 命令を渡す所) で毒を見たら、スレッドの状態の pad に数える (a64run.c が終わりに出す)。jf と nzcv の間はビット 27 で運ぶ
 */
static int live_at(const struct tr *t, u64 pc, int depth);
static int live_old(const struct tr *t, u64 pc)
{
	int (*q)(u64, u32) = a64_jit_flagq;
	a64_jit_flagq = NULL;
	const int r = live_at(t, pc, 0);
	a64_jit_flagq = q;
	return r;
}
static void fl_poison(struct tr *t)
{
	if (!t->fl || t->saved)
		return;
	x_op(&t->a, 0, 0xc7, 0, Mem(RBP, JO(jf)), 4);
	e32(&t->a, 0x80000000u);
}
#define FL_SKIP_K(t) (t->fl && t->live0[t->k] ? fl_poison(t) : (void)0)
#define FL_SKIP_AT(t, pc) (t->fl && live_old(t, pc) ? fl_poison(t) : (void)0)
#else
#define FL_SKIP_K(t) ((void)0)
#define FL_SKIP_AT(t, pc) ((void)0)
#endif
/* --- フラグ --- */
#define SETCC(a, cc, r) x_op(a, B8M, 0x0190 | (cc), 0, R(r), 0)
#define CMOV(a, w, cc, d, s) x_op(a, w, 0x0140 | (cc), d, s, 0)
/* EFLAGS のゲストのフラグを jf に書く (fl: F_SUB / F_ADD / F_FPA / F_FPB)。rax、rcx を使う */
static void fl_save_raw(struct as *a, int fl)
{
	if (fl == F_FPA || fl == F_FPB) {
		int b = fl == F_FPB;
		x_movi(a, RAX, b ? 0x8100 : 0);
		x_movi(a, RCX, b ? 0 : 0x8100);
		CMOV(a, 0, CC_B, RAX, R(RCX));
		x_movi(a, RCX, 0x4000);
		CMOV(a, 0, CC_E, RAX, R(RCX));
		x_movi(a, RCX, 1);
		CMOV(a, 0, CC_P, RAX, R(RCX));
	} else {
		if (fl == F_ADD)
			e8(a, 0xf5); /* cmc */
		e8(a, 0x9f); /* lahf */
		SETCC(a, CC_O, RAX);
#ifdef A64_FLAGCHECK
		x_op(a, 0, 0x01b7, RAX, R(RAX), 0); /* movzx eax, ax: 上の 16 ビット (毒のビット 31) を消す */
#endif
	}
	x_store(a, 0, Mem(RBP, JO(jf)), RAX);
}
/* EFLAGS のゲストのフラグを jf にも書く。EFLAGS の意味は変えない (CF の向きは引き算の形になる)。rax、rcx を使う */
static void fl_save(struct tr *t)
{
	if (!t->fl || t->saved)
		return;
	fl_save_raw(&t->a, t->fl);
	if (t->fl == F_ADD)
		t->fl = F_SUB;
	t->saved = 1;
}
static void fl_load(struct tr *t)
{
	struct as *a = &t->a;
	if (t->fl)
		return;
	x_mov(a, 0, RAX, Mem(RBP, JO(jf)));
#ifdef A64_FLAGCHECK
	{ /* 毒 (しまうのを省いた所の印) を読んだ: スレッドの状態の pad に数える */
		x_test(a, 0, RAX, RAX);
		u8 *ok = x_jshort(a, CC_NS);
		x_op(a, 0, 0xff, 0, Mem(RBP, JO(pad)), 0);
		const u64 rp = pc_of(t, t->k); /* 読んだ命令の pc */
		x_op(a, 0, 0xc7, 0, Mem(RBP, JO(poison_pc)), 4);
		e32(a, (u32)rp);
		x_op(a, 0, 0xc7, 0, Mem(RBP, JO(poison_pc) + 4), 4);
		e32(a, (u32)(rp >> 32));
		x_here(a, ok);
	}
#endif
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
	else
		FL_SKIP_K(t);
	t->fl = F_NONE;
}
/*
 * ゲストの番地 v をレジスタ d に。基点 (a->bb。jit.h の a64_jit_bbase) から 8 GB の内なら「mov d32, 差の下の 32 ビット; add d, [基点か、基点 + 4 GB]」で作る
 * (d が rax〜rdi なら 9 バイト、r8〜r15 なら 10 バイト。直す所が要らない)。基点の 2 つは、スレッドの状態の頭 (rbp - 112、rbp - 104) にある。
 * add は EFLAGS を壊すので、ゲストのフラグが EFLAGS にあって後で使う時は、movabs (x_movpc) のまま
 */
/* 単体のイメージの基点 (実行時の __TEXT の頭) を読む所 */
static struct opd bbin(const struct as *a)
{
	return a->dmap == 3 ? Mem(B_POOL, JIT_IMG_CELL) : Mem(RBP, JO(bbase_bin));
}
static void x_movpc_bb(struct as *a, int d, u64 v, int keep_fl)
{
	const u64 off = v - a->bb;
	if (a->dmap == 4) {
		x_movi(a, d, v);
		return;
	}
	if (a->dmap >= 2) {
		if (!keep_fl && !(off >> 32)) {
			if (d >= 8)
				e8(a, 0x41);
			e8(a, 0xb8 | (d & 7));
			e32(a, (u32)off);
			x_op(a, W1, 0x03, d, bbin(a), 0);
			return;
		}
		if ((i64)off >= -0x80000000ll && (i64)off <= 0x7fffffffll) {
			x_mov(a, W1, d, bbin(a));
			if (off)
				x_lea(a, W1, d, Mem(d, (i32)off));
			return;
		}
		x_movi(a, d, off);
		x_alu(a, W1, A_ADD, d, bbin(a));
		return;
	}
	if (!keep_fl && !(off >> 33)) {
		if (d >= 8)
			e8(a, 0x41);
		e8(a, 0xb8 | (d & 7));
		e32(a, (u32)off);
		x_op(a, W1, 0x03, d, Mem(RBP, JO(bbase) + 8 * (i32)(off >> 32)), 0);
		return;
	}
	if (off < (10ull << 30)) {
		const u64 hi = (off + 0x80000000ull) >> 32;
		const i32 lo = (i32)off;
		x_mov(a, W1, d, Mem(RBP, hi < 2 ? JO(bbase) + 8 * (i32)hi : JO(bbase2)));
		if (lo)
			x_lea(a, W1, d, Mem(d, lo));
		return;
	}
	x_movi(a, d, off);
	x_alu(a, W1, A_ADD, d, Mem(RBP, JO(bbase)));
}
static void movpc(struct tr *t, int d, u64 v)
{
	struct as *a = &t->a;
	const u64 off = v - a->bb;
	if (a->dmap == 4) { /* フラグも変えない */
		x_movi(a, d, v);
		return;
	}
	if ((!a->bb && a->dmap < 2) || (!a->dmap && (off >> 33 || (t->fl && t->live[t->k])))) {
		x_movpc(a, d, v);
		return;
	}
	if (t->fl && t->live[t->k]) {
		const int ok_lea = a->dmap >= 2 ? ((i64)off >= -0x80000000ll && (i64)off <= 0x7fffffffll) : (off < (10ull << 30));
		if (ok_lea) {
			x_movpc_bb(a, d, v, 1); /* EFLAGS を壊さずに作る (REL_PC 無し) */
			return;
		}
		fl_save(t);
	} else {
		FL_SKIP_K(t);
	}
	t->fl = F_NONE;
	x_movpc_bb(a, d, v, 0);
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

/* フラグの使い方: 1 読む、2 全部書く (道具も使う: jit_int.h) */
int jit_fl_class(u32 i)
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
		/* 浮動小数点の計算 (上の 3 ビットが 000) だけ。AdvSIMD の scalar (0x5e、0x7e。fabd など) は flag を触らない (前は取り違えて「読み書きする」にしていた) */
		if (BITS(i, 31, 29) || !BIT(i, 21))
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
int (*a64_jit_flagq)(u64 pc, u32 i);
/* BL、BLR、BR、RET の pc で、フラグが要るか (jit.h の a64_jit_flagq。答えが無ければ 1) */
static int flag_call(u64 pc, u32 i)
{
	const int r = a64_jit_flagq ? a64_jit_flagq(pc, i) : -1;
	return r < 0 ? 1 : r;
}
/* pc でフラグが要るか (分からなければ 1)。同じページの外や深さ超過は a64_jit_flagq(pc, 0) に聞く */
static int live_at(const struct tr *t, u64 pc, int depth)
{
	for (int n = 0; n < 24; n++, pc += 4) {
		if (pc - t->pgbase >= 4096)
			return a64_jit_flagq ? flag_call(pc, 0) : 1;
		u32 i = t->page[(pc - t->pgbase) / 4];
		int c = jit_fl_class(i);
		if (c & 1)
			return 1;
		if (c & 2)
			return 0;
		if (is_cond_branch(i)) {
			u64 to = branch_target(i, pc);
			if (depth >= 2) {
				if (a64_jit_flagq ? flag_call(to, 0) : 1)
					return 1;
			} else if (live_at(t, to, depth + 1)) {
				return 1;
			}
			continue;
		}
		if ((i & 0xfc000000) == 0x14000000) { /* B */
			pc = branch_target(i, pc) - 4;
			continue;
		}
		/*
		 * 呼び出しと戻りでも残す: 手引きの決まりでは残らないが、コンパイラの括り出した関数 (cmp の後すぐ ret など) はフラグを
		 * 返したり受け取ったりする (共有キャッシュの Foundation に実際にある)。先に変換する道具は、呼ぶ所と戻る所ごとに調べて答える (a64_jit_flagq)
		 */
		if ((i & 0xfc000000) == 0x94000000 || i >> 25 == 0x6b)
			return flag_call(pc, i);
		if (BITS(i, 28, 27) == 0)
			return 1;
	}
	return a64_jit_flagq ? flag_call(pc, 0) : 1;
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
static int cold(struct tr *t, int kind);
static void x_jcold(struct tr *t, int cc, int c);
static void x_link(struct tr *t, int cc, u64 target)
{
	struct as *a = &t->a;
	u64 d = (target - t->pc0) / 4;
	if (t->pm && !t->nobind && target > pc_of(t, t->k) && d < t->n && (t->ek[d] & EK_ENT)) {
		/* 同じブロックの中の、先にある入口: 作る時に結ぶ (つなぎ口も link も要らない)。行き先の位置は、全部書いた後で入れる */
		if (t->nloc == sizeof t->loc / sizeof *t->loc) {
			a->over = 1;
			return;
		}
		if (cc >= 0) {
			e8(a, 0x0f);
			e8(a, 0x80 | cc);
		} else {
			e8(a, 0xe9);
		}
		t->loc[t->nloc].site = (u32)(a->p - a->start);
		t->loc[t->nloc++].idx = (u32)d;
		e32(a, 0);
		return;
	}
	if (t->a.dmap && (t->nobind || !a64_jit_canlink || !a64_jit_canlink(target))) {
		/* direct map で事前結合できない先 (TBFIX ページ、ISB、範囲外): S_miss 経由で解決 (パッチ不要) */
		if (cc < 0) {
			x_movpc_bb(a, RAX, target, 1);
			x_jmps(a, S_miss);
		} else {
			int c = cold(t, COLD_MISS);
			t->cold[c].pc = target;
			x_jcold(t, cc, c);
		}
		return;
	}
	if (!t->a.dmap) {
		unsigned op = cc >= 0 ? 2 : 1, at = (unsigned)((uintptr_t)a->p + op) & 63;
		if (at > 60)
			x_nop(a, 64 - at);
	}
	if (cc >= 0) {
		e8(a, 0x0f);
		e8(a, 0x80 | cc);
	} else {
		e8(a, 0xe9);
	}
	link_site(t, target);
}
static void promo_enter(struct as *a, const struct loop_plan *lp, int full)
{
	for (u32 m = 0; m < lp->n; m++) {
		int h = gmap[lp->orig[m]];
		x_store(a, W1, Mem(RBP, OFF_X(lp->orig[m])), h);
		if (full || !(lp->wf_mask & (1u << m)))
			x_mov(a, W1, h, Mem(RBP, OFF_X(lp->hot[m])));
	}
}
static void promo_leave(struct as *a, const struct loop_plan *lp, int full)
{
	for (u32 m = 0; m < lp->n; m++) {
		int h = gmap[lp->orig[m]];
		if (full || !(lp->ro_mask & (1u << m)))
			x_store(a, W1, Mem(RBP, OFF_X(lp->hot[m])), h);
		x_mov(a, W1, h, Mem(RBP, OFF_X(lp->orig[m])));
	}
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
	t->cold[c].loop = kind == COLD_INTERP ? t->cur_loop : -1;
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
	else
		FL_SKIP_AT(t, target);
	if (t->cur_loop >= 0) {
		const struct loop_plan *lp = &t->loops[t->cur_loop];
		if (target == pc_of(t, lp->l0)) {
			int c = cold(t, COLD_STOP);
			t->cold[c].pc = target;
			t->cold[c].loop = t->cur_loop;
			x_mov(a, W1, RAX, Mem(RBP, JO(stop)));
			x_alui(a, 0, A_CMP, Mem(RAX, 0), 0);
			x_jcold(t, CC_NE, c);
			e8(a, 0xe9);
			e32(a, (u32)(lp->body_ptr - (a->p + 4)));
			return;
		}
		promo_leave(a, lp, 0);
	}
	if (target <= pc_of(t, t->k)) {
		int c = cold(t, COLD_STOP);
		t->cold[c].pc = target;
		x_mov(a, W1, RAX, Mem(RBP, JO(stop)));
		x_alui(a, 0, A_CMP, Mem(RAX, 0), 0);
		x_jcold(t, CC_NE, c);
	}
	x_link(t, -1, target);
}
static void x_loc(struct tr *t, int cc, u32 idx)
{
	struct as *a = &t->a;
	if (t->nloc == sizeof t->loc / sizeof *t->loc) {
		a->over = 1;
		return;
	}
	if (cc >= 0) {
		e8(a, 0x0f);
		e8(a, 0x80 | cc);
	} else {
		e8(a, 0xe9);
	}
	t->loc[t->nloc].site = (u32)(a->p - a->start);
	t->loc[t->nloc++].idx = idx;
	e32(a, 0);
}
/* cc (par は cc_of の通り) なら target へ */
static void branch_if(struct tr *t, int cc, int par, u64 target)
{
	struct as *a = &t->a;
	int back = target <= pc_of(t, t->k);
	if (t->cur_loop >= 0) {
		const struct loop_plan *lp = &t->loops[t->cur_loop];
		if (!back && target <= pc_of(t, lp->l1)) {
			/* 昇格ループ内の前向き条件分岐: promo_leave せず t->loc で直接結ぶ */
			if (t->fl && live_at(t, target, 0)) {
				int f = t->fl;
				fl_save(t);
				if (f == F_ADD && (cc == CC_B || cc == CC_AE))
					cc ^= 1;
			} else {
				FL_SKIP_AT(t, target);
			}
			u32 d = (u32)((target - t->pc0) / 4);
			if (par == 1) {
				u8 *s = x_jshort(a, CC_P);
				x_loc(t, cc, d);
				x_here(a, s);
			} else {
				if (par == 2)
					x_loc(t, CC_P, d);
				x_loc(t, cc, d);
			}
			return;
		}
	}
	if (t->fl && live_at(t, target, 0)) {
		int f = t->fl;
		fl_save(t);
		if (f == F_ADD && (cc == CC_B || cc == CC_AE)) /* 向きが変わった */
			cc ^= 1;
	} else {
		FL_SKIP_AT(t, target);
	}
	if (t->cur_loop >= 0) {
		const struct loop_plan *lp = &t->loops[t->cur_loop];
		if (target == pc_of(t, lp->l0)) {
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
			t->cold[c].loop = t->cur_loop;
			x_mov(a, W1, RAX, Mem(RBP, JO(stop)));
			x_alui(a, 0, A_CMP, Mem(RAX, 0), 0);
			x_jcold(t, CC_NE, c);
			e8(a, 0xe9);
			e32(a, (u32)(lp->body_ptr - (a->p + 4)));
			x_here(a, s2);
			if (s1)
				x_here(a, s1);
			return;
		}
		int c = cold(t, COLD_EXIT);
		t->cold[c].pc = target;
		t->cold[c].loop = t->cur_loop;
		if (par == 1) {
			u8 *s = x_jshort(a, CC_P);
			x_jcold(t, cc, c);
			x_here(a, s);
		} else {
			if (par == 2)
				x_jcold(t, CC_P, c);
			x_jcold(t, cc, c);
		}
		return;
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
	else
		FL_SKIP_K(t);
	t->fl = F_NONE;
	movpc(t, RAX, pc_of(t, t->k));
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
		if (w && t->k + 1 < t->lim && rd != 31) {
			u32 j = t->code[t->k + 1];
			if ((j & 0xffc00000) == 0x91000000 && BITS(j, 4, 0) == rd && BITS(j, 9, 5) == rd) {
				dputpc(t, rd, v + BITS(j, 21, 10));
				return 2;
			}
			/*
			 * ADRP + 同じレジスタへの LDR (番地の表から読む形: adrp x8, …; ldr x8, [x8, #…]): 番地はレジスタに作らず、基点から直に読む
			 * (mov rax, [基点]; mov r, [rax + 差]。フラグも壊さない)。差が 32 ビットに収まるように、基点から 2 GB までは 1 つ目、6 GB までは 2 つ目 (+ 4 GB) から
			 */
			if ((a->bb || a->dmap >= 2) && ((j & 0xffc00000) == 0xf9400000 || (j & 0xffc00000) == 0xb9400000) && BITS(j, 4, 0) == rd && BITS(j, 9, 5) == rd) {
				const u64 off = v + ((u64)BITS(j, 21, 10) << BITS(j, 31, 30)) - a->bb;
				if (a->dmap == 4) {
					x_movi(a, RAX, off + a->bb);
					one(t, j, Mem(RAX, 0));
					return 2;
				}
				if (a->dmap >= 2) {
					if ((i64)off >= -0x80000000ll && (i64)off <= 0x7fffffffll) {
						x_mov(a, W1, RAX, bbin(a));
						one(t, j, Mem(RAX, (i32)off));
						return 2;
					}
				} else {
					const int hi = off >= 0x80000000ull;
					if (off < 0x180000000ull) {
						x_mov(a, W1, RAX, Mem(RBP, JO(bbase) + 8 * hi));
						one(t, j, Mem(RAX, (i32)(u32)(off - ((u64)hi << 32))));
						return 2;
					}
				}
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
			struct opd o = G(n);
			if (w && d0 == n && o.reg < 0 && imm && (!t->fl || !t->live[t->k])) {
				clob(t);
				x_alui(a, W1, sub ? A_SUB : A_ADD, o, imm);
				return 1;
			}
			int d = dreg(d0, RAX);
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
		} else if (w && rd == n && rd != 31 && G(rd).reg < 0) {
			x_alui(a, W1, sub ? A_SUB : A_ADD, G(rd), imm);
		} else {
			int d = dreg(rd, RAX);
			struct opd o = G(n);
			if (o.reg != d)
				x_mov(a, w, d, o);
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
		} else if (w && d0 == rn && d0 != 31 && G(d0).reg < 0) {
			if (fits) {
				x_alui(a, W1, op, G(d0), (i32)m);
			} else {
				x_movi(a, RCX, m);
				x_alu_mr(a, W1, op, G(d0), RCX);
			}
		} else {
			int d = dreg(d0, RAX);
			if (!fits)
				x_movi(a, RCX, m);
			struct opd s = gopd(t, rn, RAX);
			if (s.reg != d)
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
			if (w && hw == 3) {
				/* 上の 16 ビットを入れ替える (arm64e の PAC の合い言葉 movk x17, #…, lsl #48 が、命令の 1.3% ある): 左へ 16 ずらして下に入れ、右へ 16 回す。26 → 15 バイト */
				x_mov(a, W1, d, G(rd));
				x_shi(a, W1, 4, d, 16);
				if (v)
					x_alui(a, W1, A_OR, R(d), (i32)BITS(i, 20, 5));
				x_shi(a, W1, 1, d, 16);
				dput(t, rd, W1, d);
				return 1;
			}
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
		while (t->k + (u32)used < t->lim) { /* 続く MOVK もまとめる */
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
	gload(t, w, scratch, rm);
	x_shi(a, w, op[type], scratch, n);
	return R(scratch);
}
/* d0 = a op b (ADD、SUB、論理)。rn は 31 で 0、SP で SP。b は rcx か、ゲストのレジスタの置き場所 */
static void alu3(struct tr *t, int w, int op, unsigned rd, unsigned rn, struct opd b)
{
	struct as *a = &t->a;
	if (w && rd != 31 && G(rd).reg < 0) {
		struct opd m = G(rd);
		if (rd == rn && b.reg >= 0) {
			x_alu_mr(a, W1, op, m, b.reg);
			return;
		}
		if (op != A_SUB && rn != 31 && G(rn).reg >= 0 && b.reg < 0 && b.base == RBP && b.disp == m.disp) {
			x_alu_mr(a, W1, op, m, G(rn).reg);
			return;
		}
	}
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
	else {
		struct opd o = G(rn);
		if (o.reg != d)
			x_mov(a, w, d, o);
	}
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
		gload(t, w, RAX, rn);
		gload(t, w, RCX, rm);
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
		gload(t, w, RCX, rm);
		gload(t, w, RAX, rn);
		x_op(a, w, 0xd3, 1, R(RAX), 0);
		dput(t, rd, W1, RAX);
		return 1;
	case 16: case 17: case 18: case 19: { /* CRC32 (zlib): interp.c の crc32_clmul と同じ計算を、フラグを壊さずに */
		const unsigned sz = op & 3, bits = 8u << sz;
		if ((sz == 3) != w || !(jit_feat & FEAT_CLMUL))
			return 0;
		if (rd == 31)
			return 1;
		v_op(a, 0, 0, 0x66016e, 13, 0, gopd(t, rn, RAX), 0); /* vmovd: 前の CRC */
		v_op(a, 1, 0, 0x66016e, 12, 0, gopd(t, rm, RAX), 0);
		v_op(a, 0, 0, 0x6601ef, 12, 12, R(13), 0);
		if (bits < 64) { /* 上に寄せる */
			v_op(a, 0, 0, 0x660173, 6, 12, R(12), 1);
			e8(a, 64 - bits);
		}
		x_movi(a, RAX, 0xb4e5b025f7011641ull);
		v_op(a, 1, 0, 0x66016e, 14, 0, R(RAX), 0);
		v_op(a, 0, 0, 0x660344, 12, 12, R(14), 1); /* vpclmulqdq */
		e8(a, 0);
		x_movi(a, RAX, 0x1db710641ull);
		v_op(a, 1, 0, 0x66016e, 14, 0, R(RAX), 0);
		v_op(a, 0, 0, 0x660344, 12, 12, R(14), 1);
		e8(a, 0);
		const int d = dreg(rd, RAX);
		if (bits < 32) { /* 使わなかった上の CRC を足す */
			v_op(a, 0, 0, 0x660173, 3, 12, R(12), 1);
			e8(a, 8);
			v_op(a, 0, 0, 0x660173, 2, 13, R(13), 1);
			e8(a, bits);
			v_op(a, 0, 0, 0x6601ef, 12, 12, R(13), 0);
			v_op(a, 0, 0, 0x66017e, 12, 0, R(d), 0);
		} else {
			v_op(a, 0, 0, 0x660316, 12, 0, R(d), 1); /* vpextrd */
			e8(a, 2);
		}
		dput(t, rd, W1, d);
		return 1;
	}
	case 20: case 21: case 22: case 23: { /* CRC32C */
		unsigned sz = op & 3;
		if ((sz == 3) != w)
			return 0;
		gload(t, 0, RAX, rn);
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
			if (rm == 31) {
				dputi(t, rd, inv ? (w ? ~0ull : 0xffffffffu) : 0);
				return 1;
			}
			int d = dreg(rd, RAX);
			x_mov(a, w, d, G(rm));
			if (inv)
				x_op(a, w, 0xf7, 2, R(d), 0); /* not はフラグを変えない */
			dput(t, rd, W1, d);
			return 1;
		}
		clob(t);
		if (opc == 3 && rd == 31 && !inv) {
			struct opd b = shifted(t, w, rm, type, n, RCX);
			if (rn != 31 && G(rn).reg < 0 && b.reg >= 0) {
				x_op(a, w, 0x85, b.reg, G(rn), 0);
			} else {
				int x = greg(t, rn, w, RAX);
				x_op(a, w, 0x85, x, b, 0);
			}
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
				if (G(n).reg < 0)
					x_alu_mr(a, w, A_CMP, G(n), RCX);
				else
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
			if (rn != 31 && G(rn).reg < 0 && b.reg >= 0)
				x_alu_mr(a, w, A_CMP, G(rn), b.reg);
			else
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
			gload(t, W1, RAX, rn);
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
			gload(t, w, RAX, rn);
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
		gload(t, w, RAX, rn);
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
				gload(t, w, RAX, rn);
				x_alui(a, w, sub ? A_CMP : A_ADD, R(RAX), (i32)rm);
			}
		} else {
			struct opd m = gopd(t, rm, RCX);
			if (sub) {
				if (rn != 31 && G(rn).reg < 0 && m.reg >= 0)
					x_alu_mr(a, w, A_CMP, G(rn), m.reg);
				else
					x_alu(a, w, A_CMP, greg(t, rn, w, RAX), m);
			} else {
				gload(t, w, RAX, rn);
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
			gload(t, w, d, rn);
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
		if (!par && !inv && !inc && G(rd).reg >= 0 && rd == rn) {
			int d = G(rd).reg;
			if (rd == rm) {
				if (!w)
					x_mov(a, 0, d, R(d));
				return 1;
			}
			CMOV(a, w, cc ^ 1, d, gopd(t, rm, RCX));
			return 1;
		}
		/* 偽の時の値を d に (rd が常駐で rn と重ならず par==0 なら直接 rd へ) */
		int d = !par && G(rd).reg >= 0 && rd != rn ? G(rd).reg : RAX;
		gload(t, w, d, rm);
		if (inv)
			x_op(a, w, 0xf7, 2, R(d), 0);
		if (inc)
			x_lea(a, w, d, Mem(d, 1));
		struct opd n = gopd(t, rn, RCX);
		if (par == 1) { /* ZF かつ PF でない時に n */
			x_op(a, w, 0x8b, RDX, n, 0);
			CMOV(a, w, CC_NE, RDX, R(d));
			CMOV(a, w, CC_P, RDX, R(d));
			dput(t, rd, W1, RDX);
			return 1;
		}
		CMOV(a, w, cc, d, n);
		if (par == 2)
			CMOV(a, w, CC_P, d, n);
		dput(t, rd, W1, d);
		return 1;
	}
	case 6:
		if (BIT(i, 29))
			return 0;
		return BIT(i, 30) ? dp_1src(t, i) : dp_2src(t, i);
	}
	return 0;
}

static int base_reg(struct tr *t, unsigned rn, int scratch);
#include "jit_simd.h"

/* --- メモリ --- */
/* 番地を置くレジスタ (置き場所が cpu の中なら scratch に読む)。TBI の印がありうる命令では、EFLAGS を壊さずに上位 8 ビットを符号拡張 (interp.c の UA) する */
static int base_reg(struct tr *t, unsigned rn, int scratch)
{
	unsigned n = rn == 31 ? SP : rn;
	if (t->tbi[t->k]) {
		struct as *a = &t->a;
		int cnt = scratch == RCX ? RDX : RCX;
		x_movi(a, cnt, 8);
		v_op(a, 1, 0, 0x6602f7, scratch, cnt, G(n), 0);
		v_op(a, 1, 0, 0xf302f7, scratch, cnt, R(scratch), 0);
		return scratch;
	}
	return greg(t, n, W1, scratch);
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
	if (t->tbi[t->k])
		b = greg(t, n, W1, RAX);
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
		v_op(a, 0, 0, 0xf3016f, 12, 0, m, 0); /* vmovdqu xmm12, m */
		if (rt != 31) {
			struct opd o0 = G(rt);
			if (o0.reg >= 0)
				v_op(a, 1, 0, 0x66017e, 12, 0, o0, 0); /* vmovq d0, xmm12 */
			else
				v_op(a, 0, 0, 0x6601d6, 12, 0, o0, 0); /* vmovq [rbp+off], xmm12 */
		}
		if (rt2 != 31) {
			v_op(a, 1, 0, 0x660316, 12, 0, G(rt2), 1);     /* vpextrq d1/[rbp+off], xmm12, 1 */
			e8(a, 1);
		}
		return;
	}
	if (rt == 31 && rt2 == 31) {
		v_op(a, 0, 0, 0x6601ef, 12, 12, R(12), 0); /* vpxor */
	} else {
		if (rt == 31) {
			v_op(a, 0, 0, 0x6601ef, 12, 12, R(12), 0);
		} else {
			struct opd o0 = G(rt);
			if (o0.reg >= 0)
				v_op(a, 1, 0, 0x66016e, 12, 0, o0, 0); /* vmovq xmm12, s0 */
			else
				v_op(a, 0, 0, 0xf3017e, 12, 0, o0, 0); /* vmovq xmm12, [rbp+off] */
		}
		if (rt2 != 31) {
			v_op(a, 1, 0, 0x660322, 12, 12, G(rt2), 1);    /* vpinsrq xmm12, xmm12, s1/[rbp+off], 1 */
			e8(a, 1);
		}
	}
	v_op(a, 0, 0, 0xf3017f, 12, 0, m, 0); /* vmovdqu m, xmm12 */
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
		int eb = t->tbi[t->k] ? greg(t, rn == 31 ? SP : rn, W1, RCX) : b;
		x_store(a, W1, Mem(RBP, JO(cpu.ex_addr)), eb);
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
	int eb = t->tbi[t->k] ? greg(t, rn == 31 ? SP : rn, W1, RAX) : b;
	x_alu(a, W1, A_CMP, eb, Mem(RBP, JO(cpu.ex_addr)));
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
			if (BIT(i, 26) || BIT(i, 21) || BITS(i, 11, 10) || (o >= 2 && opc == 3) || (o == 3 && opc == 2))
				return 0;
			if (!o) { /* STLUR: STLR と同じく xchg で */
				int b = base_reg(t, BITS(i, 9, 5), RDX);
				x_mov(a, W1, RAX, gopd(t, rt, RAX));
				mark(t);
				x_op(a, (opc == 3 ? W1 : 0) | (opc == 0 ? B8R : 0), (opc == 1 ? 0x660000 : 0) | (opc == 0 ? 0x86 : 0x87), RAX, Mem(b, (i32)(BITS(i, 20, 12) << 23) >> 23), 0);
				return 1;
			}
			one(t, i, Mem(base_reg(t, BITS(i, 9, 5), RAX), (i32)(BITS(i, 20, 12) << 23) >> 23));
			return 1;
		}
		if (BIT(i, 26) && opc == 3)
			return 0;
		if (!BIT(i, 26) && opc == 3)
			return 1;
		movpc(t, RAX, pc_of(t, t->k) + (u64)((i64)((u64)BITS(i, 23, 5) << 45) >> 43));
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
#define JC_PC JO(jc)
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
/*
 * 戻り番地の積みすぎを見る (EFLAGS を壊す)。積みすぎなら、いったん抜けると捨てられるので、この命令からやり直す。2026-12-19 に、見比べて S_rasfull へ
 * 飛ぶ形 (cmp rsp,[ras_lim]; jb rel32 の 13 バイトと rel 1 個) をやめた: 積む所は 64 KB の境目のすぐ下なので、空きは rsp のビットで分かる。無ければ、
 * この bt の命令の 3 バイト目 (e4 0f = in al,0x0f) へ飛んで特権命令の例外にし、a64_jit_priv がこの命令の pc を出して S_stop へ向ける。6 バイト、
 * rel 無し、ふだんは飛ばない分岐。
 * 置く所は 2 通り (どの呼び出しも、積む前か、積んですぐ後にどちらかを通る。見る前に積めるのは 1 回 = 16 バイトまでで、境目の下にはその空きがある):
 * - 呼ぶ側: BL / BLR の前 (ras_push)。x30 を書く前に見る (やり直す時に、BLR x30 の飛び先が残っているように)
 * - 呼ばれる側: 入口の頭 (EK_CALL)。共有キャッシュの分のファイルを作る時 (a64_jit_cut がビット 1 を返す時) は、BL の先が同じファイルに入るなら
 *   呼ぶ側に置かず、先の入口に 1 つ置く (BL は 1 ページに 104 個、その先は 7 個ほど)。先のページがファイルから入らなかった時のために、
 *   ファイルの範囲 (jit_bspan) の内でふつうに変換するブロックは、どれも頭に置く
 */
static void ras_check(struct as *a)
{
	static const u8 full[6] = {0x0f, 0xba, 0xe4, RAS_BIT, 0x70 | CC_AE, 0xfc}; /* bt esp,15; jae -4 */
	for (int k = 0; k < 6; k++)
		e8(a, full[k]);
}
/* call の前: 積みすぎを見て (check が 0 なら、行き先の入口が見る)、ゲストの戻り番地を x30 とスタックに置く。x30 が常駐でなければ rdx を使う */
static void ras_push(struct tr *t, int check)
{
	struct as *a = &t->a;
	if (check)
		ras_check(a);
	const int r = gmap[30] >= 0 ? gmap[30] : RDX;
	movpc(t, r, pc_of(t, t->k + 1)); /* フラグは、呼ぶ側が clob で片付けてある (ras_check も壊す) */
	if (r == RDX)
		dput(t, 30, W1, RDX);
	if (r >= 8)
		e8(a, 0x41);
	e8(a, 0x50 | (r & 7)); /* push */
}
static void ras_land(struct tr *t, int form)
{
	struct as *a = &t->a;
	/*
	 * 積んだゲストの戻り番地を捨てる。この 1 バイトが、命令のコードの終わり (この後ろには何も書かない)。map に form (BL は JMAP_CALL、BLR は JMAP_CALLR) と
	 * 書き、捨てる時に blk_kill がここを書き換える。BL は、この前の 5 バイトが call (AOT のファイルは、つなぐ所をこの決まりから出す: aot_file.h)
	 */
	e8(a, JLAND);
	t->mk = form;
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
		if (t->a.dmap && (!a64_jit_canlink || !a64_jit_canlink(to))) {
			ras_push(t, 1);
			x_movpc_bb(a, RAX, to, 0);
			x_calls(a, S_callmiss);
			ras_land(t, JMAP_CALLR);
			return 1;
		}
		ras_push(t, !(t->pm && (a64_jit_cut(to) & 2)));
		/* rel32 が 64 バイトの行をまたがない所に (つなぐ時に書き換える。direct map は実行時に書き換えないので不要) */
		if (!t->a.dmap)
			while (((uintptr_t)a->p + 1) % 64 > 60)
				x_nop(a, 1);
		e8(a, 0xe8);
		link_site(t, to);
		ras_land(t, JMAP_CALL);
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
			else
				FL_SKIP_K(t);
			t->fl = F_NONE;
			movpc(t, RAX, pc + 4);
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
				t->nobind = 1;
				exit_to(t, pc + 4);
				t->nobind = 0;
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
			const int r30 = rn == 30 && gmap[30] >= 0; /* ふつうの ret: x30 のレジスタを直に比べる (外れた時は、S_retmiss30 が rax に入れる) */
			if (!r30)
				x_mov(a, W1, RAX, gopd(t, rn, RAX));
			x_alu(a, W1, A_CMP, r30 ? gmap[30] : RAX, Mem(RSP, 8));
			e8(a, 0x0f); /* 外れたら共通の部分へ直に (rax = 戻り先) */
			e8(a, 0x80 | CC_NE);
			e_srel(a, r30 ? S_retmiss30 : S_retmiss, 0);
			e8(a, 0xc3);
			return -1;
		}
		if (opc == 1) { /* BLR */
			clob(t);
			x_mov(a, W1, RAX, gopd(t, rn, RAX));
			ras_push(t, 1);
			x_jcidx(a);
			x_alu(a, W1, A_CMP, RAX, jc_opd(JC_PC));
			int c = cold(t, COLD_MISSCALL);
			x_jcold(t, CC_NE, c);
			struct opd h = jc_opd(JC_HOST);
			x_op(a, 0, 0xff, 2, h, 0);
			cold_back(t, c);
			ras_land(t, JMAP_CALLR);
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
static void scan_impl(const u8 *code, u64 va, u64 size, void (*mark)(u64 pc, int flags), int (*in_code)(u64 pc), int ext)
{
	int fresh = 1;
	for (u64 o = 0; o + 4 <= size; o += 4) {
		u64 pc = va + o;
		u32 i;
		memcpy(&i, code + o, 4);
		if (fresh && i && i != 0xd503201f) { /* 詰め物の nop と 0 は飛ばす */
			mark(pc, ext ? 2 : 0);
			fresh = 0;
		} else if (!fresh && !(pc & 0xfff)) {
			mark(pc, ext ? 2 : 0); /* ブロックはページをまたがない: 前のページから続いて来る所 */
		}
		u64 to = 0;
		if ((i & 0x7c000000) == 0x14000000) {
			to = pc + (u64)((i64)((u64)i << 38) >> 36);
			fresh |= !(i >> 31);
		} else if ((i & 0xff000010) == 0x54000000 || (i & 0x7e000000) == 0x34000000) {
			to = pc + (u64)((i64)((u64)(i >> 5) << 45) >> 45 << 2);
		} else if ((i & 0x7e000000) == 0x36000000) {
			to = pc + (u64)((i64)((u64)(i >> 5) << 50) >> 50 << 2);
		} else if (i >> 24 == 0xd4 || (i >> 25 == 0x6b && (i >> 21 & 3) != 1) || !(i >> 27 & 3) || ((i & 0xfffff01f) == 0xd503301f && BITS(i, 7, 5) >= 6)) {
			fresh = 1; /* ends_block と同じ: 次の命令は、ここからは続かない (ISB と SB の次は、出口から来る) */
		} else if (i == 0xd503237f || i == 0xd503245f) { /* PACIBSP、BTI c */
			mark(pc, ext ? 2 : 0);
		}
		if (to && in_code(to)) {
			int fl = (i & 0xfc000000) == 0x94000000 ? 1 : 0;
			if (ext && (to & ~0xfffull) != (pc & ~0xfffull))
				fl |= 2;
			mark(to, fl);
		}
	}
}
void a64_jit_scan(const u8 *code, u64 va, u64 size, void (*mark)(u64 pc, int call), int (*in_code)(u64 pc))
{
	scan_impl(code, va, size, mark, in_code, 0);
}
void a64_jit_scan_ex(const u8 *code, u64 va, u64 size, void (*mark)(u64 pc, int flags), int (*in_code)(u64 pc))
{
	scan_impl(code, va, size, mark, in_code, 1);
}
/* page は 4 KB の中身。できなければ NULL */
/* フラグが要る所を後ろから (live[k]: 命令 k の前で要るか)。終わりの命令 (途中にもある) の後ろは、後ろの命令からは続かない */
static void calc_live(struct tr *t, u64 pc, u32 n, u8 *live)
{
	int l = 0;
	live[n] = 0;
	for (u32 k = n; k-- > 0;) {
		u32 i = t->code[k];
		int c = t->cls[k];
		if (t->ek[k] & EK_SKIP) {
			live[k] = 1;
			continue;
		}
		if (k == n - 1 && !ends_block(i))
			live[n] = (u8)(l = live_at(t, pc + 4ull * n, 0));
		else if (ends_block(i)) {
			if ((i & 0xfc000000) == 0x14000000)
				l = live_at(t, branch_target(i, pc + 4ull * k), 0);
			else if ((i & 0xfffff01f) == 0xd503301f) /* ISB、SB */
				l = live_at(t, pc + 4ull * (k + 1), 0);
			else if (i >> 25 == 0x6b) /* BR、BLR、RET */
				l = flag_call(pc + 4ull * k, i);
			else
				l = 1;
			if (k == n - 1)
				live[n] = (u8)l;
		}
		if ((i & 0xfc000000) == 0x94000000 || (i >> 25 == 0x6b && BITS(i, 22, 21) == 1))
			l = flag_call(pc + 4ull * k, i);
		else if (!(c & 1) && is_cond_branch(i) && !l)
			l = live_at(t, branch_target(i, pc + 4ull * k), 0);
		l = (c & 1) || (l && !(c & 2));
		live[k] = (u8)l;
	}
}
/* 領域レジスタ昇格用: 命令 i が読み書きする GPR (0..30) を集める。0 なら未対応/禁止命令。
 * wf_cand (非 NULL 時): フォルトせず、rd を読まずに全面上書きするレジスタのビット (領域先頭命令の初期ロード省略用) */
static int insn_gprs(u32 i, u32 *used, u8 cnt[32], u32 *wr_mask, u32 *wf_cand)
{
#define RREG(r) do { unsigned _r = (r); if (_r < 31) { *used |= 1u << _r; if (cnt[_r] < 255) cnt[_r]++; } } while (0)
#define WREG(r) do { unsigned _r = (r); if (_r < 31) { *used |= 1u << _r; *wr_mask |= 1u << _r; if (cnt[_r] < 255) cnt[_r]++; } } while (0)
	if (wf_cand)
		*wf_cand = 0;
	switch (BITS(i, 28, 25)) {
	case 8: case 9: { /* dp_imm */
		unsigned rd = BITS(i, 4, 0), rn = BITS(i, 9, 5);
		switch (BITS(i, 25, 23)) {
		case 0: case 1:
			WREG(rd);
			if (wf_cand && rd < 31)
				*wf_cand = 1u << rd;
			return 1;
		case 2: case 4:
			RREG(rn); WREG(rd);
			if (wf_cand && rd < 31 && rn != rd)
				*wf_cand = 1u << rd;
			return 1;
		case 5:
			if (BITS(i, 30, 29) == 3) {
				RREG(rd); WREG(rd);
			} else {
				WREG(rd);
				if (wf_cand && rd < 31)
					*wf_cand = 1u << rd;
			}
			return 1;
		case 6:
			RREG(rn);
			if (BITS(i, 30, 29) == 1)
				RREG(rd);
			WREG(rd);
			if (wf_cand && BITS(i, 30, 29) != 1 && rd < 31 && rn != rd)
				*wf_cand = 1u << rd;
			return 1;
		case 7: {
			unsigned rm = BITS(i, 20, 16);
			RREG(rn); RREG(rm); WREG(rd);
			if (wf_cand && rd < 31 && rn != rd && rm != rd)
				*wf_cand = 1u << rd;
			return 1;
		}
		default: return 0;
		}
	}
	case 10: case 11: { /* branch / system */
		if (BITS(i, 30, 26) == 5)
			return BIT(i, 31) ? 0 : 1; /* B のみ許可、BL は不可 */
		if (BITS(i, 30, 25) == 0x1a || BITS(i, 30, 25) == 0x1b) {
			RREG(BITS(i, 4, 0));
			return 1;
		}
		if ((i >> 24) == 0x54 && !BIT(i, 4))
			return 1;
		if (i == 0xd503201f) /* NOP */
			return 1;
		if ((i >> 24) == 0xd5 && BITS(i, 23, 22) == 0 && BITS(i, 20, 19) == 3 && BIT(i, 21) &&
		    BITS(i, 18, 16) == 3 && BITS(i, 15, 12) == 13 && BITS(i, 11, 8) == 0 && (BITS(i, 7, 5) == 2 || BITS(i, 7, 5) == 3)) {
			unsigned rt = BITS(i, 4, 0);
			WREG(rt);
			if (wf_cand && rt < 31)
				*wf_cand = 1u << rt;
			return 1;
		}
		return 0;
	}
	case 4: case 6: case 12: case 14: { /* ldst (メモリ命令なので wf_cand は立てない) */
		unsigned rn = BITS(i, 9, 5), rt = BITS(i, 4, 0);
		switch (BITS(i, 29, 27)) {
		case 5: /* ldst_pair */
			RREG(rn);
			if (BITS(i, 24, 23) & 1)
				WREG(rn);
			if (!BIT(i, 26)) {
				unsigned rt2 = BITS(i, 14, 10);
				if (BIT(i, 22)) {
					WREG(rt); WREG(rt2);
				} else {
					RREG(rt); RREG(rt2);
				}
			}
			return 1;
		case 7: { /* ldst_reg */
			unsigned opc = BITS(i, 23, 22), sz = BITS(i, 31, 30);
			int v = (int)BIT(i, 26);
			RREG(rn);
			if (!BIT(i, 24) && BIT(i, 21)) {
				if (BITS(i, 11, 10) == 0) { /* atomic_op */
					if (v)
						return 0;
					RREG(BITS(i, 20, 16));
					WREG(rt);
					return 1;
				}
				if (BIT(i, 10)) { /* LDRAA / LDRAB */
					if (v)
						return 0;
					WREG(rt);
					if (BIT(i, 11))
						WREG(rn);
					return 1;
				}
				RREG(BITS(i, 20, 16));
			} else if (!BIT(i, 24) && (BITS(i, 11, 10) == 1 || BITS(i, 11, 10) == 3)) {
				WREG(rn); /* pre/post-index writeback */
			}
			if (!v) {
				if (opc == 0)
					RREG(rt);
				else if (!(sz == 3 && opc == 2)) /* PRFM 以外 */
					WREG(rt);
			}
			return 1;
		}
		case 3: /* ldst_lit / LDAPUR / STLUR */
			if (BIT(i, 24)) {
				RREG(rn);
				if (!BIT(i, 26)) {
					if (BITS(i, 23, 22) == 0)
						RREG(rt);
					else
						WREG(rt);
				}
			} else if (!BIT(i, 26) && BITS(i, 31, 30) != 3) {
				WREG(rt);
			}
			return 1;
		case 1:
			if (!BIT(i, 26)) { /* ldst_excl: CAS / LDAR / STLR / LDXR / STXR */
				if (BIT(i, 24))
					return 0;
				int o2 = (int)BIT(i, 23), load = (int)BIT(i, 22), o1 = (int)BIT(i, 21);
				unsigned rs = BITS(i, 20, 16);
				if (o2 && !o1) { /* LDAR / STLR */
					RREG(rn);
					if (load)
						WREG(rt);
					else
						RREG(rt);
					return 1;
				}
				if (o2 && o1) { /* CAS */
					if (BITS(i, 14, 10) != 31)
						return 0;
					RREG(rn); RREG(rt); RREG(rs); WREG(rs);
					return 1;
				}
				if (o1)
					return 0;
				RREG(rn);
				if (load)
					WREG(rt);
				else {
					RREG(rt); WREG(rs);
				}
				return 1;
			}
			/* ldst_struct (LD1/ST1) */
			RREG(rn);
			if (BIT(i, 23)) {
				WREG(rn);
				RREG(BITS(i, 20, 16));
			}
			return 1;
		default:
			return 0;
		}
	}
	case 5: case 13: { /* dp_reg */
		unsigned rd = BITS(i, 4, 0), rn = BITS(i, 9, 5), rm = BITS(i, 20, 16);
		switch (BITS(i, 28, 24)) {
		case 0x0a: case 0x0b:
			RREG(rn); RREG(rm); WREG(rd);
			if (wf_cand && rd < 31 && rn != rd && rm != rd)
				*wf_cand = 1u << rd;
			return 1;
		case 0x1b: {
			unsigned ra = BITS(i, 14, 10);
			RREG(rn); RREG(rm); RREG(ra); WREG(rd);
			if (wf_cand && rd < 31 && rn != rd && rm != rd && ra != rd)
				*wf_cand = 1u << rd;
			return 1;
		}
		case 0x1a:
			switch (BITS(i, 23, 21)) {
			case 0: case 4:
				RREG(rn); RREG(rm); WREG(rd);
				if (wf_cand && rd < 31 && rn != rd && rm != rd)
					*wf_cand = 1u << rd;
				return 1;
			case 2:
				RREG(rn);
				if (!BIT(i, 11))
					RREG(rm);
				return 1;
			case 6:
				if (BIT(i, 30)) { /* dp_1src */
					if (BITS(i, 20, 16) == 1) {
						RREG(rd); WREG(rd);
					} else {
						RREG(rn); WREG(rd);
						if (wf_cand && rd < 31 && rn != rd)
							*wf_cand = 1u << rd;
					}
				} else { /* dp_2src */
					RREG(rn); RREG(rm); WREG(rd);
					if (wf_cand && rd < 31 && rn != rd && rm != rd)
						*wf_cand = 1u << rd;
				}
				return 1;
			default: return 0;
			}
		default:
			return 0;
		}
	}
	case 7: case 15: { /* simd / fp */
		unsigned g = BITS(i, 28, 24);
		if (g == 0x1e && !BIT(i, 24)) {
			if (!BIT(i, 21)) { /* fixed-point SCVTF/UCVTF/FCVTZS/FCVTZU */
				if (BITS(i, 20, 19) == 3)
					WREG(BITS(i, 4, 0));
				else
					RREG(BITS(i, 9, 5));
				return 1;
			}
			if (BITS(i, 15, 10) == 0) {
				unsigned op = BITS(i, 18, 16);
				if (op == 2 || op == 3 || op == 7)
					RREG(BITS(i, 9, 5));
				else
					WREG(BITS(i, 4, 0));
				return 1;
			}
		}
		if (g == 0x0e && !BIT(i, 21) && BIT(i, 10) && !BIT(i, 29)) {
			unsigned imm4 = BITS(i, 14, 11);
			if (imm4 == 1 || imm4 == 3)
				RREG(BITS(i, 9, 5));
			else if (imm4 == 5 || imm4 == 7)
				WREG(BITS(i, 4, 0));
			return 1;
		}
		return 1;
	}
	default:
		return 0;
	}
#undef RREG
#undef WREG
}
static int is_uncond_term(u32 i)
{
	if (ends_block(i))
		return 1;
	if ((i & 0xff00001e) == 0x5400000e) /* B.AL / B.NV */
		return 1;
	if ((i & 0x7d00001f) == 0x3400001f) /* CBZ / TBZ xzr */
		return 1;
	return 0;
}
static int adrp_ldr_pair(const struct tr *t, u32 k, u32 lim)
{
	if (k + 1 > lim)
		return 0;
	u32 i = t->code[k], j = t->code[k + 1];
	if ((i & 0x9f000000) != 0x90000000)
		return 0;
	unsigned rd = BITS(i, 4, 0);
	return ((j & 0xffc00000) == 0xf9400000 || (j & 0xffc00000) == 0xb9400000) && BITS(j, 4, 0) == rd && BITS(j, 9, 5) == rd;
}
static void scan_loops(struct tr *t)
{
	static const u8 free_ord[10] = {16, 17, 29, 30, 19, 20, 9, 8, 1, 0};
	static const u32 res_mask = (1u << 0) | (1u << 1) | (1u << 8) | (1u << 9) | (1u << 16) | (1u << 17) | (1u << 19) | (1u << 20) | (1u << 29) | (1u << 30);
	t->nloops = 0;
	if (!loop_promo_on() || t->n < 2)
		return;
	const int ra = reg_alloc_on();
	const u32 max_loop_len = ra ? 192 : 64;
	/* 先に後ろ向き分岐だけを探す */
	struct {
		u32 l0, l1;
	} cand[MAX_LOOPS * 4];
	u32 ncand = 0;
	for (u32 l1 = 0; l1 < t->n && ncand < MAX_LOOPS * 4; l1++) {
		u32 ins = t->code[l1];
		int is_b = (ins & 0xfc000000) == 0x14000000;
		if (!is_b && !is_cond_branch(ins))
			continue;
		u64 pc1 = pc_of(t, l1), to = branch_target(ins, pc1);
		if (to < t->pc0 || to > pc1 || ((to - t->pc0) & 3))
			continue;
		u32 l0 = (u32)((to - t->pc0) / 4);
		if (l1 - l0 + 1 > max_loop_len || (t->has_loop_bad && t->loop_bad[l0]))
			continue;
		cand[ncand].l0 = l0;
		cand[ncand].l1 = l1;
		ncand++;
	}
	if (!ncand && (!ra || t->n < 3))
		return;
	/* ブロック内 (pm 時はページ全体) の直接分岐の飛び元範囲を集め、領域外からの飛び込みだけを弾く */
	u8 btarget[JIT_MAXP], bext[JIT_MAXP];
	u16 bmin[JIT_MAXP], bmax[JIT_MAXP];
	memset(btarget, 0, t->n);
	memset(bext, 0, t->n);
	const u32 first = (u32)((t->pc0 - t->pgbase) / 4);
	const u32 p0 = t->pm ? 0 : first, p1 = t->pm ? 1024 : first + t->n;
	for (u32 pk = p0; pk < p1; pk++) {
		u32 ik = t->page[pk];
		if ((ik & 0xfc000000) == 0x14000000 || is_cond_branch(ik)) {
			u64 bt = branch_target(ik, t->pgbase + 4ull * pk);
			if (bt >= t->pc0 && bt < t->pc0 + 4ull * t->n && !((bt - t->pc0) & 3)) {
				u32 dk = (u32)((bt - t->pc0) / 4);
				if (pk < first || pk >= first + t->n) {
					bext[dk] = 1;
				} else {
					u32 sk = pk - first;
					if (!btarget[dk]) {
						btarget[dk] = 1;
						bmin[dk] = bmax[dk] = (u16)sk;
					} else {
						if (sk < bmin[dk])
							bmin[dk] = (u16)sk;
						if (sk > bmax[dk])
							bmax[dk] = (u16)sk;
					}
				}
			}
		}
	}
	/* 短い (最内) ループから優先して選ぶ */
	for (u32 a = 0; a < ncand; a++)
		for (u32 b = a + 1; b < ncand; b++)
			if (cand[b].l1 - cand[b].l0 < cand[a].l1 - cand[a].l0) {
				u32 t0 = cand[a].l0, t1 = cand[a].l1;
				cand[a].l0 = cand[b].l0;
				cand[a].l1 = cand[b].l1;
				cand[b].l0 = t0;
				cand[b].l1 = t1;
			}
	const u8 bad_ek = (u8)(EK_SKIP | EK_CALL | EK_EXT | (t->pm && !a64_jit_cut_ext ? EK_ENT : 0));
	u8 cov[JIT_MAXP];
	if (ra)
		memset(cov, 0, t->n);
	for (u32 ci = 0; ci < ncand && t->nloops < MAX_LOOPS; ci++) {
		u32 l0 = cand[ci].l0, l1 = cand[ci].l1;
		u64 to = pc_of(t, l0), pc1 = pc_of(t, l1);
		/* 既存ループとの重なり確認 */
		int ov = 0;
		for (u32 e = 0; e < t->nloops; e++)
			if (!(l1 < t->loops[e].l0 || l0 > t->loops[e].l1)) {
				ov = 1;
				break;
			}
		if (ov)
			continue;
		/* 内側単一入口・リーフ・全命令対応の確認 (ループ内の前向き条件分岐は許可) */
		u32 used = 0, wr_mask = 0, wf_cand = 0;
		u8 cnt[32] = {0};
		int ok = !(t->ek[l0] & EK_SKIP);
		for (u32 k = l0; ok && k <= l1; k++) {
			if (k > l0 && ((t->ek[k] & bad_ek) || bext[k] || (btarget[k] && (bmin[k] < l0 || bmax[k] > l1)))) {
				ok = 0;
				break;
			}
			u32 ik = t->code[k];
			if (k < l1 && is_uncond_term(ik)) {
				ok = 0;
				break;
			}
			if (k < l1 && is_cond_branch(ik)) {
				u64 bt = branch_target(ik, pc_of(t, k));
				if (bt > to && bt <= pc_of(t, k)) { /* 中腹への後ろ向きジャンプ (内側ネスト) は対象外 */
					ok = 0;
					break;
				}
			}
			if (!insn_gprs(ik, &used, cnt, &wr_mask, k == l0 ? &wf_cand : NULL)) {
				ok = 0;
				break;
			}
		}
		if (!ok)
			continue;
		if (wf_cand && adrp_ldr_pair(t, l0, l1))
			wf_cand = 0;
		/* 空き常駐レジスタとホット非常駐レジスタを組む */
		u8 fregs[10];
		u32 nf = 0;
		for (u32 j = 0; j < 10; j++) {
			u8 r = free_ord[j];
			if (gmap[r] >= 0 && !(used & (1u << r)))
				fregs[nf++] = r;
		}
		if (!nf)
			continue;
		u8 hregs[32];
		u32 nh = 0;
		for (u32 r = 0; r < 31; r++)
			if (gmap[r] < 0 && cnt[r] > 0)
				hregs[nh++] = (u8)r;
		if (!nh)
			continue;
		for (u32 a = 0; a < nh; a++)
			for (u32 b = a + 1; b < nh; b++)
				if (cnt[hregs[b]] > cnt[hregs[a]]) {
					u8 tmp = hregs[a];
					hregs[a] = hregs[b];
					hregs[b] = tmp;
				}
		u32 np = nf < nh ? nf : nh;
		if (np > JPROMO_MAX)
			np = JPROMO_MAX;
		u32 tot_cnt = 0;
		for (u32 m = 0; m < np; m++)
			tot_cnt += cnt[hregs[m]];
		if (tot_cnt < 2)
			continue;
		struct loop_plan *lp = &t->loops[t->nloops++];
		memset(lp, 0, sizeof *lp);
		lp->l0 = l0;
		lp->l1 = l1;
		lp->n = (u8)np;
		for (u32 m = 0; m < np; m++) {
			lp->orig[m] = fregs[m];
			lp->hot[m] = hregs[m];
			if (!(wr_mask & (1u << hregs[m])))
				lp->ro_mask |= (u8)(1u << m);
			if (wf_cand & (1u << hregs[m]))
				lp->wf_mask |= (u8)(1u << m);
		}
		if (ra)
			memset(cov + l0, 1, l1 - l0 + 1);
		/* ループ内の前向き条件分岐の合流点に印を付け、フラグ整合と命令融合の境界にする */
		for (u32 k = l0; k < l1; k++) {
			u32 ik = t->code[k];
			if (is_cond_branch(ik)) {
				u64 bt = branch_target(ik, pc_of(t, k));
				if (bt > pc_of(t, k) && bt <= pc1)
					t->ek[(bt - t->pc0) / 4] |= EK_LOOPJOIN;
			}
		}
	}
	/* Pass 2: 非ループ単一入口領域レジスタ割当 (YDK_A64_REG_ALLOC=1) */
	if (!ra || t->n < 3)
		return;
	for (u32 s0 = 0; s0 + 2 < t->n && t->nloops < MAX_LOOPS;) {
		if (cov[s0] || (t->ek[s0] & EK_SKIP) || (t->has_loop_bad && t->loop_bad[s0])) {
			s0++;
			continue;
		}
		u32 u0 = 0, wr0 = 0, wf0 = 0;
		u8 c0[32] = {0};
		if (!insn_gprs(t->code[s0], &u0, c0, &wr0, &wf0) || !(u0 & ~res_mask) || is_uncond_term(t->code[s0])) {
			s0++;
			continue;
		}
		/* s0 から単一入口・空き常駐レジスタが残る範囲で最長領域 [s0, s1] を伸ばす */
		u32 used = u0, s1 = s0;
		u32 lim = s0 + 96 < t->n ? s0 + 96 : t->n;
		u8 dummy_cnt[32] = {0};
		u32 dummy_wr = 0;
		for (u32 k = s0 + 1; k < lim; k++) {
			if (cov[k] || (t->ek[k] & bad_ek) || bext[k] || (btarget[k] && bmin[k] < s0))
				break;
			u32 ik = t->code[k];
			if (is_cond_branch(ik) && !is_uncond_term(ik)) {
				u64 bt = branch_target(ik, pc_of(t, k));
				if (bt >= pc_of(t, s0) && bt <= pc_of(t, k))
					break;
			}
			u32 uk = 0;
			if (!insn_gprs(ik, &uk, dummy_cnt, &dummy_wr, NULL))
				break;
			if (is_uncond_term(ik)) {
				/* 末尾の無条件分岐: 自分先頭へ戻る形 (ループ) は Pass 1 担当なので除く */
				if (((ik & 0xfc000000) == 0x14000000 || is_cond_branch(ik)) && branch_target(ik, pc_of(t, k)) == pc_of(t, s0))
					break;
				if (((used | uk) & res_mask) != res_mask) {
					used |= uk;
					s1 = k;
				}
				break;
			}
			if (((used | uk) & res_mask) == res_mask)
				break;
			used |= uk;
			s1 = k;
		}
		/* 領域外 (s1 より後ろ) からの飛び込みがある合流点を弾いて単一入口を保証 */
		for (;;) {
			u32 cut = s1 + 1;
			for (u32 k = s0 + 1; k <= s1; k++)
				if (btarget[k] && bmax[k] > s1) {
					cut = k;
					break;
				}
			if (cut > s1)
				break;
			s1 = cut - 1;
		}
		if (s1 < s0 + 2) {
			s0++;
			continue;
		}
		/* 確定した [s0, s1] で正確な使用回数・書込・外部出口数を集計 */
		used = 0;
		u32 wr_mask = 0, wf_cand = 0, nexits = 0;
		u8 cnt[32] = {0};
		for (u32 k = s0; k <= s1; k++) {
			u32 ik = t->code[k];
			insn_gprs(ik, &used, cnt, &wr_mask, k == s0 ? &wf_cand : NULL);
			if (is_cond_branch(ik)) {
				u64 bt = branch_target(ik, pc_of(t, k));
				if (bt <= pc_of(t, k) || bt > pc_of(t, s1))
					nexits++;
			}
		}
		if (nexits > 4) {
			/* 外部出口が多すぎると COLD_EXIT が膨らむので 4 個目の出口の手前までに縮める */
			u32 ex = 0;
			for (u32 k = s0; k <= s1; k++) {
				u32 ik = t->code[k];
				if (is_cond_branch(ik)) {
					u64 bt = branch_target(ik, pc_of(t, k));
					if (bt <= pc_of(t, k) || bt > pc_of(t, s1)) {
						if (++ex > 4) {
							s1 = k - 1;
							break;
						}
					}
				}
			}
			for (;;) {
				u32 cut = s1 + 1;
				for (u32 k = s0 + 1; k <= s1; k++)
					if (btarget[k] && bmax[k] > s1) {
						cut = k;
						break;
					}
				if (cut > s1)
					break;
				s1 = cut - 1;
			}
			if (s1 < s0 + 2) {
				s0++;
				continue;
			}
			used = 0;
			wr_mask = 0;
			wf_cand = 0;
			memset(cnt, 0, sizeof cnt);
			for (u32 k = s0; k <= s1; k++)
				insn_gprs(t->code[k], &used, cnt, &wr_mask, k == s0 ? &wf_cand : NULL);
		}
		if (wf_cand && adrp_ldr_pair(t, s0, s1))
			wf_cand = 0;
		u8 fregs[10];
		u32 nf = 0;
		for (u32 j = 0; j < 10; j++) {
			u8 r = free_ord[j];
			if (gmap[r] >= 0 && !(used & (1u << r)))
				fregs[nf++] = r;
		}
		if (!nf) {
			s0++;
			continue;
		}
		/* 非ループ領域は 1 回通過でも元が取れる本数のみ昇格: RO/WF は cnt >= 4、RW は cnt >= 5 */
		u8 hregs[32];
		u32 nh = 0;
		for (u32 r = 0; r < 31; r++) {
			if (gmap[r] >= 0 || cnt[r] < 4)
				continue;
			u32 ro = !(wr_mask & (1u << r));
			u32 wf = !!(wf_cand & (1u << r));
			u32 need = 3u + !ro + !wf;
			if (cnt[r] >= need)
				hregs[nh++] = (u8)r;
		}
		if (!nh) {
			s0++;
			continue;
		}
		for (u32 a = 0; a < nh; a++)
			for (u32 b = a + 1; b < nh; b++)
				if (cnt[hregs[b]] > cnt[hregs[a]]) {
					u8 tmp = hregs[a];
					hregs[a] = hregs[b];
					hregs[b] = tmp;
				}
		u32 np = nf < nh ? nf : nh;
		if (np > JPROMO_MAX)
			np = JPROMO_MAX;
		/* 先頭命令 s0 が選んだ昇格レジスタを 1 本も触らなければ、最初の使用命令まで先送る (無駄な promo_enter 防止) */
		u32 hot_mask = 0;
		for (u32 m = 0; m < np; m++)
			hot_mask |= 1u << hregs[m];
		if (!(u0 & hot_mask)) {
			s0++;
			continue;
		}
		u32 last_use = s0;
		for (u32 k = s0; k <= s1; k++) {
			u32 uk = 0, wrk = 0;
			u8 ck[32] = {0};
			insn_gprs(t->code[k], &uk, ck, &wrk, NULL);
			if (uk & hot_mask)
				last_use = k;
		}
		if (last_use < s1) {
			/* 内部前向き分岐の行き先が last_use より後ろにある場合は縮めすぎない */
			for (u32 k = s0; k <= last_use; k++) {
				u32 ik = t->code[k];
				if (is_cond_branch(ik)) {
					u64 bt = branch_target(ik, pc_of(t, k));
					if (bt > pc_of(t, k) && bt <= pc_of(t, s1)) {
						u32 dk = (u32)((bt - t->pc0) / 4);
						if (dk > last_use && dk <= s1)
							last_use = dk;
					}
				}
			}
			s1 = last_use;
			/* 縮めた結果さらに単一入口を確認 */
			for (;;) {
				u32 cut = s1 + 1;
				for (u32 k = s0 + 1; k <= s1; k++)
					if (btarget[k] && bmax[k] > s1) {
						cut = k;
						break;
					}
				if (cut > s1)
					break;
				s1 = cut - 1;
			}
			if (s1 < s0 + 2) {
				s0++;
				continue;
			}
		}
		struct loop_plan *lp = &t->loops[t->nloops++];
		memset(lp, 0, sizeof *lp);
		lp->l0 = s0;
		lp->l1 = s1;
		lp->n = (u8)np;
		for (u32 m = 0; m < np; m++) {
			lp->orig[m] = fregs[m];
			lp->hot[m] = hregs[m];
			if (!(wr_mask & (1u << hregs[m])))
				lp->ro_mask |= (u8)(1u << m);
			if (wf_cand & (1u << hregs[m]))
				lp->wf_mask |= (u8)(1u << m);
		}
		memset(cov + s0, 1, s1 - s0 + 1);
		u64 pc1 = pc_of(t, s1);
		for (u32 k = s0; k < s1; k++) {
			u32 ik = t->code[k];
			if (is_cond_branch(ik)) {
				u64 bt = branch_target(ik, pc_of(t, k));
				if (bt > pc_of(t, k) && bt <= pc1)
					t->ek[(bt - t->pc0) / 4] |= EK_LOOPJOIN;
			}
		}
		s0 = s1 + 1;
	}
}
#define TBI_PC_N 64
static u64 tbi_pcs[TBI_PC_N];
static inline void tbi_pc_add(u64 pc)
{
	__atomic_store_n(&tbi_pcs[(pc >> 2) & (TBI_PC_N - 1)], pc, __ATOMIC_RELAXED);
}
static inline int tbi_pc_has(u64 pc)
{
	return __atomic_load_n(&tbi_pcs[(pc >> 2) & (TBI_PC_N - 1)], __ATOMIC_RELAXED) == pc;
}
static inline int tbi_ldst_rn(u32 i)
{
	unsigned g = BITS(i, 28, 25);
	if (g != 4 && g != 6 && g != 12 && g != 14)
		return -1;
	unsigned op = BITS(i, 29, 27);
	if (op == 7 || op == 5 || op == 1 || (op == 3 && BIT(i, 24)))
		return (int)BITS(i, 9, 5);
	return -1;
}
static inline u32 tbi_src(u32 i)
{
	if ((i >> 16) == 0xdac1) {
		unsigned op = BITS(i, 15, 10), rn = BITS(i, 9, 5), rd = BITS(i, 4, 0);
		if (rd < 31 && (op == 6 || op == 7 || (rn == 31 && (op == 14 || op == 15 || op == 17))))
			return 1u << rd;
	} else if ((i & 0xffc00000) == 0x92400000) {
		unsigned immr = BITS(i, 21, 16), imms = BITS(i, 15, 10), rd = BITS(i, 4, 0);
		if (rd < 31 && immr == imms + 1 && immr >= 60 && immr <= 63)
			return 1u << rd;
	} else if ((i & 0x7e000000) == 0x36000000) {
		unsigned bit = BIT(i, 31) << 5 | BITS(i, 23, 19), rt = BITS(i, 4, 0);
		if (bit >= 56 && rt < 31)
			return 1u << rt;
	}
	return 0;
}
static inline u32 tbi_kill(u32 i)
{
	unsigned g = BITS(i, 28, 25);
	if (g == 8 || g == 9 || g == 5 || g == 13) {
		unsigned rd = BITS(i, 4, 0);
		return rd < 31 ? 1u << rd : 0;
	}
	if (g == 4 || g == 6 || g == 12 || g == 14) {
		unsigned op = BITS(i, 29, 27);
		if (op == 7 && !BIT(i, 26) && (BITS(i, 23, 22) != 0 || (!BIT(i, 24) && BIT(i, 21) && BIT(i, 10)))) {
			unsigned rt = BITS(i, 4, 0);
			return rt < 31 ? 1u << rt : 0;
		}
		if (op == 5 && !BIT(i, 26) && BIT(i, 22)) {
			unsigned rt = BITS(i, 4, 0), rt2 = BITS(i, 14, 10);
			return (rt < 31 ? 1u << rt : 0) | (rt2 < 31 ? 1u << rt2 : 0);
		}
	}
	return 0;
}
/*
 * TBI (上位 8 ビットタグ付きポインタ) を踏みうるメモリアクセス命令を静的に見つける:
 * autd/xpacd、下位タグ消し (and Xd, Xn, #-2..-16)、上位ビット検査 (tbz/tbnz #56..63) から
 * レジスタの伝播を辿り、該当レジスタを基点とするロード/ストアにだけ t->tbi[k] = 1 を立てる。
 * これにより libobjc の small method list (bit 63 = 1) 等での TBI 例外嵐を未然に防ぐ。
 */
static void scan_tbi(struct tr *t)
{
	memset(t->tbi, 0, t->n);
	const u32 first = (u32)((t->pc0 - t->pgbase) / 4);
	const u32 p0 = first > 64 ? first - 64 : 0;
	const u32 p1 = first + t->n + 32 < 1024 ? first + t->n + 32 : 1024;
	int any = 0;
	for (u32 p = p0; p < p1; p++)
		if (tbi_src(t->page[p])) {
			any = 1;
			break;
		}
	if (any) {
		u32 mask = 0;
		for (u32 p = p0; p < p1; p++) {
			u32 i = t->page[p];
			int rn = tbi_ldst_rn(i);
			if (rn >= 0 && rn < 31 && (mask & (1u << rn)) && p >= first && p < first + t->n)
				t->tbi[p - first] = 1;
			u32 src = tbi_src(i);
			if (src) {
				mask |= src;
			} else if ((i & 0xffe0ffe0) == 0xaa0003e0) {
				unsigned rd = BITS(i, 4, 0), rm = BITS(i, 20, 16);
				if (rd < 31)
					mask = (mask & ~(1u << rd)) | (rm < 31 && (mask & (1u << rm)) ? 1u << rd : 0);
			} else if ((i & 0xbf800000) == 0x91000000 || (i & 0xbf200000) == 0x8b000000) {
				unsigned rd = BITS(i, 4, 0), rn2 = BITS(i, 9, 5);
				if (rd < 31)
					mask = (mask & ~(1u << rd)) | (rn2 < 31 && (mask & (1u << rn2)) ? 1u << rd : 0);
			} else {
				mask &= ~tbi_kill(i);
			}
			if ((i & 0xfc000000) == 0x94000000 || (i >> 25 == 0x6b && BITS(i, 22, 21) == 1))
				mask &= ~0x0003ffffu;
			else if ((i >> 25 == 0x6b && BITS(i, 22, 21) == 2) || i == 0xd503237f)
				mask = 0;
		}
		for (u32 p = p0; p < p1; p++) {
			u32 i = t->page[p];
			if ((i & 0x7e000000) != 0x36000000)
				continue;
			unsigned bit = BIT(i, 31) << 5 | BITS(i, 23, 19), rt = BITS(i, 4, 0);
			if (bit < 56 || rt >= 31)
				continue;
			u32 lo = p > p0 + 16 ? p - 16 : p0;
			for (u32 j = p; j-- > lo;) {
				u32 ij = t->page[j];
				if ((ij >> 25 == 0x6b && BITS(ij, 22, 21) == 2) || ij == 0xd503237f)
					break;
				if (tbi_ldst_rn(ij) == (int)rt && j >= first && j < first + t->n)
					t->tbi[j - first] = 1;
				if (tbi_kill(ij) & (1u << rt))
					break;
			}
			i32 imm = (i32)(BITS(i, 18, 5) << 18) >> 18;
			i64 tp = (i64)p + imm;
			if (tp >= 0 && tp < 1024) {
				u32 hi = (u32)tp + 16 < 1024 ? (u32)tp + 16 : 1024;
				for (u32 j = (u32)tp; j < hi; j++) {
					u32 ij = t->page[j];
					if ((ij >> 25 == 0x6b && BITS(ij, 22, 21) == 2) || ij == 0xd503237f)
						break;
					if (tbi_ldst_rn(ij) == (int)rt && j >= first && j < first + t->n)
						t->tbi[j - first] = 1;
					if (tbi_kill(ij) & (1u << rt))
						break;
				}
			}
		}
	}
	if (!t->pm && !t->a.dmap) {
		for (u32 k = 0; k < t->n; k++)
			if (tbi_pc_has(pc_of(t, k)))
				t->tbi[k] = 1;
	}
}
struct jblk *jit_translate(u64 pc, const u32 *page)
{
	struct tr *t = trp; /* jit_lock の中 */
	if (!t) {
		_Static_assert(sizeof *trp <= (256u << 10), "struct tr が JIT_AUX_TRP を超えた");
		t = trp = VirtualAlloc(jit_aux + JIT_AUX_TRP, sizeof *trp, MEM_COMMIT, PAGE_READWRITE);
		if (!t)
			return NULL;
	}
	u64 t0 = __rdtsc();
	/* 先に変換する道具 (aottool.c) は、ほかの入口で切らずに、ページの終わりまでを 1 つのブロックにまとめる (JIT_MAXP) */
	const int pm = a64_jit_cut != NULL;
	if (!jit_space((pm ? 512 : 128) * 1024, 32 * 1024, 1)) {
		a64_jstat.full++;
		return NULL;
	}
	u32 first = (u32)(pc & 0xfff) / 4, max = !pm ? JIT_MAXI : a64_jit_pmax && a64_jit_pmax < JIT_MAXP ? a64_jit_pmax : JIT_MAXP;
	t->has_loop_bad = 0;
retry:
	memcpy(cur_gmap, gmap, sizeof cur_gmap);
	cur_promo_on = 0;
	t->cur_loop = -1;
	t->nloops = 0;
	jit_ptr = (u8 *)(((uintptr_t)jit_ptr + 15) & ~(uintptr_t)15);
	t->a = (struct as){.p = jit_ptr, .start = jit_ptr, .pool = jit_base, .bb = jit_bemit ? jit_bbase : 0, .dmap = jit_dmap};
	t->page = page;
	t->code = page + first;
	t->pc0 = pc;
	t->pgbase = pc & ~0xfffull;
	t->nlink = t->ncold = t->nloc = 0;
	t->fl = F_NONE;
	t->saved = 1;
	t->pm = pm;
	t->nobind = 0;
	u32 n = 0;
	while (n < max && first + n < 1024) {
		u32 i = t->code[n];
		const int cut = pm ? a64_jit_cut(pc + 4ull * n) : 0;
		t->ek[n] = (u8)((n && cut ? EK_ENT : 0) | (cut & 2 || (!pm && !n && (pc - jit_bbase < jit_bspan || a64_dmap_has(pc))) ? EK_CALL : 0) | (cut & 4 ? EK_EXT : 0));
		t->cls[n++] = (u8)jit_fl_class(i);
		if (!ends_block(i))
			continue;
		if (!pm)
			break;
		/* 終わりの命令の後は、次の入口まで飛ばす (詰め物や、どこからも来ない所)。もう入口が無ければ終わり */
		u32 m = n;
		while (m < max && first + m < 1024 && !a64_jit_cut(pc + 4ull * m))
			m++;
		if (m >= max || first + m >= 1024)
			break;
		for (; n < m; n++) {
			t->cls[n] = 0;
			t->ek[n] = EK_SKIP;
		}
	}
	if (pm && n == max && first + n < 1024 && !ends_block(t->code[n - 1]) && !a64_jit_cut(pc + 4ull * n)) {
		/* 数の限りで切る時は、入口の手前で (続きを、道具が次のブロックとして変換できるように) */
		u32 m = n - 1;
		while (m && !(t->ek[m] & EK_ENT))
			m--;
		if (m)
			n = m;
	}
	t->n = n;
	t->ek[n] = 0;
	calc_live(t, pc, n, t->live);
#ifdef A64_FLAGCHECK
	{
		int (*q)(u64, u32) = a64_jit_flagq;
		a64_jit_flagq = NULL;
		calc_live(t, pc, n, t->live0);
		a64_jit_flagq = q;
	}
#endif
	scan_tbi(t);
	scan_loops(t);
	u16 *const map = t->map;
	u32 done = 0;
	int r = 1, open = 0; /* open: 前の命令から落ちてくる */
	memset(t->canon, 0, n);
	t->lim = 0;
	for (t->k = 0; t->k < n;) {
		u32 k = t->k, i = t->code[k];
		if (t->ek[k] & EK_SKIP) {
			map[k] = JMAP_SKIP;
			t->at[k] = (u32)(t->a.p - t->a.start);
			done = ++t->k;
			continue;
		}
		int enter_lp = -1;
		for (u32 li = 0; li < t->nloops; li++)
			if (t->loops[li].l0 == k) {
				enter_lp = (int)li;
				break;
			}
		if ((t->ek[k] & (EK_ENT | EK_LOOPJOIN)) || enter_lp >= 0) {
			/*
			 * 中の入口・ループ入口: ほかから飛んでくる時と同じ形 (フラグは、要るなら jf に) に揃える。揃えるコードは前の命令の続きに数え、
			 * 入口はその後ろ (飛んでくる側は、もう jf に書いてある)
			 */
			if (open && t->fl && t->live[k]) {
				u8 *s0 = t->a.p;
				fl_save(t);
				map[k - 1] = (u16)(map[k - 1] + ((t->a.p - s0) << 4));
			}
#ifdef A64_FLAGCHECK
			else if (open && t->fl && t->live0[k]) {
				u8 *s0 = t->a.p;
				fl_poison(t);
				map[k - 1] = (u16)(map[k - 1] + ((t->a.p - s0) << 4));
			}
#endif
			t->fl = F_NONE;
			t->saved = 1;
		}
		if (k >= t->lim) {
			u32 m = k + 1;
			while (m < n && !t->ek[m])
				m++;
			for (u32 li = 0; li < t->nloops; li++) {
				if (k < t->loops[li].l0 && t->loops[li].l0 < m)
					m = t->loops[li].l0;
				if (k <= t->loops[li].l1 && t->loops[li].l1 + 1 < m)
					m = t->loops[li].l1 + 1;
			}
			t->lim = m;
		}
		u8 *s = t->a.p;
		t->at[k] = (u32)(s - t->a.start);
		t->canon[k] = (!t->live[k] || !t->fl) && (t->cur_loop < 0 || enter_lp >= 0);
		t->mk = F_NONE;
		if (t->ek[k] & EK_CALL) /* ブロックの頭か中の入口なので、フラグは EFLAGS に無い。この命令のコードに数える (a64_jit_priv が、この命令からやり直させる) */
			ras_check(&t->a);
		if (enter_lp >= 0) {
			struct loop_plan *lp = &t->loops[enter_lp];
			promo_enter(&t->a, lp, 0);
			lp->lo_off = (u16)(t->a.p - t->a.start);
			lp->body_ptr = t->a.p;
			lp->active = 1;
			cur_promo_on = 1;
			for (u32 m = 0; m < lp->n; m++) {
				cur_gmap[lp->orig[m]] = -1;
				cur_gmap[lp->hot[m]] = gmap[lp->orig[m]];
			}
			t->cur_loop = enter_lp;
		}
		u8 *const body = t->a.p;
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
			if (t->cur_loop >= 0) {
				/* 昇格ループ内に未変換命令があった: このループの昇格を外してやり直す */
				if (!t->has_loop_bad) {
					memset(t->loop_bad, 0, t->n);
					t->has_loop_bad = 1;
				}
				t->loop_bad[t->loops[t->cur_loop].l0] = 1;
				goto retry;
			}
			if (t->a.p != body && !t->a.over) {
				/* 途中まで書いてから断った: 書いたものを捨てる (フラグの状態は変えていない約束) */
				t->a.p = body;
				while (t->a.nrel && (t->a.rel[t->a.nrel - 1] & ~REL_PC) >= t->at[k])
					t->a.nrel--;
			}
			if ((i & 0xffe0001f) == 0xd4200000 || !(i >> 16)) {
				/*
				 * BRK と UDF: 止まるだけの命令 (Swift の検査や PAC の失敗の受け口。共有キャッシュでは命令の 1.5% あるが、ふつうは通らない)。
				 * 1 バイトの特権命令を置き、通った時は例外から 1 命令をインタプリタに渡す (a64_jit_priv)。前はインタプリタを呼ぶ 16 バイト。
				 * フラグは、メモリを触る命令のフォルトと同じく、map の形から戻す
				 */
				mark(t);
				e8(&t->a, JTRAP);
				r = -1;
			} else {
				do_interp(t);
				r = ends_block(i) ? -1 : 1;
				if (r < 0) {
					e8(&t->a, 0x0f); /* 戻らないはず */
					e8(&t->a, 0x0b);
				}
			}
		}
		u32 used = r < 0 ? 1 : (u32)r;
		if (t->cur_loop >= 0 && (r < 0 || k + used - 1 >= t->loops[t->cur_loop].l1)) {
			struct loop_plan *lp = &t->loops[t->cur_loop];
			lp->hi_off = (u16)(t->a.p - t->a.start);
			if (r >= 0)
				promo_leave(&t->a, lp, 0);
			memcpy(cur_gmap, gmap, sizeof cur_gmap);
			cur_promo_on = 0;
			t->cur_loop = -1;
		}
		map[k] = (u16)((t->a.p - s) << 4 | t->mk);
		for (u32 m = 1; m < used; m++) {
			map[k + m] = 0;
			t->at[k + m] = (u32)(t->a.p - t->a.start);
		}
		t->k += used;
		done = t->k;
		open = r >= 0;
		if (r < 0) {
			if (!pm)
				break;
			/* まとめている時は、次の入口 (か、飛ばす所) へ続ける。後ろは前の命令からは続かない */
			t->fl = F_NONE;
			t->saved = 1;
		}
	}
	if (t->cur_loop >= 0) {
		memcpy(cur_gmap, gmap, sizeof cur_gmap);
		cur_promo_on = 0;
		t->cur_loop = -1;
	}
	t->at[done] = (u32)(t->a.p - t->a.start);
	if (r >= 0) { /* 続きは別のブロック */
		t->k = done - 1;
		if (t->fl && live_at(t, pc + 4ull * done, 0))
			fl_save(t);
		else
			FL_SKIP_AT(t, pc + 4ull * done);
		x_link(t, -1, pc + 4ull * done);
	}
	/* めったに通らない所 (COLD_EXIT が t->loc に足す場合があるので、t->loc 解決より前に書く) */
	for (u32 c = 0; c < t->ncold; c++) {
		struct as *a = &t->a;
		for (int f = 0; f < 3 && t->cold[c].from[f]; f++) {
			u32 d = (u32)(a->p - t->cold[c].from[f]);
			memcpy(t->cold[c].from[f] - 4, &d, 4);
		}
		switch (t->cold[c].kind) {
		case COLD_INTERP:
			if (t->cold[c].loop >= 0)
				promo_leave(a, &t->loops[t->cold[c].loop], 1);
			if (a->dmap)
				x_movpc_bb(a, RAX, t->cold[c].pc, 1);
			else
				x_movpc(a, RAX, t->cold[c].pc);
			x_calls(a, t->cls[t->cold[c].k] ? S_interpf : S_interp); /* フラグも書く命令 (FJCVTZS) */
			if (t->cold[c].loop >= 0)
				promo_enter(a, &t->loops[t->cold[c].loop], 1);
			e8(a, 0xe9);
			e32(a, (u32)(t->cold[c].back - (a->p + 4)));
			break;
		case COLD_STOP:
			if (t->cold[c].loop >= 0)
				promo_leave(a, &t->loops[t->cold[c].loop], 0);
			/* 9 バイト: call と、止まった後に続ける pc (ブロックの頭からの命令の数)。jit_stopk が帳簿のブロックの pc から戻す */
			x_calls(a, S_stopk);
			e32(a, (u32)(i32)(((i64)t->cold[c].pc - (i64)t->pc0) / 4));
			break;
		case COLD_MISSCALL:
			x_calls(a, S_miss);
			e8(a, 0xe9);
			e32(a, (u32)(t->cold[c].back - (a->p + 4)));
			break;
		case COLD_MISS:
			x_movpc_bb(a, RAX, t->cold[c].pc, 1);
			x_jmps(a, S_miss);
			break;
		case COLD_EXIT: {
			promo_leave(a, &t->loops[t->cold[c].loop], 0);
			t->k = t->cold[c].k;
			if (t->cold[c].pc <= pc_of(t, t->k)) {
				int sc = cold(t, COLD_STOP);
				t->cold[sc].pc = t->cold[c].pc;
				x_mov(a, W1, RAX, Mem(RBP, JO(stop)));
				x_alui(a, 0, A_CMP, Mem(RAX, 0), 0);
				x_jcold(t, CC_NE, sc);
			}
			x_link(t, -1, t->cold[c].pc);
			break;
		}
		}
	}
	/* 中の前向きの分岐に、行き先の位置を入れる */
	for (u32 c = 0; c < t->nloc; c++) {
		u32 d = t->at[t->loc[c].idx] - (t->loc[c].site + 4);
		memcpy(t->a.start + t->loc[c].site, &d, 4);
	}
	struct jlink *lk = t->nlink ? jit_meta(t->nlink * sizeof *lk) : NULL;
	const u32 stub0 = (u32)(t->a.p - t->a.start); /* ここから後ろは、つなぐ口だけ */
	u32 nstub = 0, nlk = 0;
	/* 帳簿は、口のある分を前に、call を後ろに (どちらも書いた順 = site の小さい順) */
	for (int call = 0; call < 2; call++)
		for (u32 c = 0; c < t->nlink; c++) {
			struct as *a = &t->a;
			const u32 site = t->link[c].site;
			u32 stub = 0, d;
			if (jlink_is_call(a->start, site) != call)
				continue;
			if (t->a.dmap) {
				/* direct map: Pass 2 でファイル内の rel32 を直に結ぶので、末尾のつなぐ口は置かない */
				d = 0;
			} else if (call) {
				/* BL: 口を作らず、共通の口へ (jit_resolve_call が、積んである戻り番地から site を出す)。rel にも書かない (置く時に link から直す) */
				d = (u32)(jit_linkcall - (a->start + site + 4));
			} else {
				/* call だけ (JSTUB バイト)。口はコードの終わりに並び、jit_resolve が戻り番地から口の番号を出して、行き先を帳簿 (link の target) から引く */
				stub = (u32)(a->p - a->start);
				d = stub - (site + 4);
				x_calls(a, S_link);
				nstub++;
			}
			memcpy(a->start + site, &d, 4);
			if (lk)
				lk[nlk++] = (struct jlink){.site = site, .stub = stub, .target = t->link[c].target};
		}
	if (t->a.over == 2) {
		fprintf(stderr, "a64jit: 短い分岐が届かない (pc %#llx)\n", (unsigned long long)pc);
		abort();
	}
	if (!t->a.over && t->a.p - t->a.start >= JBLK_MAX)
		t->a.over = 1; /* 帳簿の位置は 2 バイト。命令を減らして作り直す */
	if (t->a.over) {
		if (max == 1) {
			a64_jstat.full++;
			return NULL;
		}
		max = max > JIT_MAXI ? max / 2 : max > 8 ? max / 4 : 1;
		goto retry;
	}
	/* 入口: 頭、BL の後、中へ戻る分岐の先、まとめた時の中の入口 */
	u32 ne = 0;
	u8 *const want = t->want;
	memset(want, 0, done);
	want[0] = 1;
	for (u32 k = 1; k < done; k++)
		if (t->ek[k] & EK_ENT)
			want[k] = 1;
	for (u32 k = 0; k + 1 < done; k++)
		if (JMAP_ISCALL(map[k] & 15))
			want[k + 1] = 1;
	for (u32 c = 0; c < t->nlink; c++) {
		u64 d = (t->link[c].target - pc) / 4;
		if (t->link[c].target >= pc && d < done && t->canon[d])
			want[d] = 1;
	}
	u32 npromo = 0;
	for (u32 li = 0; li < t->nloops; li++)
		if (t->loops[li].active) {
			if (t->loops[li].l0 < done && t->canon[t->loops[li].l0])
				want[t->loops[li].l0] = 1;
			npromo++;
		}
	/*
	 * 帳簿を詰めた形で作る (jit_int.h の struct jblk)。入口はビットの並び: コードの位置は命令の頭 (map の長さを足した所) と決めてあるので、ここで確かめる。
	 * rel のうち、つなぐ口の call の分 (口はコードの終わりに並ぶので、stub0 より後ろの全部) は入れない
	 */
	u8 *eb = jit_meta((done + 7) / 8);
	if (eb)
		memset(eb, 0, (done + 7) / 8);
	for (u32 k = 0, sum = 0; k < done; sum += map[k] >> 4, k++) {
		if (!want[k] || (k && !t->canon[k]))
			continue;
		if (sum != t->at[k]) {
			fprintf(stderr, "a64jit: 入口が命令の頭に無い (pc %#llx、命令 %u)\n", (unsigned long long)pc, k);
			abort();
		}
		if (eb)
			eb[k >> 3] |= (u8)(1u << (k & 7));
		ne++;
	}
	struct jblk *b = jit_meta(sizeof *b);
	u8 *ms = t->mapbuf; /* 1 命令は長くて 3.5 バイト */
	struct jmit mw = {ms, 0};
	for (u32 k = 0; k < done; k++)
		jmap_put(&mw, map[k] >> 4, map[k] & 15);
	u32 nmap = (u32)(mw.p - ms) + mw.hi, nrel = 0, prev = 0;
	u8 *mp = jit_meta(nmap);
	u8 tmp[3];
	for (u32 c = 0; c < t->a.nrel && (t->a.rel[c] & ~REL_PC) < stub0; c++)
		nrel += (u32)(jrel_put(tmp, t->a.rel[c] & ~REL_PC, &prev, (t->a.rel[c] & REL_PC) != 0) - tmp);
	u8 *rl = nrel ? jit_meta(nrel) : NULL;
	struct jpromo *pr = npromo ? jit_meta(npromo * sizeof *pr) : NULL;
	if (!b || !mp || !eb || (nrel && !rl) || (t->nlink && !lk) || (npromo && !pr) || nrel > 0xffff) {
		a64_jstat.full++;
		return NULL;
	}
	if (pr) {
		u32 pi = 0;
		for (u32 li = 0; li < t->nloops; li++)
			if (t->loops[li].active) {
				pr[pi] = (struct jpromo){.lo = t->loops[li].lo_off, .hi = t->loops[li].hi_off, .n = t->loops[li].n};
				memcpy(pr[pi].orig, t->loops[li].orig, t->loops[li].n);
				memcpy(pr[pi].hot, t->loops[li].hot, t->loops[li].n);
				pi++;
			}
	}
	memcpy(mp, ms, nmap);
	prev = 0;
	u8 *rq = rl;
	for (u32 c = 0; c < t->a.nrel && (t->a.rel[c] & ~REL_PC) < stub0; c++)
		rq = jrel_put(rq, t->a.rel[c] & ~REL_PC, &prev, (t->a.rel[c] & REL_PC) != 0);
	*b = (struct jblk){.pc = pc, .host = t->a.start, .size = (u32)(t->a.p - t->a.start), .n = (u16)done, .nlink = (u16)t->nlink, .nstub = (u16)nstub, .nent = (u16)ne,
			   .nmap = (u16)nmap, .nrel = (u16)nrel, .npromo = (u16)npromo, .map = mp, .link = lk, .ent = eb, .rel = rl, .promo = pr};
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
#ifdef A64_FLAGCHECK
	if (nz >> 27 & 1)
		return 0x80000000u;
#endif
	return (nz >> 31) << 15 | (nz >> 30 & 1) << 14 | (~nz >> 29 & 1) << 8 | (nz >> 28 & 1);
}
static u32 to_nzcv(u32 jf)
{
#ifdef A64_FLAGCHECK
	if (jf >> 31)
		return 1u << 27;
#endif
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
	/*
	 * 使う印 (IE、ZE) と設定が同じなら戻さない: 値の変わる ldmxcsr は、この CPU で 40 ns かかる。計算の誤差の印 (PE など) はだれも見ない (mx_sticky)
	 */
	if ((_mm_getcsr() ^ mx) & ~(u32)(_MM_EXCEPT_DENORM | _MM_EXCEPT_OVERFLOW | _MM_EXCEPT_UNDERFLOW | _MM_EXCEPT_INEXACT))
		_mm_setcsr(mx);
	return r;
}
static __attribute__((used)) u32 jit_stepf(struct a64_jthr *j)
{
#ifdef A64_FLAGCHECK
	if (j->jf >> 31 && (jit_fl_class(*(const volatile u32 *)(uintptr_t)j->cpu.pc) & 1))
		j->pad++, j->poison_pc = j->cpu.pc;
#endif
	j->cpu.nzcv = to_nzcv(j->jf);
	u32 r = jit_step(j);
	j->jf = to_jf(j->cpu.nzcv);
	return r;
}
/* S_svcfast から: S_enter / leave_ を通らずに単純 syscall を往復する (1:即再開 2:A64_LIMIT 0:従来A64_SVC) */
static __attribute__((used)) int jit_svc_fast_entry(struct a64_jthr *j)
{
	if (!svc_fast_cb)
		return 0;
	j->cpu.nzcv = to_nzcv(j->jf);
	u64 ep0 = __atomic_load_n(&jit_epoch, __ATOMIC_ACQUIRE);
	j->in_jit = 0;
	__atomic_store_n(&j->act, 0, __ATOMIC_RELEASE);
	int r = svc_fast_cb(j);
	if (r == 1) {
		u64 ep1 = __atomic_load_n(&jit_epoch, __ATOMIC_ACQUIRE);
		if (ep1 != ep0 || j->jc_decom || j->stop != j->stop0) {
			a64_jc_ensure(j);
			j->jf = to_jf(j->cpu.nzcv);
			return 2;
		}
		__atomic_exchange_n(&j->act, ep1, __ATOMIC_SEQ_CST);
		j->in_jit = 1;
		j->jf = to_jf(j->cpu.nzcv);
		return 1;
	}
	if (r == 2)
		j->jf = to_jf(j->cpu.nzcv);
	return r;
}

/* pc のコードを見つけるか作る。無理なら NULL。ゲストのメモリを読むのは錠の外 */
static u8 *find(struct a64_jthr *j, u64 pc, struct jlink *l)
{
	u8 *h = NULL;
	if (a64_hot_state == 1 && pc - a64_hot_lo < a64_hot_hi - a64_hot_lo)
		a64_hot_check();
	if (a64_dsc_state == 1)
		a64_dsc_probe(pc);
	if (a64_dmap_active()) {
		u8 *dh = a64_dmap_find(pc);
		if (dh) {
			if (l) {
				AcquireSRWLockExclusive(&jit_lock);
				if (!l->from->dead && !l->to && l->target == pc)
					link_to_host(l, dh, NULL);
				ReleaseSRWLockExclusive(&jit_lock);
			} else {
				j->jc[pc >> 2 & (A64_JC_N - 1)].host = (u64)(uintptr_t)dh;
				__atomic_store_n(&j->jc[pc >> 2 & (A64_JC_N - 1)].pc, pc, __ATOMIC_RELEASE);
			}
			return dh;
		}
	}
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
		if (pg && (pg->bytes ? memcmp(pg->bytes, page, 4096) != 0 : pg->khash && !a64_aot_same(pg, (const u8 *)page))) {
			/* 知らないうちに中身が変わっていた: 前の変換と混ぜて取っておけない */
			pg->bytes = NULL;
			pg->khash = 0;
			pg->aot_tried = 2;
			keep0.broken |= !page_newer(pg);
		}
		if (pg && !pg->aot_tried && a64_aot_on()) {
			pg->aot_tried = 1;
			pg->bytes = jit_meta(4096);
			if (pg->bytes)
				memcpy(pg->bytes, page, 4096);
			if (a64_aot_load(pg, (const u8 *)page))
				e = ent_find(pc);
		}
		if (!e && pg && jit_translate(pc, (const u32 *)(const void *)page)) { /* ページの帳簿が無ければ、捨てる時に見つけられない */
			e = ent_find(pc);
			a64_jstat.dsc_added += pg && pg->dsc;
		}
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
/* 共通の部分から: cpu.pc の続きのコードの番地を返す。data は、つなぐ口から来た時の戻り番地 (無ければ NULL。call: BL の call から直に来た)。0 なら status で抜ける */
static u8 *resolve(struct a64_jthr *j, const u8 *data, int call)
{
	/* 共通の部分が rsp を 16 の倍数にして呼んでいるか (ずれていても、揃えの要る命令を通るまで気づけない) */
	u64 probe __attribute__((aligned(16)));
	volatile uintptr_t probe_at = (uintptr_t)&probe;
	if (probe_at & 15) {
		fprintf(stderr, "a64jit: 共通の部分からの呼び出しで、スタックの揃えがずれている (call %d)\n", call);
		abort();
	}
	struct a64_cpu *c = &j->cpu;
	a64_jstat.resolves++;
	struct jlink *l = NULL;
	if (data) {
		/*
		 * つなぐ口から: 行き先はブロックの帳簿にある (消えたブロックも blks に残るので引ける)。call なら data は BL の戻る所 (site の 4 バイト後ろ)、
		 * そうでなければ口の call の戻り番地 (口の JSTUB バイト後ろ。終わりの口なら、ブロックの終わりのすぐ後ろ)
		 */
		struct jblk *b = blk_at(data - 1);
		if (b && call) { /* link の後ろの分 (site の小さい順) から、2 分で */
			const u32 at = (u32)(data - b->host) - 4;
			u32 lo = b->nstub, hi = b->nlink;
			while (lo < hi) {
				const u32 mid = (lo + hi) / 2;
				if (b->link[mid].site < at)
					lo = mid + 1;
				else
					hi = mid;
			}
			if (lo < b->nlink && b->link[lo].site == at)
				l = &b->link[lo];
		} else if (b) { /* 口はコードの終わりに、link の前の分の順に並ぶ */
			const size_t d = (size_t)(data - (b->host + b->size - (size_t)JSTUB * b->nstub)), k = d / JSTUB - 1;
			if (d && d % JSTUB == 0 && k < b->nstub)
				l = &b->link[k];
		}
		if (!l) {
			fprintf(stderr, "a64jit: つなぐ口のブロックが見つからない (%p、call %d)\n", (const void *)data, call);
			abort();
		}
		c->pc = l->target;
	}
	if (*j->stop) {
		j->status = A64_LIMIT;
		return NULL;
	}
	if (c->pc & 3) {
		j->status = A64_ALIGN;
		return NULL;
	}
	u8 *h = find(j, c->pc, l);
	if (!h)
		j->status = A64_OK; /* インタプリタで */
	return h;
}
static __attribute__((used)) u8 *jit_resolve(struct a64_jthr *j, const u8 *data)
{
	return resolve(j, data, 0);
}
static __attribute__((used)) u8 *jit_resolve_call(struct a64_jthr *j, const u8 *data)
{
	return resolve(j, data, 1);
}

/* 共通の部分 S_stopk から: data (めったに通らない所の call の後ろ) の命令の数とブロックの pc から、続ける pc を cpu.pc に入れる */
static __attribute__((used)) void jit_stopk(struct a64_jthr *j, const u8 *data)
{
	struct jloc loc;
	i32 d;
	memcpy(&d, data, 4);
	if (!jit_loc_at(data, &loc)) {
		fprintf(stderr, "a64jit: 止まる所のブロックが見つからない (%p)\n", (const void *)data);
		abort();
	}
	j->cpu.pc = loc.pc + (u64)((i64)d * 4);
}

void a64_jit_abandon(struct a64_jthr *j)
{
	j->in_jit = 0;
	__atomic_store_n(&j->act, 0, __ATOMIC_RELEASE);
	if (j->host_mxcsr)
		_mm_setcsr(j->host_mxcsr);
}
/*
 * S_enter は rsp を 64 KB の境目まで一気に下げる。Windows のスタックはガードページを 1 枚ずつ下げて伸びるので、飛び越えると
 * ただのアクセス違反になる。戻り番地を積む所の下まで、上から順に触っておく (スレッドごとに、いちばん下まで 1 回)
 */
static __attribute__((noinline)) void ras_touch(struct a64_jthr *j, u64 from, u64 lo)
{
	for (u64 p = from & ~(u64)4095; p >= lo; p -= 4096)
		(void)*(volatile u8 *)(uintptr_t)p;
	j->ras_touched = lo;
}
static inline __attribute__((always_inline)) enum a64_stop jit_run(struct a64_jthr *j)
{
	struct a64_cpu *c = &j->cpu;
	typedef u32 (*enter_fn)(struct a64_jthr *, u8 *);
	/* S_enter が rsp をそろえる所は、ここの枠より 4 KB 下の境目か、それより上。RAS の下に VEH 用の 16 KB 余白まで触っておく */
	const u64 fp = (u64)(uintptr_t)__builtin_frame_address(0), lo = ((fp - 4096) & ~(u64)(2 * RAS_BYTES - 1)) - RAS_BYTES - 16384;
	if (lo < j->ras_touched || !j->ras_touched)
		ras_touch(j, fp, lo);
	if (c->pc & 3)
		return A64_ALIGN;
	if (*j->stop)
		return A64_LIMIT;
	const u32 jci = (u32)(c->pc >> 2) & (A64_JC_N - 1);
	u8 *h = j->jc[jci].pc == c->pc ? (u8 *)(uintptr_t)j->jc[jci].host : find(j, c->pc, NULL);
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
enum a64_stop a64_jit_run(struct a64_jthr *j)
{
	if (__builtin_expect(j->jc_decom, 0))
		a64_jc_ensure(j);
	/*
	 * 区画の使い直し (seg_retire) との約束: 止める印を戻してから、入った時の数を書く (書き終わるまで、控えも表も読まない)。引退させる側は、控えを消し、
	 * 数を進めてから act を見る。なので、act が 0 か新しければ、このスレッドは古い区画のコードを知らない
	 */
	if (j->stop != j->stop0)
		__atomic_store_n(&j->stop, j->stop0, __ATOMIC_RELEASE);
	__atomic_exchange_n(&j->act, (u64)__atomic_load_n(&jit_epoch, __ATOMIC_ACQUIRE), __ATOMIC_SEQ_CST);
	const enum a64_stop r = jit_run(j);
	__atomic_store_n(&j->act, 0, __ATOMIC_RELEASE);
	return r;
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
	struct jloc loc;
	if (!jit_loc_at(rip, &loc))
		return 0; /* 共通の部分から呼んだ関数の中: cpu は揃っている */
	u32 off = (u32)(rip - loc.host), at = 0, k = 0, form = 0;
	struct jmit mp = {(u8 *)(uintptr_t)loc.map, 0};
	for (; k < loc.n; k++) {
		u32 len = jmap_get(&mp, &form);
		if (at + len > off)
			break;
		at += len;
	}
	if (k == loc.n)
		return 0;
	u32 f = (u32)x->EFlags, cf = f & 1, pf = f >> 2 & 1, zf = f >> 6 & 1, jf = (f >> 7 & 1) << 15 | zf << 14 | (f >> 11 & 1);
	switch (form) {
	case F_SUB: c->nzcv = to_nzcv(jf | cf << 8); break;
	case F_ADD: c->nzcv = to_nzcv(jf | (cf ^ 1) << 8); break;
	case F_FPA: c->nzcv = to_nzcv(pf ? 1 : zf ? 0x4000 : cf ? 0x8100 : 0); break;
	case F_FPB: c->nzcv = to_nzcv(pf ? 1 : zf ? 0x4000 : cf ? 0 : 0x8100); break;
	}
	c->pc = loc.pc + 4ull * k;
	const DWORD64 *g = &x->Rax;
	const struct jpromo *pr = NULL;
	for (u32 pi = 0; pi < loc.npromo; pi++)
		if (off >= loc.promo[pi].lo && off < loc.promo[pi].hi) {
			pr = &loc.promo[pi];
			break;
		}
	u32 skip = 0;
	if (pr)
		for (u32 m = 0; m < pr->n; m++) {
			skip |= 1u << pr->orig[m];
			c->x[pr->hot[m]] = g[(int)gmap[pr->orig[m]]];
		}
	for (int r = 0; r < 32; r++) {
		if (gmap[r] >= 0 && !(skip & (1u << r)))
			*(r == 31 ? &c->sp : &c->x[r]) = g[(int)gmap[r]];
		if (vmap[r] >= 0)
			memcpy(&c->v[r], &(&x->Xmm0)[(int)vmap[r]], 16);
	}
	return 1;
}

int a64_jit_priv(struct a64_jthr *j, void *context)
{
	CONTEXT *x = context;
	const u8 *rip = (const u8 *)(uintptr_t)x->Rip;
	/*
	 * 変換したコードが踏む特権命令は 3 つ (取り置きを直に写すようになったら、ここの番地の範囲も広げる):
	 * 1. ras_check の「bt esp,15; jae -4」の 3 バイト目 (in)。BL / BLR の前 (レジスタはその前の形で、x30 もまだ書いていない。フラグは clob で jf に
	 *    移してある) か、入口の頭 (ほかから飛んでくる時の形。フラグは、要るなら jf にある)。どちらも、その命令からやり直せる
	 * 2. 捨てたブロックの、BL / BLR から戻る所 (blk_kill が pop を hlt に替えた)。レジスタは呼んだ先から戻った時の形、フラグは要らない
	 * 3. BRK / UDF の代わりの 1 バイト (JTRAP)。その命令のコードの終わりにある。メモリを触る命令のフォルトと同じに状態を揃えて、1 命令をインタプリタに渡す
	 */
	static const u8 full[6] = {0x0f, 0xba, 0xe4, RAS_BIT, 0x70 | CC_AE, 0xfc};
	struct jloc loc;
	if (!j->in_jit || !jit_loc_at(rip, &loc))
		return 0;
	/* 2 バイト前から見比べるのは 1 だけ (2 と 3 は、ブロックの頭の命令でもありうる) */
	const int ras = rip >= loc.host + 2 && rip + 4 <= loc.host + loc.size && !memcmp(rip - 2, full, 6);
	if (!ras && *rip != JLAND_DEAD && *rip != JTRAP)
		return 0;
	/* どの命令か (a64_jit_fault と同じ引き方)。end は、その命令のコードの終わり */
	u32 off = (u32)(rip - loc.host), end = 0, k = 0, form = 0;
	struct jmit mp = {(u8 *)(uintptr_t)loc.map, 0};
	for (; k < loc.n; k++) {
		end += jmap_get(&mp, &form);
		if (end > off)
			break;
	}
	if (k == loc.n)
		return 0;
	if (ras) { /* その命令の pc を rax に入れて S_stop へ: レジスタを cpu に揃えて A64_LIMIT で抜け、同じ命令から入り直す */
		x->Rax = loc.pc + 4ull * k;
		x->Rip = (u64)(uintptr_t)S_stop;
		a64_jstat.rasfull++;
		return 1;
	}
	if (*rip == JTRAP) {
		if (JMAP_ISCALL(form) || off != end - 1 || !a64_jit_fault(j, x))
			return 0;
		j->jf = to_jf(j->cpu.nzcv);
		x->Rip = (u64)(uintptr_t)S_tbi;
		a64_jstat.traps++;
		return 1;
	}
	if (!JMAP_ISCALL(form) || off != end - 1) {
		/* 4. 書き換わった direct map のページの入口 (aot.c の dm_kill)。入口なので、レジスタとフラグは飛んでくる時の形。その pc を S_miss へ */
		if (!loc.ent)
			return 0;
		mp = (struct jmit){(u8 *)(uintptr_t)loc.map, 0};
		u32 at = 0;
		for (k = 0; k < loc.n && at <= off; k++) {
			if (at == off && (loc.ent[k >> 3] >> (k & 7) & 1)) {
				x->Rax = loc.pc + 4ull * k;
				x->Rip = (u64)(uintptr_t)S_miss;
				a64_jstat.dead_ret++;
				return 1;
			}
			at += jmap_get(&mp, &form);
		}
		return 0;
	}
	/* pop の代わりに積んだ戻り番地を捨て、次の命令の pc を rax に入れて S_miss へ (続きを探して、新しいコードで走る) */
	x->Rsp += 8;
	x->Rax = loc.pc + 4ull * (k + 1);
	x->Rip = (u64)(uintptr_t)S_miss;
	a64_jstat.dead_ret++;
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
	tbi_pc_add(j->cpu.pc);
	a64_jstat.tbi++;
	j->jf = to_jf(j->cpu.nzcv);
	x->Rip = (u64)(uintptr_t)S_tbi;
	return 1;
}

/*
 * 変換したものの取り置き (a64.aot、direct map のファイル) の鍵。前は jit.o をコンパイルした時刻で、作り直すたびに 8 GB のキャッシュを捨てていた。
 * 2026-12-25 から手で上げる番号にした (JIT_ABI を 1 足すと、前の取り置きは全部使われない)。初めの値は、それまでの取り置きがそのまま使えるもの。
 *
 * 上げる時: 変換したコードどうし、コードと共通の部分 (make_stubs)、コードと帳簿の約束が変わった時。例: 常駐のレジスタ (gmap、vmap)、フラグのしまい方 (jf)、
 * a64_jthr と a64_cpu の並び (下の _Static_assert)、共通の部分の入り方と、そこで壊れるもの、map / rel / link の形、pool_data の中身。
 * 前のコードに誤りが見つかった時も上げる。上げなくてよい時: インタプリタに渡していた命令を直に出すようにした、並びを短くした、など、ブロックの外から見て同じもの
 */
#define JIT_ABI 0
u64 jit_stamp(void)
{
	_Static_assert(offsetof(struct a64_jthr, jf) == 0 && offsetof(struct a64_jthr, status) == 4 && offsetof(struct a64_jthr, stop) == 8 && offsetof(struct a64_jthr, bbase) == 16 &&
			       offsetof(struct a64_jthr, cpu) == 32 && offsetof(struct a64_jthr, mxcsr) == 932 && offsetof(struct a64_jthr, host_rsp) == 944 &&
			       offsetof(struct a64_jthr, ras_base) == 952 && offsetof(struct a64_jthr, save) == 968 && offsetof(struct a64_jthr, bbase2) == 984 && offsetof(struct a64_jthr, bbase_bin) == 992 && offsetof(struct a64_jthr, stubs) == 1000 && offsetof(struct a64_jthr, jc) == 5272 &&
			       sizeof(struct a64_cpu) == 896 && offsetof(struct a64_cpu, v) == 304 && offsetof(struct a64_cpu, pc) == 256 && A64_JC_N == 4096 && JS_N == 11, "a64_jthr の並びが変わった: JIT_ABI を上げて、ここの数を直す");
	u64 h = 0xf9863a881cd767beull ^ ((u64)JIT_ABI << 32);
	u8 *const s[] = {S_interp, S_interpf, S_link, S_miss, S_retmiss, S_retmiss30, S_stop, S_stopk, S_svc, jit_linkcall, S_callmiss};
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
	x_lea(a, W1, RCX, Mem(RBP, -JBIAS)); /* j */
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
	x_lea(a, W1, RBP, Mem(RCX, JBIAS));
	x_store(a, W1, Mem(RBP, JO(host_rsp)), RSP);
	/*
	 * 戻り番地を積む所: 64 KB の境目のすぐ下の RAS_BYTES (rsp のビット RAS_BIT が 1 の所。ras_push がそのビットを見る)。
	 * いちばん下には、どの番地とも合わない 1 を置く
	 */
	x_alui(a, W1, A_AND, R(RSP), -2 * RAS_BYTES);
	x_lea(a, W1, RSP, Mem(RSP, -32));
	x_op(a, W1, 0xc7, 0, Mem(RSP, 8), 4);
	e32(a, 1);
	x_store(a, W1, Mem(RBP, JO(ras_base)), RSP);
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
	S_link = a->p; /* つなぐ口の call から。行き先 (cpu.pc) は jit_resolve が、戻り番地と帳簿から入れる */
	e8(a, 0x5a);   /* pop %rdx */
	x_jmps(a, go);

	/*
	 * つないでいない BL の call から直に (口は無い)。積んである戻り番地 (BL の戻る所) は、呼んだ先の ret のためにそのまま残す。
	 * rsp は 16 の倍数のまま (BL は x30 の push と call で、16 バイト積む) なので、ずらすのは go と同じ 32
	 */
	a->p = (u8 *)(((uintptr_t)a->p + 15) & ~(uintptr_t)15);
	jit_linkcall = a->p;
	x_mov(a, W1, RDX, Mem(RSP, 0));
	spill(a, 0);
	x_lea(a, W1, RSP, Mem(RSP, -32));
	call_c(a, (const void *)jit_resolve_call);
	x_lea(a, W1, RSP, Mem(RSP, 32));
	x_test(a, W1, RAX, RAX);
	e8(a, 0x0f);
	e8(a, 0x84);
	e_srel(a, leave_, 0);
	spill(a, 1);
	x_op(a, 0, 0xff, 4, R(RAX), 0);

	a->p = (u8 *)(((uintptr_t)a->p + 15) & ~(uintptr_t)15);
	S_stopk = a->p; /* めったに通らない所から: call の後ろに、続ける pc (ブロックの頭からの命令の数、4 バイト) */
	e8(a, 0x5a);    /* pop %rdx */
	spill(a, 0);
	x_lea(a, W1, RSP, Mem(RSP, -32));
	call_c(a, (const void *)jit_stopk);
	x_op(a, 0, 0xc7, 0, Mem(RBP, JO(status)), 4);
	e32(a, A64_LIMIT);
	x_jmps(a, leave_);

	a->p = (u8 *)(((uintptr_t)a->p + 15) & ~(uintptr_t)15);
	S_retmiss30 = a->p; /* ret x30 から: 戻り先は x30 のレジスタにある (常駐でなければ、ここは使わない) */
	if (gmap[30] >= 0)
		x_mov(a, W1, RAX, R(gmap[30]));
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
	S_callmiss = a->p; /* rax = 呼び先 (direct map で未結合の BL)。jc を引いて当たれば直に飛び、外れたら S_miss へ */
	x_jcidx(a);
	x_alu(a, W1, A_CMP, RAX, jc_opd(JC_PC));
	u8 *cm = x_jshort(a, CC_NE);
	x_op(a, 0, 0xff, 4, jc_opd(JC_HOST), 0);
	x_here(a, cm);
	x_jmps(a, S_miss);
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
	/* 高速 svc スタブ (jit_stamp の対象スタブの後ろに置くので JIT_ABI 不変) */
	a->p = (u8 *)(((uintptr_t)a->p + 15) & ~(uintptr_t)15);
	S_svcfast = a->p;
	x_store(a, W1, Mem(RBP, JO(cpu.pc)), RAX);
	spill(a, 0);
	x_store(a, W1, Mem(RBP, JO(save[0])), RSP);
	x_mov(a, W1, RSP, Mem(RBP, JO(host_rsp)));
	x_lea(a, W1, RSP, Mem(RSP, -32));
	call_c(a, (const void *)jit_svc_fast_entry);
	x_lea(a, W1, RSP, Mem(RSP, 32));
	x_mov(a, W1, RSP, Mem(RBP, JO(save[0])));
	x_alui(a, 0, A_CMP, R(RAX), 1);
	u8 *sf_slow = x_jshort(a, CC_NE);
	/* 高速復帰: callee-saved GPR (RBX,R12..R15,RDI,RSI) と XMM6..11 は C 側が保存済み。戻り値 x0(RDI)/x1(R8) と caller-saved GPR/XMM0..5 のみ復元 */
	static const u8 rf_gpr[] = {0, 1, 9, 17, 29};
	for (size_t k = 0; k < sizeof rf_gpr; k++)
		x_op(a, W1, 0x8b, gmap[rf_gpr[k]], Mem(RBP, OFF_X(rf_gpr[k])), 0);
	for (int r = 0; r < 6; r++)
		v_op(a, 0, 0, 0x0110, vmap[r], 0, Mem(RBP, OFF_V(r)), 0);
	x_mov(a, W1, RAX, Mem(RBP, JO(cpu.pc)));
	x_jcidx(a);
	x_alu(a, W1, A_CMP, RAX, jc_opd(JC_PC));
	u8 *sf_miss = x_jshort(a, CC_NE);
	x_op(a, 0, 0xff, 4, jc_opd(JC_HOST), 0);
	x_here(a, sf_miss);
	x_jmps(a, S_miss);
	x_here(a, sf_slow);
	x_alui(a, 0, A_CMP, R(RAX), 2);
	u8 *sf_lim = x_jshort(a, CC_E);
	x_op(a, 0, 0xc7, 0, Mem(RBP, JO(status)), 4);
	e32(a, A64_SVC);
	x_jmps(a, leave_);
	x_here(a, sf_lim);
	x_op(a, 0, 0xc7, 0, Mem(RBP, JO(status)), 4);
	e32(a, A64_LIMIT);
	x_jmps(a, leave_);
	if (a->over == 2)
		abort();
	jit_stubs_end = jit_ptr = (u8 *)(((uintptr_t)a->p + 63) & ~(uintptr_t)63);
}
void a64_jit_set_svc_fast(int (*fn)(struct a64_jthr *))
{
	if (!jit_base || !S_svc || !S_svcfast)
		return;
	svc_fast_cb = fn;
	if (fn) {
		i32 rel = (i32)(S_svcfast - (S_svc + 5));
		S_svc[0] = 0xe9;
		memcpy(S_svc + 1, &rel, 4);
		FlushInstructionCache(GetCurrentProcess(), S_svc, 5);
	}
}
void jit_island_emit(u8 *out)
{
	_Static_assert(sizeof pool_data == JIT_ISLAND_POOL, "pool_data size");
	memset(out, 0xcc, JIT_ISLAND_SIZE);
	memcpy(out, pool_data, sizeof pool_data);
	for (int s = 0; s < JS_N; s++) {
		struct as A = {.p = out + JIT_ISLAND_STUB(s), .start = out};
		x_op(&A, 0, 0xff, 4, Mem(RBP, JO(stubs) + 8 * s), 0);
		if (A.p - (out + JIT_ISLAND_STUB(s)) > 8)
			abort();
	}
}

int a64_jit_init(u64 hint, size_t size)
{
	unsigned r[4];
	if (jit_base)
		return 1;

	__cpuid(1, r[0], r[1], r[2], r[3]);
	if ((r[2] & (1u << 12 | 1u << 27 | 1u << 28 | 1u << 20)) != (1u << 12 | 1u << 27 | 1u << 28 | 1u << 20))
		return 0; /* FMA、OSXSAVE、AVX、SSE4.2 */
	int feat = (r[2] >> 25 & 1 ? FEAT_AES : 0) | (r[2] >> 1 & 1 ? FEAT_CLMUL : 0), f16c = r[2] >> 29 & 1;
	__cpuid_count(7, 0, r[0], r[1], r[2], r[3]);
	if ((r[1] & (1u << 3 | 1u << 5 | 1u << 8)) != (1u << 3 | 1u << 5 | 1u << 8)) /* BMI1、AVX2、BMI2 */
		return 0;
	feat |= (r[2] >> 8 & 1 ? FEAT_GFNI : 0) | (r[1] >> 29 & 1 ? FEAT_SHA : 0);
	jit_feat = feat;
	jit_f16c = f16c;
	/* コード、帳簿、消えない帳簿、ブロックの一覧、入口の表、補助領域を続けて 1 つの予約に (ほかの割り当てと混ざると、ゲストの番地や使い回しの busy とぶつかりうる) */
	nseg = a64_jit_segs < 1 ? 1 : a64_jit_segs > SEG_MAX ? SEG_MAX : a64_jit_segs;
	const size_t msize = nseg > 1 ? size : META_RESERVE, psize = nseg > 1 ? PERM_RESERVE : 0;
	const size_t aux_off = size + msize + psize + (BLK_MAX + ENT_MAX) * sizeof(void *);
	size_t all = aux_off + JIT_AUX_SIZE;
	u8 *p = hint ? VirtualAlloc((void *)(uintptr_t)hint, all, MEM_RESERVE, PAGE_NOACCESS) : NULL;
	if (!p)
		p = VirtualAlloc(NULL, all, MEM_RESERVE, PAGE_NOACCESS);
	if (!p)
		return 0;
	_Static_assert(SEG_MAX * sizeof *seg <= (64u << 10), "seg が JIT_AUX_SEG を超えた");
	jit_aux = p + aux_off;
	seg = (struct jseg *)(void *)(jit_aux + JIT_AUX_SEG);
	seg_base = p;
	seg_meta0 = p + size;
	seg_code = size / (size_t)nseg;
	seg_blk = BLK_MAX / (size_t)nseg;
	seg_sm = msize / (size_t)nseg;
	seg_tail = nseg > 1 ? (seg_code / 64 + 0xffff) & ~(size_t)0xffff : 0;
	seg_hi = 0;
	if (!seg_ensure(0)) {
		seg = NULL;
		jit_aux = NULL;
		VirtualFree(p, 0, MEM_RELEASE);
		return 0;
	}
	perm_ptr = perm_commit = p + size + msize;
	perm_end = perm_ptr + psize;
	blks = (struct jblk **)(void *)(p + size + msize + psize);
	jit_end = p + size;
	seg_open(0);
	ents = (struct jent **)(void *)(blks + BLK_MAX); /* 広げられるように、続きを空けておく */
	{
		const char *eb = getenv("YDK_A64_ENT_BITS"), *eg = getenv("YDK_A64_ENTGROW");
		u32 bits = eb && *eb ? (u32)atoi(eb) : (eg && *eg == '0' ? 16u : ENT_BITS_DEF);
		if (bits < 10 || bits > 22)
			bits = ENT_BITS_DEF;
		ent_bits0 = bits;
		ent_n0 = ent_n = 1u << bits;
		ent_sh = 64 - bits;
	}
	pgs = perm(PG_N * sizeof *pgs);
	seg[0].mbase = seg[0].meta = meta_ptr; /* 区画が 1 つなら、表の後ろから */
	perm_keep = perm_ptr;
	if (!VirtualAlloc(ents, ent_n0 * sizeof *ents, MEM_COMMIT, PAGE_READWRITE) || !pgs || !jit_room(0x10000))
		return 0;
	jit_base = p;
	memcpy(cur_gmap, gmap, sizeof cur_gmap);
	make_stubs();
	seg[0].code = jit_stubs_end;
	return 1;
}
void a64_jit_thread(struct a64_jthr *j, const volatile int32_t *stop)
{
	static const volatile int32_t never;
	j->stop = j->stop0 = stop ? stop : &never;
	j->act = 0;
	j->cpu.icache_inval = on_ic_ivau;
	j->in_jit = 0;
	AcquireSRWLockExclusive(&jit_lock);
	if (j->jc_decom) {
		if (VirtualAlloc((u8 *)j + JC_DECOM_OFF, JC_DECOM_LEN, MEM_COMMIT, PAGE_READWRITE))
			j->jc_decom = 0;
	}
	for (int k = 0; k < A64_JC_N; k++)
		j->jc[k].pc = 1;
	bbase_set(j);
	stubs_set(j);
	if (!j->listed) {
		j->listed = 1;
		j->next = threads;
		threads = j;
	}
	ReleaseSRWLockExclusive(&jit_lock);
}
void a64_jit_thread_del(struct a64_jthr *j)
{
	if (!j || !jit_base)
		return;
	AcquireSRWLockExclusive(&jit_lock);
	if (j->listed) {
		for (struct a64_jthr **h = &threads; *h; h = &(*h)->next)
			if (*h == j) {
				*h = j->next;
				break;
			}
		j->next = NULL;
		j->listed = 0;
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
	memset(ents, 0, ent_n * sizeof *ents);
	ents_shrink();
	ent_cnt = 0;
	memset(pgs, 0, PG_N * sizeof *pgs);
	jit_pages = NULL;
	seg_close();
	for (int i = 0; i < seg_hi; i++) {
		seg[i].nb = seg[i].bn0 = 0;
		seg[i].tptr = seg[i].tbase;
		seg[i].state = SEG_FREE;
	}
	perm_ptr = perm_keep;
	seg_open(0);
	thr_flush();
	ReleaseSRWLockExclusive(&jit_lock);
}

/* --- 使い回し (ydkproc を次のゲストのプロセスに渡す。a64run.c の ydk_a64_clean) --- */
void a64_jit_mark(void)
{
	AcquireSRWLockExclusive(&jit_lock);
	keep0.code = jit_ptr;
	keep0.meta = meta_ptr;
	keep0.perm = perm_ptr;
	keep0.seg = seg_cur;
	keep0.live = seg[seg_cur].live;
	keep0.nent = ent_cnt;
	memset(&entst, 0, sizeof entst);
	memset(&segst, 0, sizeof segst);
	keep0.nblk = seg[seg_cur].nb;
	/* この区画を使い直す時は、ここから */
	seg[seg_cur].code = jit_ptr;
	seg[seg_cur].meta = meta_ptr;
	seg[seg_cur].bn0 = seg[seg_cur].nb;
	keep0.st = a64_jstat;
	keep0.broken = 0;
	ReleaseSRWLockExclusive(&jit_lock);
}
/* [from, to) を 0 にする。256 KB より先は Windows に返す */
static int wipe(u8 *from, u8 *to, u8 **commit)
{
	u8 *k = (u8 *)(((uintptr_t)from + (256u << 10) + 4095) & ~(uintptr_t)4095);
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
	seg_close();
	const int one = seg_cur == keep0.seg && segst.switches == 0; /* 戻る所から、区画を替えていない */
	keep = keep && !keep0.broken;
	if (keep) {
#define NEWER(p) ((const u8 *)(p) >= keep0.meta)
		/* 表も一覧も頭に足していくので、新しいものは頭に固まっている。増えたブロックが少なければ触った桶だけを戻す */
		if (one && seg[seg_cur].nb - keep0.nblk <= 2048) {
			for (size_t i = keep0.nblk; i < seg[seg_cur].nb; i++) {
				const struct jblk *b = blks[seg[seg_cur].b0 + i];
				for (u32 k = 0; k < b->n; k++)
					if (b->ent[k >> 3] >> (k & 7) & 1) {
						u32 h = hent(b->pc + 4ull * k);
						while (ents[h] && NEWER(ents[h]))
							ents[h] = ents[h]->next;
					}
			}
			while (jit_pages && page_newer(jit_pages)) {
				u64 base = jit_pages->base;
				u32 h = (u32)((base >> 12) * 0x9e3779b97f4a7c15ull >> 52);
				while (pgs[h] && page_newer(pgs[h]))
					pgs[h] = pgs[h]->next;
				reg_clr(base);
				jit_pages = jit_pages->all;
			}
		} else {
			for (u32 h = 0; h < ent_n; h++)
				while (ents[h] && NEWER(ents[h]))
					ents[h] = ents[h]->next;
			for (u32 h = 0; h < PG_N; h++)
				while (pgs[h] && page_newer(pgs[h]))
					pgs[h] = pgs[h]->next;
			while (jit_pages && page_newer(jit_pages))
				jit_pages = jit_pages->all;
			memset((void *)(uintptr_t)regs, 0, sizeof regs);
		}
		for (struct jpage *p = jit_pages; p; p = p->all) {
			while (p->first && NEWER(p->first))
				p->first = p->first->page_next;
			p->nblk = p->fresh = 0;
			for (const struct jblk *b = p->first; b; b = b->page_next)
				p->nblk++;
		}
		/* 残すブロックと、消すブロックの間のつなぎ */
		for (size_t i = 0; i < seg[keep0.seg].b0 + keep0.nblk; i++) {
			if (i % seg_blk >= seg[i / seg_blk].nb) /* 区画の終わりの、使っていない欄 */
				continue;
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
		a64_jstat = keep0.st;
	} else {
		memset(ents, 0, ent_n * sizeof *ents);
		memset(pgs, 0, PG_N * sizeof *pgs);
		memset((void *)(uintptr_t)regs, 0, sizeof regs);
		jit_pages = NULL;
		a64_jstat = (struct a64_jstat){0};
	}
	for (struct jpage *p = jit_pages; p; p = p->all)
		reg_set(p->base);
	threads = NULL;
	find_since = 0;
	int ok = 1;
	const int from = keep ? keep0.seg : 0;
	u8 *const perm_was = perm_ptr;
	perm_ptr = keep ? keep0.perm : perm_keep;
	if (nseg > 1)
		ok = wipe(perm_ptr, perm_was, &perm_commit);
	for (int i = from; i < seg_hi; i++) {
		struct jseg *g = &seg[i];
		if (!keep) {
			g->code = i ? jit_base + seg_code * (size_t)i : jit_stubs_end;
			g->meta = g->mbase;
			g->bn0 = 0;
		}
		if (g->state == SEG_FREE && g->ccommit <= g->code && g->mcommit <= g->meta)
			continue;
		if (i == from) {
			/* 使い直したことがあれば、前の中身が今の先より後ろにもある */
			ok = ok && wipe(g->code, one ? g->cptr : g->ccommit, &g->ccommit) && wipe(g->meta, one ? g->mptr : g->mcommit, &g->mcommit);
		} else { /* ほかの区画は、丸ごと Windows に返す */
			if (g->ccommit > g->code)
				ok = ok && VirtualFree(g->code, (size_t)(g->ccommit - g->code), MEM_DECOMMIT);
			if (g->mcommit > g->meta)
				ok = ok && VirtualFree(g->meta, (size_t)(g->mcommit - g->meta), MEM_DECOMMIT);
			g->ccommit = g->code;
			g->mcommit = g->meta;
		}
		if (g->tptr > g->tbase)
			memset(g->tbase, 0, (size_t)(g->tptr - g->tbase));
		g->tptr = g->tbase;
		g->cptr = g->code;
		g->mptr = g->meta;
		g->nb = g->bn0;
		g->state = SEG_FREE;
	}
	if (trp) {
		VirtualFree(trp, sizeof *trp, MEM_DECOMMIT);
		trp = NULL;
	}
	ents_shrink();
	ent_cnt = keep ? keep0.nent : 0;
	if (!keep)
		keep0.live = 0;
	seg_open(from);
	memset(&segst, 0, sizeof segst);
	ReleaseSRWLockExclusive(&jit_lock);
	return ok ? keep : -1;
}
void a64_jit_trim(void)
{
	if (!jit_base)
		return;
	AcquireSRWLockExclusive(&jit_lock);
	seg_close();
	memset(ents, 0, ent_n * sizeof *ents);
	memset(pgs, 0, PG_N * sizeof *pgs);
	memset((void *)(uintptr_t)regs, 0, sizeof regs);
	jit_pages = NULL;
	thr_flush();
	/* 休止中の全スレッドの jc のうち 4 KB 境界内に収まる 60 KB を MEM_DECOMMIT (構造体配置・JIT_ABI 不変) */
	for (struct a64_jthr *j = threads; j; j = j->next) {
		if (!j->jc_decom && !((uintptr_t)j & 4095) &&
		    VirtualFree((u8 *)j + JC_DECOM_OFF, JC_DECOM_LEN, MEM_DECOMMIT))
			j->jc_decom = 1;
	}
	if (nseg > 1) {
		u8 *pk = (u8 *)(((uintptr_t)perm_keep + 4095) & ~(uintptr_t)4095);
		if (perm_commit > pk && VirtualFree(pk, (size_t)(perm_commit - pk), MEM_DECOMMIT))
			perm_commit = pk;
		u8 *pt = perm_ptr > pk ? pk : perm_ptr;
		if (pt > perm_keep)
			memset(perm_keep, 0, (size_t)(pt - perm_keep));
	}
	perm_ptr = perm_keep;
	for (int i = 0; i < seg_hi; i++) {
		struct jseg *g = &seg[i];
		g->code = i ? jit_base + seg_code * (size_t)i : jit_stubs_end;
		g->meta = g->mbase;
		g->bn0 = 0;
		g->nb = 0;
		g->live = 0;
		u8 *ck = (u8 *)(((uintptr_t)g->code + 4095) & ~(uintptr_t)4095);
		if (g->ccommit > ck && VirtualFree(ck, (size_t)(g->ccommit - ck), MEM_DECOMMIT))
			g->ccommit = ck;
		if (g->cptr > g->code) {
			u8 *ce = g->cptr > ck ? ck : g->cptr;
			if (ce > g->code)
				memset(g->code, 0, (size_t)(ce - g->code));
		}
		u8 *mk = (u8 *)(((uintptr_t)g->meta + 4095) & ~(uintptr_t)4095);
		if (g->mcommit > mk && VirtualFree(mk, (size_t)(g->mcommit - mk), MEM_DECOMMIT))
			g->mcommit = mk;
		if (g->mptr > g->meta) {
			u8 *me = g->mptr > mk ? mk : g->mptr;
			if (me > g->meta)
				memset(g->meta, 0, (size_t)(me - g->meta));
		}
		if (g->tcommit > g->tbase && VirtualFree(g->tbase, (size_t)(g->tcommit - g->tbase), MEM_DECOMMIT))
			g->tcommit = g->tbase;
		else if (g->tptr > g->tbase)
			memset(g->tbase, 0, (size_t)(g->tptr - g->tbase));
		if (g->bcommit > 0 && !((uintptr_t)(blks + g->b0) & 4095) && !(g->bcommit & 4095) &&
		    VirtualFree(blks + g->b0, g->bcommit, MEM_DECOMMIT))
			g->bcommit = 0;
		g->tptr = g->tbase;
		g->cptr = g->code;
		g->mptr = g->meta;
		g->state = SEG_FREE;
	}
	if (trp) {
		VirtualFree(trp, sizeof *trp, MEM_DECOMMIT);
		trp = NULL;
	}
	ents_shrink();
	ent_cnt = 0;
	find_since = 0;
	keep0.broken = 1;
	keep0.live = 0;
	seg_open(0);
	InterlockedIncrement64(&jit_epoch);
	ReleaseSRWLockExclusive(&jit_lock);
}

/* --- 数える --- */
void a64_jit_note(u32 i)
{
	if (!note) {
		_Static_assert(4096 * sizeof *note <= (64u << 10), "note が JIT_AUX_NOTE を超えた");
		note = VirtualAlloc(jit_aux + JIT_AUX_NOTE, 4096 * sizeof *note, MEM_COMMIT, PAGE_READWRITE);
		if (!note)
			return;
	}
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
	fprintf(f, "a64jit: ブロック %llu、命令 %llu、コード %llu KB、変換 %.2f ms、探す %llu、つなぐ %llu、インタプリタへ %llu、捨てる %llu、あふれ %llu、印の付いた番地 %llu、戻り番地の積みすぎ %llu、捨てたコードへの戻り %llu\n",
		(unsigned long long)s->blocks, (unsigned long long)s->insns, (unsigned long long)s->code >> 10, (double)s->trans_tsc / 3.9e6, (unsigned long long)s->resolves,
		(unsigned long long)s->links, (unsigned long long)s->steps, (unsigned long long)s->invals, (unsigned long long)s->full, (unsigned long long)s->tbi, (unsigned long long)s->rasfull,
		(unsigned long long)s->dead_ret);
	int nu = 0, nr = 0;
	u64 live = 0;
	for (int i = 0; i < seg_hi; i++) {
		nu += seg[i].state == SEG_USED;
		nr += seg[i].state == SEG_RETIRED;
		live += seg[i].live;
	}
	fprintf(f, "a64jit: 区画 %d 個 (コード %llu KB ずつ): 使用中 %d、引退 %d、生きているコード %llu KB。替えた %llu、引退させた %llu、使い直した %llu、その時に捨てたブロック %llu、空きが無かった %llu、%.2f ms (最長 %.2f ms)\n", nseg,
		(unsigned long long)seg_code >> 10, nu, nr, (unsigned long long)live >> 10, (unsigned long long)segst.switches, (unsigned long long)segst.retired, (unsigned long long)segst.reused,
		(unsigned long long)segst.killed, (unsigned long long)segst.wait, (double)segst.tsc / 3.9e6, (double)segst.tmax / 3.9e6);
	fprintf(f, "a64jit: 入口の表: %llu 個、桶 %u、広げた %llu 回、%.2f ms (最長 %.2f ms)\n", (unsigned long long)ent_cnt, ent_n, (unsigned long long)entst.n, (double)entst.tsc / 3.9e6, (double)entst.tmax / 3.9e6);
	fprintf(f, "a64jit: AOT: ページ %llu、ブロック %llu、無かったページ %llu、書いたページ %llu、%.2f ms、前もって入れたページ %llu (状態 %ld)\n", (unsigned long long)s->aot_pages,
		(unsigned long long)s->aot_blocks, (unsigned long long)s->aot_miss, (unsigned long long)s->aot_saved, (double)s->aot_tsc / 3.9e6,
		(unsigned long long)s->hot_pages, a64_hot_state);
	if (a64_dsc_why) {
		fprintf(f, "a64jit: 共有キャッシュの分のファイル: %s、ページ %llu、実行中に足したブロック %llu", a64_dsc_why, (unsigned long long)s->dsc_pages,
			(unsigned long long)s->dsc_added);
		if (s->dmap_hits)
			fprintf(f, "、direct map 引いた %llu", (unsigned long long)s->dmap_hits);
		fprintf(f, "\n");
	}
	for (int k = 0; a64_jit_count && note && k < 40; k++) {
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

/* --- 見本取りのため (jit.h の a64_jit_where) --- */
int a64_jit_where(const void *rip, struct a64_where *w)
{
	const u8 *h = rip;
	memset(w, 0, sizeof *w);
	if (!jit_base)
		return 0;
	if (h >= jit_base && h < jit_stubs_end) {
		static const char *const nm[] = {"enter", "interp", "interpf", "link", "miss", "retmiss", "retmiss30", "stop", "stopk", "svc", "tbi", "linkcall", "callmiss", "svcfast"};
		u8 *const s[] = {S_enter, S_interp, S_interpf, S_link, S_miss, S_retmiss, S_retmiss30, S_stop, S_stopk, S_svc, S_tbi, jit_linkcall, S_callmiss, S_svcfast};
		const u8 *best = NULL;
		w->stub = "pool";
		for (size_t k = 0; k < sizeof s / sizeof *s; k++)
			if (s[k] && s[k] <= h && (!best || s[k] > best))
				best = s[k], w->stub = nm[k];
		return 2;
	}
	AcquireSRWLockShared(&jit_lock);
	struct jloc loc;
	int r = 0;
	if (jit_loc_at(h, &loc)) {
		u32 off = (u32)(h - loc.host), at = 0, k = 0, form;
		struct jmit mp = {(u8 *)(uintptr_t)loc.map, 0};
		for (; k < loc.n; k++) {
			u32 len = jmap_get(&mp, &form);
			if (at + len > off)
				break;
			at += len;
		}
		w->bpc = loc.pc;
		w->pc = loc.pc + 4ull * (k < loc.n ? k : (u32)loc.n - 1);
		w->bhost = loc.host;
		w->bsize = loc.size;
		w->n = loc.n;
		w->off = off;
		w->dsc = loc.dmap || (jit_bbase && loc.pc - jit_bbase < jit_bspan);
		r = 1;
	}
	ReleaseSRWLockShared(&jit_lock);
	return r;
}
u32 a64_jit_imap(const u8 *bhost, u32 *off, u32 max)
{
	AcquireSRWLockShared(&jit_lock);
	struct jloc loc;
	u32 n = 0;
	if (jit_loc_at(bhost, &loc) && loc.host == bhost && loc.n < max) {
		struct jmit mp = {(u8 *)(uintptr_t)loc.map, 0};
		u32 at = 0, form;
		for (; n < loc.n; n++) {
			off[n] = at;
			at += jmap_get(&mp, &form);
		}
		off[n] = at;
	}
	ReleaseSRWLockShared(&jit_lock);
	return n;
}
