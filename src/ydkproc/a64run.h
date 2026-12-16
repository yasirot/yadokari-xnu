/* SPDX-License-Identifier: MIT */
#pragma once
#include <stdint.h>
struct ydk_uslot;
struct ydk_uregs;

/* インタプリタのスタックは、ホストのスタックの上端からこれだけ下 (その間は host_wait が使う) */
#define YDK_A64_STACK_GAP (96 * 1024)
/* 上の分と、変換したコード (BL の戻り番地に 32 KB) とインタプリタが使う分。スレッドのスタックは 256 KB */
#define YDK_A64_STACK_TOUCH (200 * 1024)

/* main.c */
struct ydk_uslot *ydk_slot(int idx);
uint64_t ydk_hstack(int idx);
void ydk_slot_post(int idx); /* 枠のトラップを XNU に渡す */
void ydk_slot_wait(int idx); /* 答え (US_USER) を待つ */

/* a64run.c */
void ydk_a64_fill(int idx, struct ydk_uregs *r, const void *context);
/* main.c の VEH から: 印の付いた番地 (TBI) の #GP なら、続けられる形に CONTEXT を直して 1 */
int ydk_a64_tbi(int idx, void *context);
int ydk_a64_resume(int idx);
/* インタプリタのスタックへ移って走る。first: 枠のレジスタから新しいスレッドを始める。0: 受けたシグナルから。戻らない */
void __attribute__((noreturn)) ydk_a64_enter(int idx, uint64_t hstack, int first);