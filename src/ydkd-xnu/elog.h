/* SPDX-License-Identifier: MIT */
/*
 * 標準エラー (play.log) への書き出し: 1 回の呼び出しを 1 回の WriteFile で書く。
 *
 * mingw の fprintf (__USE_MINGW_ANSI_STDIO) は、バッファの無い stderr に 1 文字ずつ書く (1 文字ごとに WriteFile)。
 * 混んだ USB の HDD の上の記録のファイルでは 1 行に数分かかり、呼んだスレッド (CPU 役、見張り) が止まった
 * (internal/todo/handoff-2026-12-02c.md)。書式は大きさを測ってから作り、長い行も切らない (perf の行は 1 KB を超える)
 */
#ifndef YDKD_XNU_ELOG_H
#define YDKD_XNU_ELOG_H

#include <stdarg.h>

void eprintf(const char *fmt, ...) __attribute__((format(gnu_printf, 1, 2)));
void veprintf(const char *fmt, va_list ap) __attribute__((format(gnu_printf, 1, 0)));

#endif
