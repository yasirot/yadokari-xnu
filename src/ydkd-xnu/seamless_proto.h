/*
 * SPDX-License-Identifier: MIT
 *
 * シームレスモード (macOS アプリの個別ウィンドウを Windows デスクトップ上へ直接表示) の
 * ホスト (ydkd-xnu/hostseamless.c) とゲスト (tools/guest/ydkclip/ydkclip_a64.c) 間の共有プロトコル。
 */
#ifndef YDK_SEAMLESS_PROTO_H
#define YDK_SEAMLESS_PROTO_H

#include <stdint.h>

#define YDK_SEAMLESS_MAGIC    0x5944534Du /* "YDSM" */
#define YDK_SEAMLESS_VERSION  2u
#define YDK_SEAMLESS_MAX_DISP 4
#define YDK_SEAMLESS_MAX_WIN  64
#define YDK_SEAMLESS_CMD_MAX  256

#define YDK_SWIN_NORMAL 0x0001u /* layer == 0: 通常のアプリウィンドウ (タスクバー表示あり) */
#define YDK_SWIN_POPUP  0x0002u /* layer > 0: メニュー・ポップオーバー・シート・パネル */

struct ydk_seamless_disp {
	int32_t  gx, gy; /* CGDisplayBounds origin (論理ポイント) */
	uint32_t gw, gh; /* CGDisplayBounds size (論理ポイント) */
	uint32_t pw, ph; /* 実フレームバッファ画素数 (HiDPI 時は gw/gh より大きい) */
};

struct ydk_seamless_win {
	uint32_t wid;        /* CGWindowNumber */
	int32_t  pid;        /* CGWindowOwnerPID */
	int32_t  layer;      /* CGWindowLayer */
	int32_t  x, y, w, h; /* CGWindowBounds (論理ポイント、グローバル座標) */
	uint32_t flags;      /* YDK_SWIN_* */
	char     owner[48];  /* UTF-8 アプリ名 */
	char     title[80];  /* UTF-8 ウィンドウタイトル */
};

struct ydk_seamless_snap {
	uint32_t magic;      /* YDK_SEAMLESS_MAGIC */
	uint32_t version;    /* YDK_SEAMLESS_VERSION */
	uint32_t disp_w;     /* Display 0 の論理幅 (互換・ログ用) */
	uint32_t disp_h;     /* Display 0 の論理高さ */
	uint32_t count;      /* 0..YDK_SEAMLESS_MAX_WIN (前面から背面の Z 順) */
	uint32_t flags;      /* bit 0: ゲストの Aqua セッション稼働中 */
	uint32_t disp_count; /* 1..YDK_SEAMLESS_MAX_DISP */
	uint32_t _pad;
	struct ydk_seamless_disp disps[YDK_SEAMLESS_MAX_DISP];
	struct ydk_seamless_win  wins[YDK_SEAMLESS_MAX_WIN];
};

#endif
