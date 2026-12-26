/* SPDX-License-Identifier: MIT */
/*
 * 読むだけの APFS の読み手 (暗号化なし)。exp/stage3/apfsr.py の、起動に要る所 (bootinfo と get) を C に移したもの。
 * ydkmac.exe (ランチャー) が、入れた macOS を起こす前に boot.efi の役で使う。入力は信用しない (バイトを読むだけ)
 */
#ifndef YDK_LAUNCHER_APFS_H
#define YDK_LAUNCHER_APFS_H
#include <windows.h>
#include <stdint.h>

#define APFS_MAX_VOLS 100

struct apfs_vol {
	char name[257];
	uint16_t role;
	uint8_t uuid[16], group[16];
	uint64_t xid, incompat, omap, root, snap_tree, sb_paddr, fext;
	uint32_t root_type, snap_type;
};

struct apfs {
	HANDLE f;
	uint64_t off;    /* コンテナの始まりのバイトの位置 (GPT の APFS の区画) */
	uint64_t nx_xid; /* 最新の checkpoint */
	uint64_t nx_omap;
	int nvols;
	struct apfs_vol vols[APFS_MAX_VOLS];
	char err[512];
};

/* 入れた macOS を起こすのに要る値 (apfsr.py bootinfo と同じ) */
struct apfs_bootinfo {
	char system[37];  /* 封印した System (役 0x0001) の UUID (ydk_rootuuid=) */
	char group[37];   /* そのボリュームグループの UUID (= Data。ydk_bootuuid=、Preboot のフォルダの名前) */
	char preboot[37]; /* Preboot (役 0x0010) の UUID */
	char snap[256];   /* ルートにするスナップショット (com.apple.os.update- の xid の大きい方) */
	char name[257];   /* System のボリュームの名前 */
	int nsnap;
};

int apfs_open(struct apfs *a, const wchar_t *path);
void apfs_close(struct apfs *a);
int apfs_bootinfo(struct apfs *a, struct apfs_bootinfo *bi);
/* ボリューム (名前か UUID) の中のファイルを outpath に写す。圧縮 (decmpfs) は扱わない。成功で 0 */
int apfs_get(struct apfs *a, const char *vol, const char *path, const wchar_t *outpath);
void apfs_fmt_uuid(const uint8_t *u, char *out);
/*
 * 役 role (0x40 が Data) の封印していないボリュームの中のファイル path の extent。off はイメージの中のバイトの位置 (疎な所は 0)。
 * 圧縮 (decmpfs) のファイルと max を超える数は -1 (ydkd-xnu が iPad の共有キャッシュを target.img から直に map するため)
 */
struct apfs_extent {
	uint64_t la, len, off;
};
int apfs_file_extents(struct apfs *a, uint16_t role, const char *path, struct apfs_extent *out, int max, int *n, uint64_t *size);
/* 役 role の封印していないボリュームのディレクトリ path の中の名前を全部 fn に渡す。無ければ -1 */
int apfs_dir(struct apfs *a, uint16_t role, const char *path, void (*fn)(const char *name, void *ctx), void *ctx);
/* ボリューム番号指定でディレクトリ内の名前を列挙する */
int apfs_vol_dir(struct apfs *a, int vol_idx, const char *path, void (*fn)(const char *name, void *ctx), void *ctx);
/*
 * ボリューム番号指定でファイルを抽出する（大容量ストリーミング対応）。
 * 透過圧縮 (decmpfs type 8 = LZVN、type 14 = LZBITMAP via zbmdec_exe) にも対応。成功で 0
 */
int apfs_extract_file(struct apfs *a, int vol_idx, const char *path, const wchar_t *outpath, const wchar_t *zbmdec_exe);
/* System (0x0001) と Data (0x0040) を 1 つのボリュームグループに結合する（Fletcher-64 再計算）。成功で 0 */
int apfs_patch_volgroup(const wchar_t *img_path, char *err, size_t errcap);

#endif
