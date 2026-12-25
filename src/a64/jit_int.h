/*
 * SPDX-License-Identifier: MIT
 *
 * JIT (jit.c) と AOT (aot.c) で共有する、変換したコードの帳簿。全部 jit_lock の中で変える。
 */
#pragma once
#include "jit.h"
#include "jit_asm.h"
#include <windows.h>

#define JIT_MAXI 96 /* 1 ブロックの命令の数の上限 */
/*
 * 先に変換する道具 (a64_jit_cut がある時) は、ページの入口から終わりまでを 1 つのブロックにまとめる (2026-12-19)。中の入口は ent に並べ、
 * 前へ飛ぶ中の分岐は作る時に結ぶ (つなぎ口も link も置かない)。後ろへ飛ぶ分岐はつなぎ替えられる形のまま (捨てた時に輪から抜けさせる)
 */
#define JIT_MAXP 1024
/*
 * jblk.map: 命令ごとのコードの長さと形を、4 ビットずつの並びに詰めたもの (2026-12-19。前は 1 命令 1 バイト、その前は 2 バイト)。頭から順に読む (jmap_get)。
 * 4 ビットは、バイトの下、上の順。1 つ目が 0〜14 なら jmap_t1 の組、15 なら次の 1 つが 0〜14 で jmap_t2 の組、それも 15 なら、形 (1 つ) と長さ (4 つ、下から)。
 * 表は、共有キャッシュの Foundation など 6 つのライブラリで数えた多い順 (1 つで済むのが 88%、2 つが 8%。平均 0.65 バイト)。表を変えたら、ファイルの形の印
 * (aot_file.h) も変える。
 * 形: 0〜4 はメモリを触る時の EFLAGS の形 (jit.c の F_NONE〜F_FPB)、JMAP_CALL、JMAP_CALLR、JMAP_SKIP
 */
#define JMAP_CALL 5  /* BL。コードの終わりは「call rel32 (つなぐ所)、戻る所の pop (JLAND。捨てる時に blk_kill が JLAND_DEAD に書き換える)」の 6 バイト */
#define JMAP_CALLR 6 /* BLR。コードの終わりの 1 バイトが、同じ戻る所の pop */
#define JMAP_ISCALL(form) ((form) == JMAP_CALL || (form) == JMAP_CALLR)
#define JLAND 0x59      /* pop %rcx: 積んであるゲストの戻り番地を捨てる */
#define JLAND_DEAD 0xf4 /* hlt: 特権命令の例外を a64_jit_priv が受ける */
#define JMAP_SKIP 7 /* 変換していない命令 (長さ 0。ページをまとめた時の、どこからも来ない所) */
#define JTRAP 0xec  /* in %dx, %al: 止まるだけの命令 (BRK、UDF) の代わりに置く 1 バイト。特権命令の例外を a64_jit_priv が受けて、インタプリタに渡す */
#define JM(len, form) ((len) << 3 | (form))
static const u16 jmap_t1[15] = {JM(4, 0), JM(8, 0), JM(3, 0), JM(16, 5), JM(7, 0), JM(0, 0), JM(5, 0), JM(12, 0), JM(11, 0), JM(9, 0), JM(13, 0), JM(6, 0), JM(10, 0), JM(16, 0), JM(15, 0)};
static const u16 jmap_t2[15] = {JM(1, 0), JM(14, 0), JM(18, 0), JM(20, 0), JM(49, 6), JM(17, 0), JM(22, 0), JM(45, 0), JM(8, 1), JM(23, 0), JM(19, 0), JM(4, 1), JM(50, 6), JM(25, 0), JM(24, 0)};
#undef JM
struct jmit { /* map を読む所、書く所。{map, 0} から始める */
	u8 *p;
	u32 hi; /* 次は、p のバイトの上の 4 ビット */
};
static inline u32 jmap_nib(struct jmit *it)
{
	const u32 v = it->hi ? (u32)*it->p++ >> 4 : *it->p & 15u;
	it->hi ^= 1;
	return v;
}
static inline u32 jmap_get(struct jmit *it, u32 *form)
{
	u32 n = jmap_nib(it), v;
	if (n < 15) {
		v = jmap_t1[n];
	} else if ((n = jmap_nib(it)) < 15) {
		v = jmap_t2[n];
	} else {
		v = jmap_nib(it);
		for (int s = 3; s < 19; s += 4)
			v |= jmap_nib(it) << s;
	}
	*form = v & 7;
	return v >> 3;
}
static inline void jmap_nibput(struct jmit *it, u32 n)
{
	if (it->hi)
		*it->p++ |= (u8)(n << 4);
	else
		*it->p = (u8)n;
	it->hi ^= 1;
}
/* 長さは 65535 まで。書いたバイトの数は、終わりの p - 頭 + hi */
static inline void jmap_put(struct jmit *it, u32 len, u32 form)
{
	const u32 v = len << 3 | form;
	for (u32 k = 0; k < 15; k++)
		if (jmap_t1[k] == v) {
			jmap_nibput(it, k);
			return;
		}
	jmap_nibput(it, 15);
	for (u32 k = 0; k < 15; k++)
		if (jmap_t2[k] == v) {
			jmap_nibput(it, k);
			return;
		}
	jmap_nibput(it, 15);
	jmap_nibput(it, form);
	for (int s = 0; s < 16; s += 4)
		jmap_nibput(it, len >> s & 15);
}

struct jblk;
/*
 * 直接の飛び先。site の rel32 は、つなぐ前は口を、つないだ後は相手のブロックを指す。口は、jmp / jcc なら自分の口 (stub)、
 * BL の call なら共通の口 (jit_linkcall。stub は 0): call は戻り番地を積むので、そこから site が分かる。BL の分の口 (1 ページに 約 100 個) が要らない。
 * ブロックの link の並びは、口のある分 (nstub 個。口の順) が前、call が後ろ (site の小さい順): 口は位置から、call は 2 分探しで引く
 */
struct jlink {
	u32 site, stub; /* ブロックの頭からの位置。stub が 0 なら call */
	u64 target;
	struct jblk *from, *to;
	struct jlink *in_next;
};
#define JBLK_MAX 0x8000 /* 1 ブロックのコードの大きさの上限 (帳簿の位置が 2 バイトに入る) */
#define JSTUB 5         /* つなぐ口 1 つの大きさ (call S_link だけ)。ブロックの終わりに、link の前の分 (nstub 個) の順に並ぶ */
extern u8 *jit_linkcall; /* 共通の部分: つないでいない BL の call の行き先 */
/* つなぐ所 site が call か (rel32 のすぐ前の命令のバイト)。jmp は e9、jcc は 0f 8x なので、取り違えない */
static inline int jlink_is_call(const u8 *host, u32 site)
{
	return host[site - 1] == 0xe8;
}
/*
 * ブロックの帳簿は、AOT のファイルにそのまま書ける詰めた形で持つ (AOT から入れたブロックは、ファイルのビューを指す):
 * - map: 命令ごとの長さと形 (上の jmap_get)
 * - ent: 入口の命令に 1 ビット ((n + 7) / 8 バイト)。入口のコードの位置は、いつもその命令の頭なので、map の長さを足して出す (jent_next)
 * - rel: 置く番地で直す所 (jrel_get)。1 バイト = 前の所からの差 << 1 | 種類 (1: ゲストのページの番地を含む 8 バイト、0: 共通の部分への差の 4 バイト)。
 *   差が 127 以上なら 0xfe | 種類 の後ろに位置を 2 バイト。つなぐ口の call の分は入れない (位置が決まっている: 口の頭 + 1)
 */
#ifndef JPROMO_MAX
#define JPROMO_MAX 6
struct jpromo {
	u16 lo, hi;          /* ブロック先頭からのコード位置 [lo, hi) */
	u8 n, pad[3];        /* 昇格本数 (1..JPROMO_MAX) */
	u8 orig[JPROMO_MAX]; /* 借りた常駐ゲスト番号 */
	u8 hot[JPROMO_MAX];  /* 昇格した非常駐ゲスト番号 */
};
_Static_assert(sizeof(struct jpromo) == 20, "jpromo");
#endif
struct jblk {
	u64 pc;
	u8 *host;
	u32 size;
	u16 n, nlink, nstub, nent, nmap, nrel, npromo; /* nstub: link のうち口のある分 (前に並ぶ)。nmap、nrel: バイトの数 */
	u8 dead, from_aot;
	u8 *map, *ent, *rel;
	struct jpromo *promo;
	struct jlink *link;
	struct jblk *page_next;
	struct jlink *in;
};
struct jeit { /* {0} から始める */
	struct jmit mp;
	u32 idx, off;
};
/* 次の入口: ブロックの頭から数えた命令の番号と、コードの位置。無ければ 0 */
static inline int jent_next(const struct jblk *b, struct jeit *it, u32 *idx, u32 *off)
{
	if (!it->mp.p)
		it->mp.p = b->map;
	while (it->idx < b->n) {
		u32 form, i = it->idx++, o = it->off;
		it->off += jmap_get(&it->mp, &form);
		if (b->ent[i >> 3] >> (i & 7) & 1) {
			*idx = i;
			*off = o;
			return 1;
		}
	}
	return 0;
}
static inline u8 *jrel_put(u8 *p, u32 off, u32 *prev, int pc)
{
	if (off >= *prev && off - *prev < 127) {
		*p++ = (u8)((off - *prev) << 1 | (u32)pc);
	} else {
		*p++ = (u8)(0xfe | pc);
		*p++ = (u8)off;
		*p++ = (u8)(off >> 8);
	}
	*prev = off;
	return p;
}
/* 次の所の位置を *off に入れ (前の位置から始める。最初は 0)、種類を返す */
static inline int jrel_get(const u8 **pp, u32 *off)
{
	const u8 *p = *pp;
	u32 v = *p++;
	if (v >> 1 == 127) {
		*off = p[0] | (u32)p[1] << 8;
		p += 2;
	} else {
		*off += v >> 1;
	}
	*pp = p;
	return (int)(v & 1);
}
/* 小さい数ほど短い並び (7 ビットずつ、続きがあれば上のビットを立てる) */
static inline u8 *uv_put(u8 *p, u32 v)
{
	for (; v >= 0x80; v >>= 7)
		*p++ = (u8)(v | 0x80);
	*p++ = (u8)v;
	return p;
}
static inline u32 uv_get(const u8 **pp)
{
	const u8 *p = *pp;
	u32 v = 0;
	for (int s = 0; s < 35; s += 7) {
		u32 c = *p++;
		v |= (c & 0x7f) << s;
		if (!(c & 0x80))
			break;
	}
	*pp = p;
	return v;
}
struct jent {
	u64 pc;
	u8 *host;
	struct jblk *b;
	struct jent *next;
};
struct jpage {
	u64 base;
	struct jblk *first;
	struct jpage *next;  /* 同じ桶 */
	struct jpage *all;   /* 全部の一覧 */
	u32 nblk;            /* 今あるブロックの数 */
	u32 fresh;           /* そのうち、AOT のファイルにまだ無いもの */
	u8 aot_tried;        /* 1: AOT を見た、2: 取っておかない */
	u8 hot;              /* 前もって入れたもの (a64_aot_preload) か、もう「使った」と数えたもの */
	u8 *bytes;           /* 変換した時のページの中身 (AOT に書く時に要る。使わなければ NULL) */
	u8 dsc;              /* 共有キャッシュの分のファイルから入れた (中身はハッシュでしか確かめていないので、a64.aot には書かない) */
	u64 khash;           /* bytes の代わりに中身のハッシュだけを覚えている時 (dsc のファイルから前もって入れたページ。a64_aot_same)。無ければ 0 */
};

extern SRWLOCK jit_lock;
extern u8 *jit_base, *jit_ptr, *jit_end, *jit_stubs_end, *jit_aux;
/* a64_jit_init が予約した 1 MB の補助領域 (busy_lo..hi の中。使う分だけコミット) */
#define JIT_AUX_SIZE (1u << 20)
#define JIT_AUX_SEG (0u << 10)      /* 64 KB: seg[SEG_MAX] */
#define JIT_AUX_TRP (64u << 10)     /* 256 KB: struct tr */
#define JIT_AUX_NOTE (320u << 10)   /* 64 KB: note[4096] */
#define JIT_AUX_SAVED_JC (384u << 10) /* 64 KB: saved_dsc_jc[A64_JC_N] */
#define JIT_AUX_IMG (448u << 10)    /* 128 KB: img[IMG_N] */
#define JIT_AUX_IMG_ORD (576u << 10) /* 64 KB: img_ord[IMG_N] */
extern struct jpage *jit_pages;
extern int jit_feat; /* 使う CPU の機能 (AOT の鍵) */
extern u64 jit_bbase; /* 基点 (jit.h の a64_jit_bbase)。0: 決めていない */
extern int jit_bemit;
extern u64 jit_bspan; /* 開いた共有キャッシュの分のファイルの範囲 (基点から)。jit.c */
extern int jit_dmap;  /* 1: direct map のファイルを作っている最中 (aot.c の a64_dmap_create) */

/* direct map の island: pool_data (320 B) + 共通の部分への jmp [rbp + JO(stubs[k])] (各 8 B)。約 512 MB ごとに配置する */
enum {
	JS_INTERP, JS_INTERPF, JS_STOP, JS_STOPK, JS_SVC,
	JS_MISS, JS_RETMISS, JS_RETMISS30, JS_LINK, JS_LINKCALL, JS_CALLMISS,
	JS_N
};
#define JIT_ISLAND_POOL 320u
#define JIT_ISLAND_STUB(id) (JIT_ISLAND_POOL + 8u * (u32)(id))
#define JIT_ISLAND_SIZE 448u /* (320 + 11 * 8) を 64 B に揃えた大きさ */
void jit_island_emit(u8 *out);
int jit_stub_id(const u8 *target);

/* フォルト・例外・見本取りの逆引き結果 (jit_base の jblk と direct map の dmblk を同じ形で扱う) */
struct jloc {
	u64 pc;
	const u8 *host;
	u32 size, n;
	const u8 *map;
	const u8 *ent; /* 入口のビット (direct map だけ。jit_base の側は NULL) */
	const struct jpromo *promo;
	u16 npromo;
	int dmap;
};
/* direct map (aot.c) の実行時フック */
u8 *a64_dmap_find(u64 pc);
int a64_dmap_loc(const u8 *rip, struct jloc *out);
int a64_dmap_inval(u64 lo, u64 hi);
int a64_dmap_patch(u64 lo, u64 hi);
int a64_dmap_active(void);
int a64_dmap_has(u64 pc); /* pc のページが、使っている direct map のファイルにある */

void *jit_meta(size_t n); /* 帳簿の置き場。無ければ NULL。返さない */
struct jpage *jit_page(u64 base, int make);
/* コードの置き場に n バイトを確かめる (コミットする)。足りなければ 0 */
int jit_room(size_t n);
/* コード、帳簿、ブロックの数が、今の区画に入るようにする (jit.c の「区画」。替えることがあるので、置き始める前に呼ぶ)。無理なら 0 */
int jit_space(size_t code, size_t meta, size_t n);
u64 a64_page_hash(const u8 *page); /* jpage.khash の値 (aot.c) */
/* 出来上がったブロックを表に入れ、つなげるものをつなぐ */
void jit_publish(struct jblk *b);
/* n 個のブロックの、まだつながっていない飛び先をつなぐ */
void jit_relink(struct jblk *b, u32 n);
/* ブロックを 1 つ作って表に入れる。page は pc のページの中身。jit_lock の中で */
struct jblk *jit_translate(u64 pc, const u32 *page);
int jit_has(u64 pc); /* pc が入口としてあるか */
/* フラグの使い方: 1 読む、2 全部書く (jit.c) */
int jit_fl_class(u32 i);
/* 変換したコードの約束の版 (AOT のファイルの鍵。jit.c の JIT_ABI) */
u64 jit_stamp(void);
/* jc の MEM_DECOMMIT 中の 60 KB を再コミットする (jit.c) */
void a64_jc_ensure(struct a64_jthr *j);
/* つなぐ前の形のコードに戻して写す (AOT に書く時) */
void jit_pristine(const struct jblk *b, u8 *out);

/* AOT: ページの中身が同じものがあれば、その変換を全部入れる。入れたブロックの数。jit_lock の中で呼ぶ */
int a64_aot_load(struct jpage *pg, const u8 *bytes);
int a64_aot_on(void);
/* khash だけを覚えているページの今の中身が、同じか */
int a64_aot_same(struct jpage *pg, const u8 *page);
/* 1 の間は、コードを探す前に a64_dsc_probe (錠の外で。ゲストのメモリを読む): 共有キャッシュの分のファイルを、まだ開いていない */
extern volatile long a64_dsc_state;
extern const char *a64_dsc_why; /* 共有キャッシュの分のファイルを開いた結果 (a64_jit_print が出す)。置き場が無ければ NULL */
void a64_dsc_probe(u64 pc);
/*
 * 前もって入れた変換 (aot.c の a64_aot_preload)。1: 入れたが、このプロセスの共有キャッシュが同じものかをまだ見ていない、2: 見た。
 * 1 の間に [a64_hot_lo, a64_hot_hi) のコードを探す時は、先に a64_hot_check (錠の外で。ゲストのメモリを読む)
 */
extern volatile long a64_hot_state;
extern u64 a64_hot_lo, a64_hot_hi;
void a64_hot_check(void);
