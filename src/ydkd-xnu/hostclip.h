/* SPDX-License-Identifier: MIT */
/* ydkd-xnu: クリップボード (--clipboard。host ops 版 33 の clip_call。hostclip.c) */
#ifndef YDKD_HOSTCLIP_H
#define YDKD_HOSTCLIP_H
#include <windows.h>
#include <stdint.h>
#include <stddef.h>

void hostclip_enable(void);  /* --clipboard */
int hostclip_enabled(void);
void hostclip_start(void);   /* 見張りのスレッドを起こす (有効な時だけ) */
/*
 * host_dispatch から (host のスタックで)。op 0 は get、1 は set (今の番号か、誤りなら負)。op 2 は外から起こすコマンドを 1 つ取る
 * (YDK_GUEST_RUN=1 の時だけ。取った番号 (1 から)、無ければ 0 で buf は空、口が閉じていれば負。buf は HOSTRUN_MAX + 1 バイト以上)
 */
int64_t hostclip_call(uint32_t op, char *buf, uint64_t len, uint64_t *need);
#define HOSTRUN_MAX 1024
/* 入力のファイルの項目 R<コマンド> から: ゲストの ydkclip に /bin/sh -c で起こさせるコマンドを溜める (YDK_GUEST_RUN=1 の時だけ) */
void hostclip_run_push(const char *cmd);
/* Win32 IME からの日本語文字列注入: ゲスト (ydkclip) が読み取ったら got_ev を鳴らす。戻り値は seq (<0 なら無効) */
int64_t hostclip_ime_inject(const char *utf8, size_t len, HANDLE got_ev);
/* 注入前のクリップボードを戻す (inject_seq から変わっていなければ) */
void hostclip_ime_restore(int64_t inject_seq);

#endif
