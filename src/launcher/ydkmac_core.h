/* SPDX-License-Identifier: MIT */
/*
 * ランチャーの芯 (ydkmac.c) の設定の形と、ネイティブ Win32 GUI (ydkmac_gui.c) から呼ぶ口。
 * ydkmac.c を -DYDKMAC_CORE で組むと ydkc_* を公開し、-DYDKMAC_CLI で組むとコンソール版 (ydkmac-cli.exe) になる。
 */
#ifndef YDKMAC_CORE_H
#define YDKMAC_CORE_H

#include <windows.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MAXDRV 26
#define MAX_TARGETS 16

enum {
	YDK_PRESET_LIGHT = 0,   /* 軽め (省メモリ) */
	YDK_PRESET_STD = 1,     /* 標準 (おすすめ) */
	YDK_PRESET_DEV = 2,     /* 開発・Xcode 向け */
	YDK_PRESET_CUSTOM = 3,  /* 詳細設定で手動変更 */
};

struct cfg {
	wchar_t image[MAX_PATH];
	int gpu, no_restart, real_amfi, real_sbx, cpus, mem, clipboard, seamless;
	int audio, mic; /* 音を鳴らす (既定は入)、ゲストにマイクを見せる (既定は切) */
	int arm; /* 0: x86_64、1: アプリだけ ARM (@apps)、2: フル ARM64 (build\\play-a64) */
	int preset; /* YDK_PRESET_* */
	int ipsw_auto; /* 1: IPSW フォルダを検出したら 27.3 用の AOT/kext/カーネルを自動適用 (GUI 既定 1、CLI --defaults は 0) */
	int share_on, share_write;
	wchar_t share[MAX_PATH], share_name[64];
	int drives_on, share_net;
	wchar_t drives_hide[32], drives_write[32]; /* 見せない文字、書ける文字 */
	/* 引数・詳細設定 (fb は ini にも保存) */
	wchar_t nvram[MAX_PATH], logdir[MAX_PATH], fb[32], trap[16], extra_ba[1024];
	int fb_explicit, disk_ro, allow_parallel, perf, with_bs, nenv;
	wchar_t env[32][512]; /* 名前=値 (値が空なら消す) */
};

struct drive {
	wchar_t letter;
	wchar_t label[64], fs[16];
	ULONGLONG size;
	int ntfs;
};

struct ydkc_target {
	wchar_t label[160];
	wchar_t short_name[96];
	wchar_t badge[64];
	wchar_t image[MAX_PATH];
	wchar_t ipsw_dir[MAX_PATH];
	wchar_t version[32];
	wchar_t aot_root[MAX_PATH];
	ULONGLONG disk_logical;
	ULONGLONG disk_actual;
	int is_ipsw, major_ver, has_aot, has_nvram_amfi, tbfix_ok;
};

enum {
	YDK_ENV_OK = 0,       /* 準備OK (緑) */
	YDK_ENV_OPTIONAL = 1, /* 任意・未設定 (黄) */
	YDK_ENV_MISSING = 2,  /* 必須・不足 (赤) */
};

#define MAX_ENV_ITEMS 16

struct ydkc_env_item {
	int status; /* YDK_ENV_* */
	int required;
	wchar_t name[64];
	wchar_t detail[160];
	wchar_t guide[320];
};

struct ydkc_cleanup_info {
	int nfiles;
	int safe_ok;          /* 1: target.img が完成済みで掃除しても安全 */
	ULONGLONG total_bytes;
	wchar_t summary[1024]; /* 削除対象ファイル一覧 */
};

#ifdef YDKMAC_CORE
struct ydkc_state {
	int own;
	int running;
	int n;
	DWORD t_start;
	DWORD shutdown_t0;
	long long last_exit;
	int launched;
	int real_amfi, real_sbx;
	const wchar_t *note;
	const wchar_t *logdir;
};

int ydkc_init(const wchar_t *ini_override);
const wchar_t *ydkc_root(void);
const wchar_t *ydkc_play(void);
const wchar_t *ydkc_ini(void);
int ydkc_arm_ready(void);
void ydkc_host_info(int *cpus, int *ram_gb);
void ydkc_preset_spec(int preset, int is_arm, int *cpus, int *mem_mb);
void ydkc_rescan_targets(void);
int ydkc_ntargets(void);
const struct ydkc_target *ydkc_target(int i);
int ydkc_probe_ipsw(const wchar_t *img_or_dir, struct ydkc_target *out);
void ydkc_fill_target_stats(struct ydkc_target *t);
int ydkc_check_env(struct ydkc_env_item *items, int max_items, int *missing_req);
int ydkc_import_download(const wchar_t *src, const wchar_t *rel_dst, wchar_t *err, size_t errcap);
int ydkc_import_amfikeys(const wchar_t *src, wchar_t *err, size_t errcap);
int ydkc_scan_cleanup(const wchar_t *ipsw_dir, struct ydkc_cleanup_info *out);
int ydkc_run_cleanup(const wchar_t *ipsw_dir, int *deleted_files, ULONGLONG *freed_bytes, wchar_t *err, size_t errcap);
void ydkc_open_dir(const wchar_t *path);
void ydkc_cfg_defaults(struct cfg *c);
void ydkc_cfg_load(struct cfg *c);
void ydkc_cfg_save(const struct cfg *c);
int ydkc_ndrives(void);
const struct drive *ydkc_drive(int i);
int ydkc_start(const struct cfg *c, wchar_t *err, size_t errcap);
void ydkc_poll(void);
void ydkc_state(struct ydkc_state *st);
int ydkc_request_shutdown(void);
void ydkc_force_stop(void);
void ydkc_open_logs(void);
const wchar_t *ydkc_log(int *dirty);
int ydkc_last_run(SYSTEMTIME *when, long long *code);
int ydkc_run_cli(int argc, wchar_t **argv);
int ydkc_parse_opts(int argc, wchar_t **argv, int i, struct cfg *c, wchar_t *err, size_t errcap);
int ydkc_no_root(int cli);
#endif

#ifdef __cplusplus
}
#endif

#endif
