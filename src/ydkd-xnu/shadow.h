/* SPDX-License-Identifier: MIT */
#ifndef YDKD_XNU_SHADOW_H
#define YDKD_XNU_SHADOW_H

#include <windows.h>
#include <stdint.h>
#include "../xnu-arch/include/ydk_xnu/host.h"

/*
 * 共有キャッシュのビュー (影。shadow.c、internal/design/shared-cache-view.md)。既定で使う (YDK_DSCVIEW=0 で使わない)。
 * shadow_init は影の置き場所を決めて 1 (使う) か 0 を返す
 */
int shadow_init(const char *dir);
int shadow_enabled(void);
/* host ops 版 26 の shadow_open (slide はその共有領域のスライド) と shadow_same */
int32_t shadow_open(const uint8_t *uuid, uint64_t slide, struct ydk_shadow_page *page, uint64_t *stats);
int32_t shadow_same(int32_t sid, uint64_t addr, uint64_t page);
/*
 * uproc.c が使う: 区画、arch 層に渡した表、スライド前の番地の影のファイルの中の位置 (外なら UINT64_MAX)。
 * 版 26: __DATA_CONST は別のファイル (区画) なので、番地ごとに区画も返す (sec が NULL でなければ)
 */
HANDLE shadow_section(int32_t sid);
int shadow_is_a64(int32_t sid); /* arm64e の shared cache の影 (YDK_A64_SHADOW=1) */
const struct ydk_shadow_desc *shadow_desc(int32_t sid);
uint64_t shadow_foff(int32_t sid, uint64_t addr, uint32_t *prot);
uint64_t shadow_locate(int32_t sid, uint64_t addr, uint32_t *prot, HANDLE *sec);
void shadow_prepare(int32_t sid, uint64_t addr, uint64_t size);
void shadow_perf_dump(void);
/*
 * 環境変数 YDK_DSCWS=1: ydkproc が触った影のページを数える (internal/todo/handoff-2026-12-04.md の次の手 1)。uproc.c が影の
 * ビューを QueryWorkingSetEx でなめ、Valid のページをスライド前の番地で shadow_ws_mark に渡す。印は 2 つ: 今まで (外した
 * ビュー、消した ydkproc の分も) と今 (入力の項目 W でなめた時に生きている ydkproc の分。shadow_ws_now_clear で消す)。
 * shadow_ws_report は mapping ごとに 4KB / 64KB / 256KB / 2MB / 64MB の粒 (mapping の頭から) で数えて出す。環境変数
 * YDK_DSCWS_OUT=<フォルダ> なら、4KB のビット表を dscws-<label>.bin に書く (tools/perf/dscws.py で読む)
 */
/*
 * dscfill.c のため: UUID の影の番号 (使えなければ 0)、本体の影の i 番目の mapping の影の中の位置と大きさ、影の中の位置
 * foff の元 (組の中のファイルの番号 g、そのファイルの中の位置、mapping の終わりまでのバイト数)、影の foff から len バイトと
 * p を比べる (同じなら 1、違えば 0 で at に最初の違う所、影の外なら -1)。本体の影 (__TEXT、__LINKEDIT) だけ
 */
int32_t shadow_sid_of(const uint8_t uuid[16]);
int shadow_main_map(int32_t sid, uint32_t i, uint64_t *foff, uint64_t *size);
int shadow_src(int32_t sid, uint64_t foff, uint32_t *g, uint64_t *cache_off, uint64_t *left);
int shadow_cmp(int32_t sid, uint64_t foff, const void *p, uint64_t len, uint32_t *at);
/*
 * 環境変数 YDK_DSCFILL=sim: メモリの影の決まりごとを今のファイルの影の上で試す (internal/todo/decisions-2026-12-04.md の
 * 「2 の 3」)。粒 (desc の番号) ごとの「埋まった」の印。__DATA_CONST はいつも埋まった。uproc.c は埋まっていない粒を
 * 穴にしてからビューを置き、4KB で置いた時に shadow_want が 1 (初めて頼んだ) なら dscfill_want で埋めさせる。
 * shadow_gran_unit: 粒 g の単位 (mapping の頭から unit_grans 粒ごと) の最初の粒と粒の数、g の本体の影の中の位置
 */
int shadow_sim_on(void);
int shadow_filled(int32_t sid, uint32_t g);
int shadow_want(int32_t sid, uint32_t g);
int shadow_claimed(int32_t sid, uint32_t g); /* 埋まったか、頼んだ */
void shadow_set_filled(int32_t sid, uint32_t g);
/* YDK_DSCFILL=sparse: 影を疎なファイルにし、ゲストが読んだ中身で触った粒だけ埋める (12-06) */
int shadow_sparse_on(void);
int shadow_fill_write(int32_t sid, uint64_t foff, const void *p, uint64_t len);
void shadow_finish(void);
int shadow_gran_unit(int32_t sid, uint32_t g, uint32_t unit_grans, uint32_t *u0, uint32_t *un, uint64_t *foff);
uint64_t shadow_sim_same_unfilled(void);
uint64_t shadow_arch_stat(int32_t sid, int k);
/*
 * 版 36 (band。環境変数 YDK_DSCBAND=1): macOS の共有キャッシュの影をファイルにせず、arch 層が band (物理番地の決まった所) に
 * page-in させたページを、ゲストの物理メモリのセクションのビューで置く。shadow_band は arch 層の表を受け取る。
 * shadow_break: 粒 g が前の粒と物理番地で続かない (ビューを分ける) なら 1
 */
int32_t shadow_band(int32_t sid, uint64_t gpa, uint64_t valid, uint32_t ngran, uint64_t maps);
int shadow_break(int32_t sid, uint32_t g);
/* dscfill.c のため: band か、arch 層の表が来たか、前の起動で揃った粒の並び (*out は呼び手が free) */
int shadow_is_band(int32_t sid);
/* band の粒が埋まっていない訳: 0 band でない、1 書き換えのある粒、2 表がまだ、3 単位が無い、4 ページが揃っていない、5 埋まった */
int shadow_band_why(int32_t sid, uint32_t g);
/* uproc.c から: 粒 [g0, g0 + n) を使った (システムで初めて使った順を覚え、次の起動でその順に先に読ませる) */
void shadow_band_use(int32_t sid, uint32_t g0, uint32_t n);
int shadow_band_ready(int32_t sid);
size_t shadow_band_order(int32_t sid, uint32_t **out);
int shadow_ws_on(void);
void shadow_ws_mark(int32_t sid, uint64_t addr, int now);
void shadow_ws_now_clear(void);
void shadow_ws_report(const char *label, int with_now);

#endif
