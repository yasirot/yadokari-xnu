/*
 * SPDX-License-Identifier: MIT
 *
 * arm64 の kext を先に訳しておく (AOT) 時の土台 (tools/a64kaot.py が作る C が取り込む。internal/design/arm64.md の「arm64 だけの kext」)。
 * 訳し方は新しく書かない: インタプリタ (src/a64/interp.c) の関数に命令の語を定数で渡し、全部インラインにしてコンパイラに畳ませる。
 * だから意味はインタプリタと同じになる。訳したものは外枠の __TEXT,__a64k_aot に、どこに置かれても動く塊として入る (カーネルの記号は
 * 参照しない。要る関数は a64k_ydk.c が struct a64k_aot_ops で渡す)。訳せない命令では pc をそこに置いて戻り、インタプリタが解く
 */
#pragma once
#define A64_KERNEL 1
#include <stdint.h>
#include "../a64/a64.h"

struct a64k_aot_ops {
	enum a64_stop (*simd)(struct a64_cpu *c, uint32_t i);
	void (*bad_addr)(uint64_t va);
};
extern __attribute__((visibility("hidden"))) const struct a64k_aot_ops *a64k_aot_o;
#define a64_simd(c, i) (a64k_aot_o->simd((c), (i)))
#define a64k_bad_addr aot_bad_addr
/* interp.c の外へ見せる関数は、ファイルごとに中だけのものにする */
#define a64_init aot_a64_init
#define a64_cond aot_a64_cond
#define a64_bitmask aot_a64_bitmask
#define a64_step aot_a64_step
#define a64_run aot_a64_run
#pragma clang attribute push(__attribute__((always_inline)), apply_to = function)
static void aot_bad_addr(uint64_t va)
{
	a64k_aot_o->bad_addr(va);
}
static int aot_a64_cond(const struct a64_cpu *cpu, unsigned cond);
static int aot_a64_bitmask(unsigned n, unsigned imms, unsigned immr, int logical, uint64_t *wmask, uint64_t *tmask);
static void aot_a64_init(struct a64_cpu *cpu);
static enum a64_stop aot_a64_step(struct a64_cpu *cpu);
static enum a64_stop aot_a64_run(struct a64_cpu *cpu, uint64_t max);
#define A64K_AOT_INTERP 1
#include "../a64/interp.c"
#pragma clang attribute pop

/* 訳した関数 1 つ。e は入口の番号。c->pc に次の番地を入れて戻る */
#define FN(n) __attribute__((visibility("hidden"), noinline)) void n(struct a64_cpu *c, uint64_t img, uint32_t e)
#define AT(o) (img + (o))
/* ふつうの命令。止まるもの (知らない命令など) は、その番地のまま戻してインタプリタに任せる */
#define S(o, g, i) do { c->pc = AT(o); if (__builtin_expect(g(c, i) != A64_OK, 0)) return; } while (0)
/* 分岐: next を branch() に決めさせる */
#define B(o, i) u64 next = AT((o) + 4); c->pc = AT(o); if (__builtin_expect(branch(c, i, &next) != A64_OK, 0)) return
#define LEAVE(v) do { c->pc = (v); return; } while (0)