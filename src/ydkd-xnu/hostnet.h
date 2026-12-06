/*
 * SPDX-License-Identifier: MIT
 *
 * ネットワーク (ydkd-xnu の --net。host ops 版 21 の net_*。internal/design/network.md)。
 * ゲストの en0 の Ethernet のフレームを、ユーザーモードの NAT (libslirp。--net の時だけ DLL を読む) と交換する
 */
#ifndef YDKD_HOSTNET_H
#define YDKD_HOSTNET_H

#include <stdint.h>
#include <stddef.h>
#include "../xnu-arch/include/ydk_xnu/host.h"

/* --net を見たら呼ぶ (読み込みは hostnet_start) */
void hostnet_request(void);
/*
 * --net なら libslirp を読み、受け持ちのスレッドを起こす。wake はゲストへのフレームが溜まった時に CPU 0 を起こす。
 * DLL が無いなどで使えなければ記録に書いて 0 (ネットワーク無しで起動を続ける)。使えれば 1
 */
int hostnet_start(void (*wake)(void));
int hostnet_enabled(void);
void hostnet_mac(uint8_t mac[8]);
volatile int32_t *hostnet_mailbox(void);
/* ゲスト → ホスト (CPU のスレッドから、ホストのスタックで)。frame はホストの番地 */
int32_t hostnet_send(uint64_t frame, uint32_t len);
/* ホスト → ゲスト (カーネルのスレッドから直に。Win32 を呼ばない)。buf はホストの番地 */
int32_t YDK_SYSV hostnet_recv(uint64_t buf, uint32_t size);

#endif
