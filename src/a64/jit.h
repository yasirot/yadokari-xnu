/*
 * SPDX-License-Identifier: MIT
 *
 * arm64 のコードを x86_64 に変換して走らせる (JIT) と、変換したものをファイルに取っておく (AOT)。internal/design/arm64.md の段 5。
 * 動作の基準はインタプリタ (a64.h)。変換しない命令は、1 つずつインタプリタに渡す。
 */
#pragma once
#include "a64.h"

#define A64_JC_N 4096 /* 間接分岐の表の大きさ (スレッドごと。2 の冪) */

/* 変換したコードで走るスレッドの状態。rbp がいつもここを指す */
struct a64_jthr {
	struct a64_cpu cpu; /* 先頭。変換したコードの外では、いつもこれが正しい状態 */
	uint32_t jf;        /* 変換したコードの中の NZCV: lahf の AH << 8 | seto の AL。CF は C の逆 (x86 の引き算の形) */
	uint32_t status;    /* 変換したコードを抜ける訳 (enum a64_stop) */
	int in_jit;         /* 1: 変換したコードか、そこから呼んだ関数の中 */
	uint32_t mxcsr, host_mxcsr, pad;
	const volatile int32_t *stop; /* 0 でなければ、切れ目で A64_LIMIT を返す */
	uint64_t host_rsp, ras_base, ras_lim;
	uint64_t save[2];
	struct a64_jthr *next; /* 全部のスレッドの一覧 */
	int listed;
	uint8_t page[4096 + 64]; /* 変換する前に、ゲストのページをここに写す (錠を持ってゲストのメモリを触らない) */
	struct {
		uint64_t pc, host;
	} jc[A64_JC_N];
};

/* 変換したコードの置き場を取る。hint は置きたい番地 (0 なら任せる)。取れなければ 0 (インタプリタだけで動く) */
int a64_jit_init(uint64_t hint, size_t size);
/* スレッドの始まり。j は 0 で埋まっていること (cpu だけは先に書いてよい) */
void a64_jit_thread(struct a64_jthr *j, const volatile int32_t *stop);
/* 止まるまで走る。a64_run と同じ約束 (A64_LIMIT は止める頼みか、ときどきの切れ目) */
enum a64_stop a64_jit_run(struct a64_jthr *j);
/*
 * 例外の CONTEXT から j->cpu をそろえる (フォルトを起こした命令の前の状態)。変換したコードの外の例外でもよい。CONTEXT は変えないので、
 * 同じ所から続けられる。1: 変換したコードの中だった
 */
int a64_jit_fault(struct a64_jthr *j, const void *context);
/* #GP の時に、a64_jit_fault の前に呼ぶ: 上の 8 ビットに印の付いた番地なら、その命令を済ませる所へ CONTEXT を向けて 1 を返す */
int a64_jit_tbi(struct a64_jthr *j, void *context);
/* 変換したコードを途中で捨てた後 (シグナル) に、a64_jit_run の前に呼ぶ */
void a64_jit_abandon(struct a64_jthr *j);
/* [va, va + len) のコードが変わった */
void a64_jit_inval(uint64_t va, uint64_t len);
/* 置き場の頭 (調べる時に使う) */
uint64_t a64_jit_base(void);
/* 全部捨てる (試験用。ほかのスレッドが走っていないこと) */
void a64_jit_reset(void);

/*
 * 使い回し: 今あるもの (前もって入れた変換だけのはず) を、戻る所として覚える
 */
void a64_jit_mark(void);
/*
 * 戻る所より後に足したものを全部消す (ほかのスレッドが走っていないこと)。スレッドの一覧も空にする。keep が 0 か、戻る所より前のものが変わって
 * いたら、変換を 1 つも残さない。1: 前のものを残した、0: 全部捨てた、-1: 消せない
 */
int a64_jit_rewind(int keep);

/* --- AOT (aot.c) --- */
/* 置き場のファイルを開く (無ければ作る)。ページの中身が同じなら、どのプロセスの、どの番地でも使い回す。1: 使える */
int a64_aot_open(const char *path, uint64_t limit);
/* 新しく変換したものを、max バイトほどまで書き足す (ほかが書いていれば何もしない)。書いたページの数 */
int a64_aot_save(uint64_t max);
/*
 * よく使う共有キャッシュのページの変換を、ゲストのスレッドが来る前に入れておく (作り置きの ydkproc で)。どのページがよく使われるかは、終わるプロセスが
 * 同じファイルに数えておく (a64_aot_count)。入れたページの数
 */
int a64_aot_preload(void);
void a64_aot_warm(void); /* 新しく作った ydkproc で: 先に入れるか、数える係にする */
/*
 * 次のゲストのプロセスに渡せる形に戻す: 前のプロセスの変換を全部消し、一覧に増えたページを足し、戻る所を覚え直す。0: 渡せない (捨てる)
 */
int a64_aot_recycle(void);
/* このプロセスの共有キャッシュの場所 (dyld の聞いた番地)。数えるのに使う */
void a64_aot_region(uint64_t va);
void a64_aot_count(void);

/* 数えたもの。wall は rdtsc の数 */
struct a64_jstat {
	uint64_t blocks, insns, code, trans_tsc, resolves, links, steps, invals, full, tbi;
	uint64_t aot_pages, aot_blocks, aot_miss, aot_saved, aot_tsc, hot_pages;
};
extern struct a64_jstat a64_jstat;
/* 1 なら、インタプリタに渡した命令を種類ごとに数える (a64_jit_print で出す) */
extern int a64_jit_count;
void a64_jit_print(void *file);
/*
 * 不具合の場所を絞る時: ページの中の位置を混ぜた番号 (0〜65535) がこの範囲の外の命令は、分岐のほかは全部インタプリタに渡す
 * (環境変数 YDK_A64_BISECT=<から>-<まで>、a64run.c)
 */
extern uint32_t a64_jit_lo, a64_jit_hi;
