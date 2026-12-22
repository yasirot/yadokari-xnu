/* SPDX-License-Identifier: MIT */
/*
 * ランチャーの芯 (ydkmac.c) の設定の形と、新しい画面 (src/launcher/ui、ydkmac2.exe) から呼ぶ口。
 * ydkmac.c を -DYDKMAC_CORE で組むと、ダイアログの画面と wWinMain を抜き、下の ydkc_* を足す。設定の読み書きと起こし方は
 * ydkmac.exe、ydkmac-cli.exe と同じ関数をそのまま使う。
 */
#ifndef YDKMAC_CORE_H
#define YDKMAC_CORE_H

#include <windows.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MAXDRV 26

struct cfg {
	wchar_t image[MAX_PATH];
	int gpu, no_restart, real_amfi, real_sbx, cpus, mem, clipboard;
	int audio, mic; /* 音を鳴らす (既定は入)、ゲストにマイクを見せる (既定は切) */
	int arm; /* 0: x86_64、1: アプリだけ ARM (@apps)、2: フル ARM64 (@apps,@agents,@daemons,launchd。build\\play-a64) */
	int share_on, share_write;
	wchar_t share[MAX_PATH], share_name[64];
	int drives_on, share_net;
	wchar_t drives_hide[32], drives_write[32]; /* 見せない文字、書ける文字 */
	/* 引数だけで決めるもの (コマンドとスクリプト用。ini には書かない) */
	wchar_t nvram[MAX_PATH], logdir[MAX_PATH], fb[32], trap[16], extra_ba[1024];
	int disk_ro, allow_parallel, perf, with_bs, nenv;
	wchar_t env[32][512]; /* 名前=値 (値が空なら消す) */
};

struct drive {
	wchar_t letter;
	wchar_t label[64], fs[16];
	ULONGLONG size;
	int ntfs;
};

#ifdef YDKMAC_CORE
/* 今の回の様子 (画面の状態の欄と警告に使う) */
struct ydkc_state {
	int own;		/* このランチャーが起こしたゲストが動いている */
	int running;		/* ydkd-xnu が動いている (ほかから起こしたものも) */
	int n;			/* 起こした回数 (macOS の再起動で増える) */
	DWORD t_start;		/* 起動を押した時 (GetTickCount) */
	DWORD shutdown_t0;	/* システム終了を頼んだ時 (0 なら頼んでいない) */
	long long last_exit;	/* この回の終了コード (-1 ならまだ) */
	int launched;		/* この回で 1 度でも起こした */
	int real_amfi, real_sbx; /* 起こした時の AMFI と Sandbox (正規の kext か) */
	const wchar_t *note;	/* 正規を切った訳 (空なら無い) */
	const wchar_t *logdir;	/* 記録のフォルダ (空ならまだ) */
};

int ydkc_init(const wchar_t *ini_override); /* リポジトリを探し、ドライブを数える。見つからなければ 0 */
const wchar_t *ydkc_root(void);
const wchar_t *ydkc_play(void);
const wchar_t *ydkc_ini(void);
int ydkc_arm_ready(void); /* ARM の一式 (tools/install-arm.ps1 が作る) があるか */
void ydkc_cfg_defaults(struct cfg *c);
void ydkc_cfg_load(struct cfg *c);
void ydkc_cfg_save(const struct cfg *c);
int ydkc_ndrives(void);
const struct drive *ydkc_drive(int i);
int ydkc_start(const struct cfg *c, wchar_t *err, size_t errcap);
void ydkc_poll(void); /* 子の終わりを見る (終了コード 12 なら起こし直す) */
void ydkc_state(struct ydkc_state *st);
int ydkc_request_shutdown(void);
void ydkc_force_stop(void);
void ydkc_open_logs(void);
const wchar_t *ydkc_log(int *dirty); /* 出力の全部。dirty には前に呼んでから変わったかを入れ、印を消す */
int ydkc_last_run(SYSTEMTIME *when, long long *code); /* 一番新しい記録の終わり (無ければ 0) */
int ydkc_run_cli(int argc, wchar_t **argv);
int ydkc_parse_opts(int argc, wchar_t **argv, int i, struct cfg *c, wchar_t *err, size_t errcap); /* 設定の引数 (--perf など) を重ねる */
int ydkc_no_root(int cli); /* リポジトリが見つからない時の知らせ (cli ならコンソール、ほかは窓) */
#endif

#ifdef __cplusplus
}
#endif

#endif
