/*
 * SPDX-License-Identifier: MIT
 *
 * 端末エミュレーター (xterm の、よく使われる部分)。画面にも OS にも頼らない C だけの部品で、ホストでも試せる (term_test.c)
 */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* 色: 0 = 既定、TERM_PAL | 番号 (0-255)、TERM_RGB | 0xRRGGBB */
#define TERM_PAL 0x01000000u
#define TERM_RGB 0x02000000u

enum { TERM_BOLD = 1, TERM_DIM = 2, TERM_ITALIC = 4, TERM_UNDER = 8, TERM_INVERSE = 16, TERM_HIDDEN = 32, TERM_STRIKE = 64 };

struct term_cell {
	uint32_t ch;   /* 0 = 空き */
	uint32_t comb; /* 重ねる文字 (濁点など) を 1 つまで */
	uint32_t fg, bg;
	uint8_t attr;
	uint8_t width; /* 1、2 (全角の左半分)、0 (全角の右半分) */
};

struct term;

/* reply: 端末からの返事 (カーソルの位置など) を、プログラムの側へ送る */
struct term *term_new(int rows, int cols, void (*reply)(void *ctx, const char *b, size_t n), void *ctx);
void term_free(struct term *t);
void term_resize(struct term *t, int rows, int cols);
void term_feed(struct term *t, const void *b, size_t n);

int term_rows(const struct term *t);
int term_cols(const struct term *t);
int term_history(const struct term *t); /* 上に流れた行の数 */
/* row: 0 から rows-1 が画面。負の数は上に流れた行 (-1 がいちばん新しい)。*n は幅 (足りない分は空き) */
const struct term_cell *term_line(const struct term *t, int row, int *n);
bool term_cursor(const struct term *t, int *row, int *col); /* 見えているか */
bool term_app_cursor(const struct term *t);                 /* 矢印キーを ESC O x で送るか */
bool term_paste_mode(const struct term *t);                 /* 貼り付けを ESC[200~ で囲むか */
bool term_take_dirty(struct term *t, int row);              /* 変わった行か (聞くと消える) */
uint32_t term_rgb(uint32_t color, uint32_t dflt);           /* 0xRRGGBB にする */
