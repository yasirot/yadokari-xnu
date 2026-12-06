/*
 * SPDX-License-Identifier: MIT
 *
 * 画面 (ydkd-xnu の --fb=幅x高さ。hostfb.c)。ゲストの物理メモリの framebuffer を Windows のウィンドウに写す
 */
#ifndef YDKD_HOSTFB_H
#define YDKD_HOSTFB_H

#include <stddef.h>
#include <stdint.h>

int hostfb_parse(const char *spec, char *err, size_t errlen);
int hostfb_enabled(void);
/* framebuffer の大きさ (4KB の倍数) */
uint64_t hostfb_size(void);
/* 物理メモリに取る画面の領域 (VRAM の役。2 のべき乗、16MB 以上。画面はその先頭) */
uint64_t hostfb_region_size(void);
void hostfb_set_pa(uint64_t pa);
void hostfb_info(uint64_t *pa, uint32_t *w, uint32_t *h, uint32_t *rowbytes);
/* ウィンドウを出す (別のスレッド) */
void hostfb_start(void);

/* GPU の画面の写し (fb の幅 x 高さの BGRA) を描く。NULL で起動の画面に戻す (hostgpu.c) */
void hostfb_set_source(const uint8_t *pixels);
/* 大きさ付き (ゲストがモードを替えた時。w x h の BGRA) */
void hostfb_set_source_sized(const uint8_t *pixels, uint32_t w, uint32_t h);
/* 窓を隠す (YDK_GPU_WINDOW=1 で、画面を Reims の窓が出す時) */
void hostfb_hide(void);

/*
 * 環境変数 YDK_HOST_CURSOR=1: ゲストのカーソルの形 (GPU の cursor の callback。RGBA、straight alpha) から Windows の
 * カーソルを作り、窓の上では Windows がホストのマウスの位置に出す (入力は絶対の位置なので、ゲストのカーソルと同じ所。
 * ゲストを回る遅れが無い)。hostgpu.c は画にカーソルを重ねない
 */
int hostfb_host_cursor(void);
void hostfb_cursor_glyph(const uint8_t *rgba, uint32_t w, uint32_t h, uint32_t hot_x, uint32_t hot_y);
void hostfb_cursor_show(int show);

/* 画面を BMP に書く (YDK_FB_DUMP=ファイル) */
void hostfb_dump(void);

#endif
