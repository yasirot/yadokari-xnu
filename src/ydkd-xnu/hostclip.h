/* SPDX-License-Identifier: MIT */
/* ydkd-xnu: クリップボード (--clipboard。host ops 版 33 の clip_call。hostclip.c) */
#ifndef YDKD_HOSTCLIP_H
#define YDKD_HOSTCLIP_H
#include <stdint.h>

void hostclip_enable(void);  /* --clipboard */
int hostclip_enabled(void);
void hostclip_start(void);   /* 見張りのスレッドを起こす (有効な時だけ) */
/* host_dispatch から (host のスタックで)。op 0 は get、1 は set。今の番号か、誤りなら負 */
int64_t hostclip_call(uint32_t op, char *buf, uint64_t len, uint64_t *need);

#endif
