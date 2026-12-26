/* SPDX-License-Identifier: MIT */
/*
 * ydkmac_install.h: Python / PowerShell に依存しない純 C の macOS IPSW 新規インストーラー。
 * WinHTTP + Windows CNG (BCrypt) + 内蔵 Inflate / APFS / GPT / USTAR / Recovery 直接駆動で構成する。
 */
#ifndef YDKMAC_INSTALL_H
#define YDKMAC_INSTALL_H

#include <windows.h>
#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define YDKI_MAX_CATALOG 32

struct ydki_catalog_item {
	wchar_t version[32];
	wchar_t build[32];
	wchar_t url[512];
	ULONGLONG filesize;
	int signed_ok;
	int major_ver;
};

struct ydki_opts {
	wchar_t source[512];     /* https://... またはローカル .ipsw のパス */
	wchar_t out_dir[MAX_PATH]; /* 出力先フォルダ (例: H:\yadokari-xnu-data\ipsw-27.3) */
	int size_gb;             /* 仮想ディスク上限容量 (GB、既定 80) */
	int build_aot;           /* 1: 完了後に高速化キャッシュ (AOT) も作成 */
	int cpus;                /* Recovery 実行時の CPU 数 (0 なら自動 6) */
};

enum {
	YDKI_STEP_DOWNLOAD = 0,  /* 1. IPSW ファイルのダウンロード */
	YDKI_STEP_DECRYPT = 1,   /* 2. システムイメージの復号 */
	YDKI_STEP_EXTRACT = 2,   /* 3. ARM64 ファイル抽出とディスク作成 */
	YDKI_STEP_RECOVERY1 = 3, /* 4. macOS ボリュームの初期化 (1/2) */
	YDKI_STEP_RECOVERY2 = 4, /* 5. 起動スナップショットの作成 (2/2) */
	YDKI_STEP_AOT = 5,       /* 6. 高速化キャッシュ (AOT) の作成 */
	YDKI_STEP_COUNT = 6,
};

struct ydki_progress {
	int step;                /* YDKI_STEP_* */
	int total_steps;         /* YDKI_STEP_COUNT */
	int pct;                 /* 現在ステップの進捗 0..1000 (-1 は不確定マーキー) */
	wchar_t headline[160];   /* 現在の処理見出し */
	wchar_t detail[256];     /* 詳細 (例: 4.12 / 11.40 GB • 82.4 MB/s) */
	wchar_t log_line[512];   /* 空でなければログへ追記 */
};

typedef void (*ydki_cb_t)(const struct ydki_progress *p, void *ctx);

/* 事前チェック: 新規インストールに必要な前提ファイルが揃っているか確認。不足があれば 0 を返し err に理由を入れる */
int ydki_check_prereqs(const wchar_t *root, wchar_t *err, size_t errcap);

/* Apple IPSW カタログ (macOS 26 / 27) を WinHTTP で取得。件数を返す (失敗時は -1) */
int ydki_fetch_catalog(struct ydki_catalog_item *items, int max_items, volatile LONG *cancel, wchar_t *err, size_t errcap);

/* 同期的に全 6 ステップを実行 (GUI からはワーカースレッド上で呼ぶ)。成功 0 / 中止 1 / 失敗 -1 */
int ydki_run_install(const wchar_t *root, const struct ydki_opts *opts, ydki_cb_t cb, void *ctx, volatile LONG *cancel,
		     wchar_t *out_image, size_t out_image_cap, wchar_t *err, size_t errcap);

/* 既存の IPSW ARM64e 環境に高速化キャッシュ (AOT) を後付け作成 / 再作成。成功 0 / 中止 1 / 失敗 -1 */
int ydki_build_aot(const wchar_t *root, const wchar_t *ipsw_dir, const wchar_t *version, int force_rebuild, ydki_cb_t cb, void *ctx,
		   volatile LONG *cancel, wchar_t *out_aot_root, size_t out_cap, wchar_t *err, size_t errcap);

#ifdef __cplusplus
}
#endif

#endif
