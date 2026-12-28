/* SPDX-License-Identifier: MIT */
/* ydkd-xnu: 画面の窓にファイルを落として、ゲストに入れる (iOS の .ipa)。環境変数 YDK_DROP_SCRIPT のある時だけ */
#ifndef YDKD_HOSTDROP_H
#define YDKD_HOSTDROP_H

#include <windows.h>

void hostdrop_start(HWND hw);                      /* 窓を作った後に、窓のスレッドから 1 回 */
int hostdrop_message(HWND hw, UINT msg, WPARAM wp, LPARAM lp); /* 受け持った知らせなら 1 */

#endif
