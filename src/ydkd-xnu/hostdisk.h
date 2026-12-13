/*
 * SPDX-License-Identifier: MIT
 *
 * ディスク (ydkd-xnu の --disk=ファイル[:ro])。Windows のファイル (生のディスクのイメージ) を XNU のディスクとして
 * 見せる (host ops 版 15 の disks / disk_io。XNU の側は src/kexts/ydkdisk の kext)
 */
#ifndef YDKD_HOSTDISK_H
#define YDKD_HOSTDISK_H

#include <stddef.h>
#include <stdint.h>

struct ydk_hdisk;
struct ydk_disk_req;
/* 足す。0 か -1 */
int hostdisk_add(const char *spec, char *err, size_t errlen);
const struct ydk_hdisk *hostdisk_table(uint32_t *n);
/* --disk の Windows のファイルの名前 (無ければ NULL。shadow.c が iPad の共有キャッシュをイメージから直に map するため) */
const char *hostdisk_path(uint32_t idx);
int32_t hostdisk_io(uint32_t idx, uint32_t write, uint64_t off, uint64_t buf, uint64_t len);
/* 版 37: 非同期ディスク I/O (ワーカースレッドで実行し、完了時に mailbox を増やして wake を呼ぶ) */
void hostdisk_set_wake(void (*wake)(void));
volatile int32_t *hostdisk_mailbox(void);
int32_t hostdisk_io_submit(const struct ydk_disk_req *req);
int32_t hostdisk_io_poll(uint32_t *tag, int32_t *ret);
/* 版 23: off から len バイトをホストのファイルの穴にする (疎なファイルだけ。flags の YDK_HDISK_UNMAP)。0 か -1 */
int32_t hostdisk_unmap(uint32_t idx, uint64_t off, uint64_t len);
/* 返した回数とバイト数、失敗の回数。どれかあれば 1 */
int hostdisk_unmap_stats(uint64_t *calls, uint64_t *bytes, uint64_t *fails);
/* YDK_PERF: I/O の時間の度数 (種類、ほかの I/O と重なったか) を標準エラーに出す */
void hostdisk_perf_dump(double tsc_per_us);
/* 書けるディスクのファイルをすべて書き出す (FlushFileBuffers。ゲストが電源を切る / 再起動する時) */
void hostdisk_flush(void);

#endif
