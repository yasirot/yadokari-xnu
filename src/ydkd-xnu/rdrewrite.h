/* SPDX-License-Identifier: MIT */
#ifndef YDKD_XNU_RDREWRITE_H
#define YDKD_XNU_RDREWRITE_H

#include <stddef.h>
#include <stdint.h>

/* buf が 64 ビットの Mach-O なら、命令のセクションの syscall を書き換えて 1。Mach-O でなければ 0、壊れていれば -1 */
int rd_rewrite_macho(uint8_t *buf, size_t len, size_t *nsyscalls);
/* RAM ディスクの中身を書き換える: Mach-O なら 1、cpio (newc) なら中の Mach-O をすべて書き換えて 2、どちらでもなければ 0、
 * 壊れていれば -1 */
int rd_rewrite(uint8_t *buf, size_t len, size_t *nsyscalls, size_t *nmacho);

#endif
