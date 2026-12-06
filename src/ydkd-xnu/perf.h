/* SPDX-License-Identifier: MIT */
/*
 * 調べるため: 環境変数 YDK_PERF=1 で、ホストの取り決め、デバッガーの口のトラップ、CPU の待ち、ydkproc を作る時間などを
 * 数え、終わるとき (見張りを含む) に標準エラーに出す。1 回の数えは rdtsc 2 回と足し算だけ
 */
#ifndef YDKD_XNU_PERF_H
#define YDKD_XNU_PERF_H

#include <stddef.h>
#include <stdint.h>

extern int ydk_perf;
/* rdtsc の 1 µs あたりの数 (uproc.c が測る) */
double perf_tsc_per_us(void);
void uproc_perf_dump(void);
/* 10 秒ごとの 1 行のうち ydkproc の分 (トラップの種類ごとの数、速い syscall、ydkproc の CPU 時間) */
void uproc_perf_snap(char *buf, size_t len);
/* 区切りの印 (入力の項目 M): 時刻、perf-snap (YDK_PERF の時)、Reims の数と前の印からの pacing の行 (main.c) */
void perf_mark(const char *label);
void hostfs_perf_dump(double tsc_per_us);
void physmem_perf_dump(double tsc_per_us);

#endif
