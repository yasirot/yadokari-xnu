/*
 * SPDX-License-Identifier: MIT
 *
 * ydkd-xnu: ゲストに見せる GPU (reims-vgpu の reims-graphics の装置、PCI 1234:5247) のホストの側 (hostgpu.c)。
 * internal/design/metal-stage1.md。
 */
#ifndef YDKD_XNU_HOSTGPU_H
#define YDKD_XNU_HOSTGPU_H

#include <stdint.h>

/* 装置の物理番地 (RAM の後ろ)。hostgpu_init の後で決まる。無い時は 0 */
struct hostgpu_bars {
	uint64_t bar0_pa, bar0_size; /* レジスタ (MMIO) */
	uint64_t bar2_pa, bar2_size; /* region */
};

/*
 * --gpu=<DLL>: reims-vgpu のホストのライブラリ (reims_vgpu_c.dll。LGPL-3.0-or-later、別の DLL として読む) を読み、
 * region を物理番地 RAM の後ろのセクションで作り、装置を窓なしで作る。ram は RAM の大きさ。失敗なら -1 (err に訳)
 */
int hostgpu_init(const char *dll, uint64_t ram, char *err, size_t errlen);
int hostgpu_present(void);
void hostgpu_bars(struct hostgpu_bars *b);

/* BAR 0 の 32 ビットの読み書き (off は BAR 0 の中の位置)。0x800 から上は MSI-X の表と PBA (ホストが持つ) */
uint32_t hostgpu_mmio_read(uint64_t off);
void hostgpu_mmio_write(uint64_t off, uint32_t v);

/* 設定空間 (256 バイト) の読み書き。ホストが持つ */
uint32_t hostgpu_cfg_read(uint32_t off, int width);
void hostgpu_cfg_write(uint32_t off, int width, uint32_t v);

/* 割り込み: 上げるたびに増える数 (host ops の gpu_mailbox) と、増やした時に CPU 0 を起こす関数 */
volatile int32_t *hostgpu_mailbox(void);
void hostgpu_set_wake(void (*wake)(void));
/* 入力からゲストのカーソルが動くまでの時間の度数を出す (main.c の host_exit) */
void hostgpu_cursor_report(void);
/* Reims の数と pacing の行を書かせる (入力の項目 M の perf_mark) */
void hostgpu_write_counts(void);
/* Shared pool を使う分だけコミットする形 (YDK_GPU_POOL_RESERVE=1) の時、コミットした量を記録に出す */
void hostgpu_pool_report(void);

/* プロセスを終える直前に 1 回: Reims を長くて ms まで待って止め、パイプラインのキャッシュをディスクに書かせる */
void hostgpu_quiesce(unsigned ms);
/* 終わり (プロセスを終える前に) */
void hostgpu_shutdown(void);

#endif
