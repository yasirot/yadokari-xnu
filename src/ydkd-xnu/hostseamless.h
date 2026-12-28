/* SPDX-License-Identifier: MIT */
/* ydkd-xnu: シームレスモード (macOS の個別アプリウィンドウを Windows 上へ直接表示) */
#ifndef YDKD_HOSTSEAMLESS_H
#define YDKD_HOSTSEAMLESS_H

#include <stdint.h>
#include <stddef.h>

/* YDK_SEAMLESS=1 が指定されているか */
int hostseamless_enabled(void);
/* 現在シームレスモード表示中か (デスクトップ画面を隠し、個別ウィンドウを表示中) */
int hostseamless_active(void);
/* シームレス管理スレッドとタスクトレイアイコンを起動する (YDK_SEAMLESS=1 の時のみ) */
void hostseamless_start(void);
/* 終了時にトレイアイコンとウィンドウを片付ける */
void hostseamless_shutdown(void);
/* ゲスト (ydkclip) から届いたウィンドウ一覧スナップショットを反映する (clip_call op 3) */
int64_t hostseamless_update(const void *buf, uint64_t len);
/* ゲストへ渡すホスト操作コマンド (ACTIVATE/CLOSE/OPEN 等) を 1 件取り出す (clip_call op 4) */
int64_t hostseamless_pop_cmd(char *buf, uint64_t cap);
/* GPU フレーム更新時に hostfb.c から呼ばれる (ディスプレイ別ダーティ通知) */
void hostseamless_on_frame(void);
void hostseamless_on_frame_disp(uint32_t disp);
/* 現在アプリ/ポップアップ窓が存在するディスプレイのビットマスクとメニューバーのマスク */
uint32_t hostseamless_disp_mask(void);
uint32_t hostseamless_bar_mask(void);
/* スナップショット変化世代 (GPU 読み出しスレッドの即時ウェイク用) */
uint32_t hostseamless_snap_gen(void);
/* カーソル形状更新時に hostfb.c から呼ばれる */
void hostseamless_on_cursor(void);
/* ゲストカーソルが現在載っている Reims ディスプレイ番号を通知 (hostgpu.c) */
void hostseamless_set_guest_cursor_disp(uint32_t disp);

#endif
