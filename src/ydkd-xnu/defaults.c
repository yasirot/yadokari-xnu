/*
 * SPDX-License-Identifier: MIT
 *
 * いつもの形の値 (12-16)。前は「Fast mode」としてランチャーが渡していて、渡さない起動 (復旧、インストール、試験) は遅い形のまま
 * だった。どの起こし方でも同じ形になるように、ここ 1 か所に置く。
 * - 環境変数: 置いてなければ置く (ydkproc も受け継ぐ)。置いてあればそちらを使う (調べる時。例 YDK_SPARE=4)
 * - 起動の引数: --boot-args に同じ名前が無ければ後ろに足す (XNU は先に出た方を使う。例 ydk_band=0)
 * 値を変える時は、なぜその値かを internal/todo の decisions に書く
 */
#define _CRT_SECURE_NO_WARNINGS
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "defaults.h"

static const struct {
	const char *name, *val;
} env_def[] = {
	/* ビューを置く・外す・保護を変える (uproc.c、physmem.c) */
	{"YDK_UNMAP_KNOWN", "1"}, {"YDK_PH_KNOWN", "1"}, {"YDK_UPROT", "1"}, {"YDK_BIGVIEW", "2"}, {"YDK_BIGPH", "1"},
	/* くり返し空になる 2MB (スレッドスタック等) に錨を置いて Windows のページ表破棄・再生成を省く (12-16〜20) */
	{"YDK_PT_ANCHOR", "1"},
	/* img_scan の busy_lo..hi を使い、初回 64KB 確保と uproc_busy の VirtualQueryEx を省く (12-14) */
	{"YDK_VAD_TRACK", "1"},
	/*
	 * ydkproc とスレッドの作り置きと使い回し。作り手は 6 本 + 低優先度 (24 本では CreateProcess が直列化して競合が増えるだけ
	 * だった。12-13)、短命・単一スレッドの ydkproc は裏で掃除して再利用する
	 */
	{"YDK_SPARE", "32"}, {"YDK_SPARE_WORKERS", "6"}, {"YDK_SPARE_LOWPRIO", "1"}, {"YDK_PROC_REUSE", "2"},
	{"YDK_SPARE_THREAD", "1"}, {"YDK_THREAD_POOL", "4"},
	{"YDK_RAM_TOUCH", "2"},
	/* 画面 (hostfb.c、hostgpu.c) */
	{"YDK_HOST_CURSOR", "1"}, {"YDK_GPU_HIRES", "1"}, {"YDK_GPU_WINDOW", "1"}, {"YDK_GPU_WINDOW_CAPTURE", "0"},
	/* 短い %gs の命令の書き換え (hostfs.c。置き場所が足りない所は低い番地の置き場で。Safari の WebKit のロード 11 → 2.9 秒) */
	{"YDK_GS_MOVE", "1"}, {"YDK_GS_ABS", "1"},
	/* 共有キャッシュ: 触った粒だけ埋める疎な影 (12-06)、macOS のキャッシュは band で影なし (12-11。起動の引数 ydk_band=1 と組) */
	{"YDK_DSCFILL", "sparse"}, {"YDK_DSCBAND", "1"}, {"YDK_DSCVIEW_DC", "1"},
	/* ディスクの先読みは直近 3 回の起動の記録から (12-09) */
	{"YDK_DISK_RECORD", "recent"},
	/* idle の群れの起こしと空回り見張りの上限 (12-13〜14。起動の引数 ydk_pollclaim=1 と組) */
	{"YDK_IDLE_CLAIM", "1"}, {"YDK_IDLE_SPINNERS", "2"},
};

static const char *const ba_def[] = {
	/* 先置き: 前の同じプログラムが踏んだページ、続けての読み書き、mprotect / mmap / fork / スタックの後 */
	"ydk_srreplay_file=1", "ydk_srreplay_fork=1", "ydk_srreplay_probe=32", "ydk_srreplay_grow=1", "ydk_faround_file=1",
	"ydk_famax=512", "ydk_faramp=2", "ydk_protfault=1", "ydk_mmapfault=1", "ydk_stackfault=3", "ydk_execstack=8", "ydk_facow=1",
	"ydk_forkcow=1",
	/* 非同期 map/unmap パイプラインと初回プロセスの影・__DATA_CONST 検証 (2026-12-20) */
	"ydk_fork_pipe=2", "ydk_dc_fork=1", "ydk_sh_late=1", "ydk_unmap_pipe=2",
	/* 続きの物理ページと大きいビュー */
	"ydk_contig=1", "ydk_bigrun=1", "ydk_align64k=1", "ydk_apblk=6",
	"ydk_resfast=1",
	/* 共有キャッシュの影と band (shadow_ydk.c、band_ydk.c) */
	"ydk_dckeep=1", "ydk_shadow_byname=1", "ydk_band=1", "ydk_simshadow=1", "ydk_simdev=1",
	/* ファイルの取り込みと zlib の作業領域 */
	"ydk_ingest_deps=1", "ydk_klcache=1",
	/* vCPU と ydkproc のやり取り */
	"ydk_kslot=1", "ydk_kspin_adapt=1", "ydk_pollclaim=1",
};

/*
 * YDK_PLAIN=1: 上の値を 1 つも足さない。macOS を入れた直後の初めての起動だけが使う (12-13 に、速い形だと設定アシスタントの途中で
 * 数百のプロセスが落ちた。その後の直しで消えたかは、インストールの稽古をしていないので未確認。確かめたらこの口ごと消す)
 */
static int plain(void)
{
	const char *e = getenv("YDK_PLAIN");
	return e && *e == '1';
}

void defaults_env(void)
{
	/* YDK_SEAMLESS=1: Reims はヘッドレスで動かし、GPU フレームバッファから個別ウィンドウを切り出す */
	const char *sm = getenv("YDK_SEAMLESS");
	if (sm && *sm == '1') {
		SetEnvironmentVariableA("YDK_GPU_WINDOW", "0");
		_putenv_s("YDK_GPU_WINDOW", "0");
		SetEnvironmentVariableA("YDK_HOST_CURSOR", "1");
		_putenv_s("YDK_HOST_CURSOR", "1");
		SetEnvironmentVariableA("YDK_GPU_HIRES", "1");
		_putenv_s("YDK_GPU_HIRES", "1");
	}
	if (plain())
		return;
	for (size_t i = 0; i < sizeof env_def / sizeof env_def[0]; i++) {
		if (getenv(env_def[i].name))
			continue;
		SetEnvironmentVariableA(env_def[i].name, env_def[i].val);
		_putenv_s(env_def[i].name, env_def[i].val);
	}
}

/* args に「name=」か「name」の項目があるか (name は長さ nl) */
static int has_arg(const char *args, const char *name, size_t nl)
{
	for (const char *p = args; *p;) {
		while (*p == ' ')
			p++;
		if (!strncmp(p, name, nl) && (p[nl] == '=' || p[nl] == ' ' || !p[nl]))
			return 1;
		while (*p && *p != ' ')
			p++;
	}
	return 0;
}

const char *defaults_boot_args(const char *args)
{
	if (plain())
		return args;
	size_t cap = strlen(args) + 1;
	for (size_t i = 0; i < sizeof ba_def / sizeof ba_def[0]; i++)
		cap += strlen(ba_def[i]) + 1;
	char *out = malloc(cap);
	if (!out)
		return args;
	strcpy(out, args);
	for (size_t i = 0; i < sizeof ba_def / sizeof ba_def[0]; i++) {
		if (has_arg(args, ba_def[i], strcspn(ba_def[i], "=")))
			continue;
		if (out[0])
			strcat(out, " ");
		strcat(out, ba_def[i]);
	}
	if (strlen(out) > 940) /* XNU の欄は 1024 字。arch 層が後で 60 字ほど足す (boot.c) */
		fprintf(stderr, "ydkd-xnu: 起動の引数が長い (%zu 字)。後ろが切れるかもしれない\n", strlen(out));
	return out;
}
