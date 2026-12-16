/*
 * SPDX-License-Identifier: MIT
 *
 * 共有のフォルダ (hostFS。ydkd-xnu の --share=フォルダ と --share-name=名前。host ops 版 30、31 の share_name / share_call。
 * XNU の側は src/xnu-arch/hostfs_ydk.c。internal/todo/plan-hostfs.md)。ホストのフォルダを共有の根として、ゲストが根からの
 * 相対のパスで読む (段 1)。--share-write の時は書く (段 3)
 */
#ifndef YDKD_HOSTSHARE_H
#define YDKD_HOSTSHARE_H

#include <stddef.h>
#include <stdint.h>

struct ydk_share_req;

/* 共有を 1 つ足す (--share)。0 か -1 (err に訳)。name が NULL ならフォルダの名前。write が 0 なら書く操作は全部 EROFS */
int hostshare_add(const char *dir, const char *name, int write, char *err, size_t errlen);
/* --a64: arm64 のプロセスに見せる部品 (共有キャッシュと Metal の bundle) のフォルダ。読むだけ、ローカル、Finder に出さない */
int hostshare_add_a64(const char *dir, char *err, size_t errlen);
/*
 * ドライブを全部足す (--share-drives。WSL の /mnt/c の形で /Volumes/C)。固定のディスクと RAM ディスクのうち NTFS のもの
 * だけ。skip と write はドライブの文字の並び (例「EF」)。0 か -1
 */
int hostshare_add_drives(const char *skip, const char *write, char *err, size_t errlen);
/* 共有の名前の表 (NULL で終わる。ゲストの /Volumes の下の名前)。共有が無ければ NULL */
const char *const *hostshare_names(void);
uint32_t hostshare_count(void);
/* --share-local: 共有をローカルのボリュームとして付けるようゲストに伝える (STATFS の YDK_SHARE_F_LOCAL。試し) */
void hostshare_set_local(int on);
/* 要求を 1 つ行う。0 か正の errno (Darwin の番号) */
int32_t hostshare_call(struct ydk_share_req *req);

#endif
