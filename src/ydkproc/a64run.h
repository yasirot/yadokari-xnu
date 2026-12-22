/* SPDX-License-Identifier: MIT */
#pragma once
#include <stdint.h>
struct ydk_uslot;
struct ydk_uregs;

/* インタプリタのスタックは、ホストのスタックの上端からこれだけ下 (その間は host_wait が使う) */
#define YDK_A64_STACK_GAP (96 * 1024)
/*
 * 上の分と、変換したコード (BL の戻り番地に 32 KB。64 KB の境目のすぐ下に置くので、スタックの上端から 128〜160 KB の所になる) と
 * インタプリタが使う分。スレッドのスタックは 256 KB
 */
#define YDK_A64_STACK_TOUCH (200 * 1024)

/* main.c */
struct ydk_uslot *ydk_slot(int idx);
uint64_t ydk_hstack(int idx);
void ydk_slot_post(int idx); /* 枠のトラップを XNU に渡す */
void ydk_slot_wait(int idx); /* 答え (US_USER) を待つ */
int ydk_a64_try_ulock(int idx, const struct ydk_uregs *q, struct ydk_uregs *out); /* YDK_A64_ULOCK=1: プロセス内 ulock */

/* a64run.c */
void ydk_a64_fill(int idx, struct ydk_uregs *r, const void *context);
/* main.c の VEH から: 印の付いた番地 (TBI) の #GP なら、続けられる形に CONTEXT を直して 1 */
int ydk_a64_tbi(int idx, void *context);
void ydk_a64_gp_report(int idx, const void *context);
/* 同じく、特権命令の例外か #GP: 変換したコードが特権命令で知らせた所 (jit.h の a64_jit_priv。戻り番地の積みすぎ、捨てたコードへの戻り) なら、続けられる形に直して 1 */
int ydk_a64_priv(int idx, void *context);
/* src/a64/aot.c: 共有の変換のファイルの、まだ写していない区画に触れたのなら、写して 1 */
int a64_view_fault(uint64_t addr);
void a64_view_lazy(int on); /* 1: 共有の変換のファイルを、触った 2 MB の区画だけ写す */
int ydk_a64_resume(int idx);
/* インタプリタのスタックへ移って走る。first: 枠のレジスタから新しいスレッドを始める。0: 受けたシグナルから。戻らない */
void __attribute__((noreturn)) ydk_a64_enter(int idx, uint64_t hstack, int first);
/* 状態の置き場と JIT の用意だけをする (作り置きの間に。ydk_a64_enter も呼ぶ) */
void ydk_a64_warm(int idx);
/* 使い回し: 前のゲストのプロセスのものを消す。1: 次に渡せる (main.c の ydk_a64_recycle から) */
int ydk_a64_clean(int idx);
/* main.c: 片付けを頼まれていれば、片付けて次のゲストを待つ (戻らない)。頼まれていなければ、すぐ戻る */
void ydk_a64_recycle(int idx);