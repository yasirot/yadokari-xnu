/*
 * SPDX-License-Identifier: MIT
 *
 * yadokari-xnu: 低い番地の置き場で受ける %gs の命令 (環境変数 YDK_GS_ABS=1。既定は切る。todo の safarislow)。
 *
 * 共有キャッシュの外の大きな dylib (Safari の更新の Cryptex の JavaScriptCore など) では、%gs の命令のトランポリンの
 * 置き場 (__TEXT の中の 0 の隙間) が足りず、ほとんどを int3 にしていた (JavaScriptCore は 36,866 か所)。デバッガーの口では
 * int3 は通るたびに ydkd-xnu との往復で、Safari でページを開くと起動 1 回で 165 万回になった。
 *
 * 置き場が足りない 7 バイト以上の命令は、`jmp *[abs32]` (FF 24 25 imm32) にする。imm32 はサイトごとの欄
 * (GSABS_TPTR + 8 * id) で、どのプロセスでも同じ低い番地 (2 GB より下。ゲストでは __PAGEZERO) にある。物理ページは
 * 番地の違うプロセスで共有するので、書き換えたバイトはどのプロセスでも同じでなければならない。
 *
 * - 欄 (GSABS_TPTR) とトランポリン (GSABS_TRAMP) はどのプロセスでも同じ中身。ydkd-xnu が区画 (ページファイル裏) に
 *   持ち、各 ydkproc の同じ番地に読むだけと実行で写す。トランポリンは gs_plan の本体と `jmp *[GSABS_RCELL + 8 * id]`
 * - 戻りの欄 (GSABS_RCELL) だけがプロセスごと (サイトの番地 + 命令の長さ)。そのページがプロセスに実行できる形で
 *   写される前に ydkd-xnu が書く (uproc_map と uproc_protect)。書き漏れは番地 0 か置いていないページへの jmp で
 *   SIGSEGV になる (黙って違う所へ飛ばない)
 * - push と call は使わない (red zone)
 * - トランポリンと命令の長さは rtpatch のフォルダの gsabs.bin に残す (表がサイトの id を持つので)。表の頭に
 *   gsabs.bin の世代を書き、違えば読まない (取り込み直す)
 */
#ifndef YDK_GSABS_H
#define YDK_GSABS_H

#include <stdint.h>

#define GSABS_MAX (1u << 20)                         /* サイトの数の上限 */
#define GSABS_SLOT 80                                /* トランポリン 1 つの大きさ (gs_plan の本体 59 + jmp *[abs32] 7) */
#define GSABS_TPTR 0x50000000ull                     /* 欄: 8 バイト × GSABS_MAX。中身は GSABS_TRAMP + GSABS_SLOT * id */
#define GSABS_TRAMP (GSABS_TPTR + 8ull * GSABS_MAX)  /* トランポリン: GSABS_SLOT × GSABS_MAX */
#define GSABS_MAP_SIZE (8ull * GSABS_MAX + (uint64_t)GSABS_SLOT * GSABS_MAX)
#define GSABS_RCELL 0x56000000ull                    /* 戻りの欄: 8 バイト × GSABS_MAX (プロセスごと) */
#define GSABS_RCELL_SIZE (8ull * GSABS_MAX)

/* hostfs.c */
int hostfs_gsabs_on(void);
void *hostfs_gsabs_section(void);
/* 物理ページ pa の、低い番地の置き場で受けるサイト (ページの中の位置、id、命令の長さ)。数を返す (max まで) */
int hostfs_gsabs_sites(uint64_t pa, uint16_t *off, uint32_t *id, uint8_t *len, int max);

#endif
