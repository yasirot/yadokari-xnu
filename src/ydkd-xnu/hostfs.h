/* SPDX-License-Identifier: MIT */
#ifndef YDKD_XNU_HOSTFS_H
#define YDKD_XNU_HOSTFS_H

#include <stddef.h>
#include <stdint.h>
#include "../xnu-arch/include/ydk_xnu/host.h"

/*
 * ホストのファイルを裏に持つ ramfs のファイル (host ops 版 12。ydkd-xnu の --hostdir=ゲストのパス=Windows のディレクトリ)。
 * ディレクトリの下のファイルをすべて、ゲストのパスの下に置く。中身は XNU が読むときに Windows のファイルから読み、
 * syscall 命令 (0F 05) を int3; nop (CC 90) に変えて渡す (rdrewrite.c と同じ)。書き換える所は、Mach-O なら命令の
 * セクションを、dyld の共有キャッシュなら各 image の命令のセクションを線形スイープして決める。共有キャッシュの結果は
 * 本体のファイルの横の <本体>.ydksites に置き、次からは読むだけ (キャッシュの UUID で確かめる)
 */
int hostfs_add_dir(const char *guest, const char *windir, char *err, size_t errlen);
/* すべて足した後に 1 度: 書き換える所を決める (共有キャッシュは初めてなら数十秒かかる)。失敗で -1 */
/* --patchdir: Windows のディレクトリの下の Mach-O と共有キャッシュを、コードのページの書き換えの表に足す (ゲストには見せない) */
int hostfs_add_patchdir(const char *windir, char *err, size_t errlen);
int hostfs_finish(char *err, size_t errlen);
/* コードのページ (4KB、ホストの番地) を表で引いて書き換える。書き換えたら 1、表に無いのに syscall の形があれば -2 */
int32_t hostfs_page_patch(uint64_t addr, uint64_t fileoff, uint64_t filesize);
/* 版 44: 書き換えた物理ページの印と、元の中身 (host.h の rw_map / page_orig) */
volatile uint8_t *hostfs_rw_map(void);
int32_t hostfs_page_orig(uint64_t pa, uint64_t buf, uint32_t lo, uint32_t hi);
/* 表のページの数 */
size_t hostfs_patch_pages(void);
/*
 * --rtpatch: 書き換えの表に無いコードのファイルを、ゲストから受け取って置くディレクトリ (無ければ作る)。--patchdir と
 * 同じく起動の時に読み、実行中に受け取ったものはその場で表に足す (host ops 版 20 の code_ingest)
 */
int hostfs_set_rtpatch(const char *windir, char *err, size_t errlen);
int64_t hostfs_code_ingest(uint32_t phase, uint64_t a, uint64_t b, uint64_t c, uint64_t d);
const struct ydk_hfile *hostfs_table(uint32_t *n);
int32_t hostfs_read(uint32_t idx, uint64_t off, void *buf, uint64_t len);
/*
 * 共有キャッシュのビュー (shadow.c) のため: 表がそろった共有キャッシュの組を UUID で引く (本体と subcache の files[] の
 * 番号を file に書き、数を返す。無ければ -1)。番号はほかの関数 (hostfs_read は書き換えを当てて読む) に渡す
 */
int hostfs_dsc_group(const uint8_t uuid[16], uint32_t *file, uint32_t max);
uint64_t hostfs_file_size(uint32_t idx);
const char *hostfs_file_win(uint32_t idx);
/* files[idx] に写し (中身のある実ファイル) があるか */
int hostfs_file_has_copy(uint32_t idx);
uint64_t hostfs_patch_digest(uint32_t idx);
/* 頭 4KB と大きさが同じ、組のそろった共有キャッシュのファイルの files[] の番号 (uuid に組の UUID)。無ければ -1 */
int hostfs_dsc_find(const uint8_t *head, uint64_t size, uint8_t uuid[16]);
/* files[idx] の [off, off + len) に書き換えがあれば 1 */
int hostfs_has_patch(uint32_t idx, uint64_t off, uint64_t len);
/* 共有キャッシュの中身をゲストに読ませる (dscfill.c。code_ingest の段 DSC_*) */
int64_t dscfill_ingest(uint32_t phase, uint64_t a, uint64_t b, uint64_t c, uint64_t d);
void dscfill_set_wake(void (*wake)(void)); /* 頼みを積んだ時に CPU 0 を起こす */
void dscfill_phase_b(void);                /* 入力の項目 F: 確かめの段 B (残り全部) */
void dscfill_want(int32_t sid, uint32_t g); /* YDK_DSCFILL=sim: 埋まっていない粒 g を埋めさせる (uproc.c) */
void dscfill_status(const char *label);   /* YDK_DSCFILL=sim: 今の様子 (入力の項目 Q) */
void dscfill_finish(void);                 /* YDK_DSCFILL=sim: 終わりの様子と頼んだ順 (main.c の host_exit) */

#endif

/* 小さな塊を rtpatch のフォルダに残す (host ops 版 35 の blob_get / blob_put)。読んだバイト数か 0、put は 0、失敗は -1 */
int64_t hostfs_blob_get(const char *name, void *buf, uint64_t len);
int64_t hostfs_blob_put(const char *name, const void *buf, uint64_t len);
/* 取り込みの表のうち裏で書き残したものを、書き終えるまで待つ (ms まで。ydkd-xnu が終わる前) */
void hostfs_tab_flush(unsigned ms);
/* 共有キャッシュの組の見出しのファイル (rtpatch\dsc-<UUID>.ydkdsch) を書く (写しのある組。影の見出しを作り終えた時。写しを消す段) */
void hostfs_dsc_manifest_save(const uint8_t uuid[16]);
