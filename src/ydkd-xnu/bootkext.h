/*
 * SPDX-License-Identifier: MIT
 *
 * 起動時の kext (ブートローダーが渡す kext。本物の Intel Mac の boot.efi が /chosen/memory-map の Driver-* で渡すもの)。
 * ydkd-xnu の --kextdir=DIR (Windows のディレクトリ) の下の *.kext を集め、Info.plist と実行ファイルと置き場所を
 * XNU の形 (_BooterKextFileInfo) にして、ゲストの物理メモリに置く。arch 層 (devtree.c) がそれを Driver-* に載せ、
 * XNU の readBooterExtensions が OSKext にする
 */
#ifndef YDKD_BOOTKEXT_H
#define YDKD_BOOTKEXT_H

#include <stddef.h>
#include <stdint.h>

/* dir の下の *.kext を足す (PlugIns の中も)。足した数か -1 */
int bootkext_add_dir(const char *dir, char *err, size_t errlen);
/*
 * 集めた kext を、物理番地 top の下 (4KB にそろえる) に置き、置いた先頭と大きさを返す。kext が無ければ 0 を
 * 返して *pa も *size も 0。-1 は失敗
 */
int bootkext_place(uint64_t top, uint64_t *pa, uint64_t *size, char *err, size_t errlen);
/* 集めた kext の数 */
unsigned bootkext_count(void);
/*
 * メモリの Mach-O の見出し hdr (読める長さ len) の LC_UUID を、集めた kext の実行ファイルと突き合わせる。UUID が
 * 無ければ 0。あれば 1 を返し、*path に一致した kext のゲストの置き場所 (無ければ NULL。kextload で後から読んだもの)
 */
int bootkext_uuid_find(const uint8_t *hdr, size_t len, const char **path);

#endif
