/* SPDX-License-Identifier: MIT */
#ifndef YDKD_XNU_GSTRAMP_H
#define YDKD_XNU_GSTRAMP_H

#include <stddef.h>
#include <stdint.h>

/*
 * %gs を使う命令の書き換え方。macOS のユーザーランドは %gs でスレッドの TSD を読み書きするが、Windows では %gs は TEB を
 * 指したまま変えられない。命令を jmp rel32 にし、トランポリンで TEB の TlsSlots[63] (%gs:YDK_TSD_TEB_OFF) から
 * TSD の基点を読んで、元の命令の operand をそこからの番地にして実行する (internal/design/x1-plan.md の「2: %gs の
 * トランポリン」)。
 */
#define YDK_TSD_TEB_OFF 0x1678 /* TEB の TlsSlots[63] (ydkproc が起動の直後に TlsAlloc で予約する) */

#define GS_UNSUPPORTED 0 /* 書き換えない (メモリの operand が無い、分からない形) */
#define GS_COMPACT 1     /* 読むだけの mov: mov %gs:OFF,Rd; mov disp(Rd[,Ri,s]),Rd */
#define GS_GENERIC 2     /* lea -128(%rsp),%rsp; push S; mov %gs:OFF,S; 命令'; pop S; lea 128(%rsp),%rsp */
#define GS_INT3 3        /* 0x65 を int3 にして、カーネルが真似る (5 バイトより短いものなど) */

#define GS_TRAMP_MAX 59 /* トランポリンの本体の最大の長さ (戻りの jmp rel32 の 5 バイトを足して 64 以下) */

/* 接頭辞のバイトか (0x66 0x67 0xf0 0xf2 0xf3 と区切りの接頭辞) */
int gs_is_prefix(uint8_t b);
/*
 * p[0..len) (1 つの命令) をどう書き換えるか。GS_COMPACT / GS_GENERIC なら、トランポリンの本体 (元の命令の働きをする
 * 部分。サイトへ戻る jmp は含めない) を t に、長さを *tlen に書く
 */
int gs_plan(const uint8_t *p, int len, uint8_t *t, int *tlen);
/*
 * gs_plan と同じ本体を、5 バイトより短い命令にも作る (hostfs の YDK_GS_MOVE: 隣の命令ごとトランポリンへ移して jmp rel32 の
 * 場所を作る時)。GS_COMPACT / GS_GENERIC、作れなければ GS_UNSUPPORTED
 */
int gs_plan_short(const uint8_t *p, int len, uint8_t *t, int *tlen);
/* int3 で真似られる形か */
int gs_int3_ok(const uint8_t *p, int len);
/*
 * TSD を読み書きする形か (絶対番地で変位が下の範囲、または base [+ 添字] で変位なし)。hostfs はこの形でないものを
 * 書き換えない。範囲は、キャッシュで実際に届く変位 (-0x30〜0x738) に余裕を持たせて選んだ値。libpthread の TSD の
 * 欄の数 (768 欄 = 0x1800 バイトと覚えている) と struct _pthread の tsd[] より前の欄の大きさは、ソースで確かめていない。
 * 範囲の外で落ちるのは変位が数百万以上の屑 3 個だけなので、多少違っても結果は変わらない
 */
#define GS_TSD_DISP_MIN (-0x100)
#define GS_TSD_DISP_MAX 0x1800
int gs_tsd_shaped(const uint8_t *p, int len);
/* p[o] から強い並び (65 [REX] op ModRM SIB=25 disp32 [imm]: 絶対番地) があれば長さ。無ければ 0 */
int gs_strong(const uint8_t *p, size_t n, size_t o);

/*
 * sidt (0F 01 /1、メモリの operand、接頭辞なし) のトランポリン。libdispatch / libmalloc は sidt の大きさの下 12 ビットを
 * CPU の番号に使う (本物の XNU は 0x1000 + CPU の番号。osfmk/i386/mp_desc.c)。operand に、カーネルの int3 の真似
 * (src/xnu-arch/user_ydk.c の ydk_sidt_int3_emulate) と同じ形の 10 バイト (大きさ 2 バイト、番地 8 バイト) を即値の
 * mov で書く。レジスターもフラグもスタックも使わない。CPU の番号はいつも 0 (internal/design/x1-plan.md の「sidt の
 * トランポリン」)
 */
#define SIDT_LIMIT 0x1000
#define SIDT_BASE 0xffffff8000100000ULL
#define SIDT_TRAMP_MAX 32 /* sidt_plan が書く長さの最大 */
/* p[0..len) が sidt なら、operand に 10 バイトを書く命令列を t に書き、長さを返す。rip 相対などは -1 */
int sidt_plan(const uint8_t *p, int len, uint8_t *t);
/* operand がスタックの上 (base が rbp か rsp、添字なし) か。hostfs はこの形だけをトランポリンにする */
int sidt_stack_shaped(const uint8_t *p, int len);

#endif
