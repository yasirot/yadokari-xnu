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

struct jblk;
/* 直接の飛び先。site の rel32 は、つなぐ前は stub を、つないだ後は相手のブロックを指す */
struct jlink {
	u32 site, stub; /* ブロックの頭からの位置 */
	u64 target;
	struct jblk *from, *to;
	struct jlink *in_next;
};
/* ゲストの pc とブロックの中の位置の組 (入口、BL から戻る所) */
struct jpos {
	u32 off, idx; /* idx: ブロックの頭から数えた命令の番号 */
};
struct jblk {
	u64 pc;
	u8 *host;
	u32 size;
	u16 n, nlink, nent, nland, nrel;
	u8 dead, from_aot;
	u16 *map; /* 命令ごと: 長さ << 4 | メモリを触る時の EFLAGS の形 */
	struct jlink *link;
	struct jpos *ent, *land;
	u32 *rel;
	struct jblk *page_next;
	struct jlink *in;
};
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
};

extern SRWLOCK jit_lock;
extern u8 *jit_base, *jit_ptr, *jit_end, *jit_stubs_end;
extern struct jpage *jit_pages;
extern int jit_feat; /* 使う CPU の機能 (AOT の鍵) */

void *jit_meta(size_t n); /* 帳簿の置き場。無ければ NULL。返さない */
struct jpage *jit_page(u64 base, int make);
/* コードの置き場に n バイトを確かめる (コミットする)。足りなければ 0 */
int jit_room(size_t n);
/* 出来上がったブロックを表に入れ、つなげるものをつなぐ */
void jit_publish(struct jblk *b);
/* n 個のブロックの、まだつながっていない飛び先をつなぐ */
void jit_relink(struct jblk *b, u32 n);
/* ブロックを 1 つ作って表に入れる。page は pc のページの中身。jit_lock の中で */
struct jblk *jit_translate(u64 pc, const u32 *page);
int jit_has(u64 pc); /* pc が入口としてあるか */
/* 変換器を作り直すたびに変わる値 (AOT のファイルの鍵) */
u64 jit_stamp(void);
/* つなぐ前の形のコードに戻して写す (AOT に書く時) */
void jit_pristine(const struct jblk *b, u8 *out);

/* AOT: ページの中身が同じものがあれば、その変換を全部入れる。入れたブロックの数。jit_lock の中で呼ぶ */
int a64_aot_load(struct jpage *pg, const u8 *bytes);
int a64_aot_on(void);
/*
 * 前もって入れた変換 (aot.c の a64_aot_preload)。1: 入れたが、このプロセスの共有キャッシュが同じものかをまだ見ていない、2: 見た。
 * 1 の間に [a64_hot_lo, a64_hot_hi) のコードを探す時は、先に a64_hot_check (錠の外で。ゲストのメモリを読む)
 */
extern volatile long a64_hot_state;
extern u64 a64_hot_lo, a64_hot_hi;
void a64_hot_check(void);
