/*
 * SPDX-License-Identifier: MIT
 *
 * SMC (ydkd-xnu の --smc-keys=ファイル)。Intel の Mac の SMC の I/O ポートの手順を真似る (host ops 版 25 の
 * smc_present / smc_io。XNU の側は src/xnu-arch/smc_ydk.c と src/kexts/ydksmc の kext、その上に本物の AppleSMC.kext)。
 * 鍵の値は利用者がホストのファイルで渡す。このプログラムは値を持たず、記録にも出さない (出すのは鍵の名前だけ)
 */
#ifndef YDKD_HOSTSMC_H
#define YDKD_HOSTSMC_H

#include <stddef.h>
#include <stdint.h>

/* 鍵のファイルを読んで SMC を用意する。0 か -1 (err に訳。ファイルの中身は書かない) */
int hostsmc_init(const char *path, char *err, size_t errlen);
/* port (0〜31) を読む (write 0) か書く (write 1)。読みは値、書きは 0 */
uint32_t hostsmc_io(uint32_t port, uint32_t write, uint32_t value);

#endif
