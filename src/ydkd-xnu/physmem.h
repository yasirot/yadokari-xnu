/*
 * SPDX-License-Identifier: MIT
 *
 * ydkd-xnu: XNU の物理メモリとカーネルの窓への写し (physmem.c)。
 */
#ifndef YDKD_XNU_PHYSMEM_H
#define YDKD_XNU_PHYSMEM_H

#include <stddef.h>
#include <stdint.h>
#include "../xnu-arch/include/ydk_xnu/host.h"

/* 物理メモリ size バイトを作り、physmap に置く。physmap の [0, static_end) は触れないようにする。失敗なら -1 */
int physmem_init(uint64_t size, uint64_t static_end, char *err, size_t errlen);
uint64_t physmem_size(void);

/* ホストの取り決めの kmap / kunmap / kprotect の中身 (番地と大きさは 4KB の倍数) */
/* va の 4KB にビューが置いてあるか */
int physmem_is_mapped(uint64_t va);
int32_t physmem_kmap(uint64_t va, uint64_t pa, uint64_t size, uint32_t prot);
int32_t physmem_kunmap(uint64_t va, uint64_t size);
int32_t physmem_kprotect(uint64_t va, uint64_t size, uint32_t prot);

/*
 * 装置の範囲 (Metal の段 1。internal/design/metal-stage1.md): RAM の後ろの物理番地。
 * physmem_add_device: [pa, pa + size) をセクションで裏付け、physmap のその番地 (YDK_PHYSMAP_BASE + pa) にビューを置いて
 *   その番地を返す (失敗なら NULL)。カーネルと ydkproc には RAM と同じ道で写せる。64KB の倍数
 *   reserve が 1 なら番地だけ取る (SEC_RESERVE)。使う分は、使う前に返った番地へ VirtualAlloc(MEM_COMMIT) する (exp/e23-pool-reserve)。
 *   reserve が 2 なら番地だけ取り、pa_backing と VEH (physmem_dev_fault) で 2 MB 単位に自動コミットする (BAR 2 用)。
 *   していない所は読めず (例外)、した分は終わるまで返せない
 * physmem_add_mmio: [pa, pa + size) を裏付けの無い範囲にする。カーネルの窓に写すと placeholder のまま覚え、
 *   physmem_mmio_lookup がその仮想番地から物理番地を引く (1 なら当たり)
 */
void *physmem_add_device(uint64_t pa, uint64_t size, int reserve);
int physmem_dev_precommit(uint64_t pa, uint64_t off, uint64_t len);
int physmem_dev_fault(uint64_t addr);
void physmem_dev_report(void);
/* RAM の区画の一覧 (物理番地、大きさ、セクション)。physmap では YDK_PHYSMAP_BASE + pa に続けて置いてある */
struct physmem_range {
	uint64_t pa, size;
	void *section;
};
int physmem_ram_ranges(struct physmem_range *out, int max);
int physmem_add_mmio(uint64_t pa, uint64_t size);
int physmem_mmio_lookup(uint64_t va, uint64_t *pa);

/* 同じことを、ほかのプロセス (ydkproc) の番地に対して。何も無い所には placeholder を作ってから置く */
#include <windows.h>
int32_t physmem_map(HANDLE p, uint64_t va, uint64_t pa, uint64_t size, uint32_t prot);
int32_t physmem_unmap(HANDLE p, uint64_t va, uint64_t size);
int32_t physmem_protect(HANDLE p, uint64_t va, uint64_t size, uint32_t prot);
/*
 * 1 ページを、今の状態 (0 = ちょうど 4KB の placeholder、2 = 置いた 4KB のビュー) が分かっている時に問い合わせずに置く。
 * 思った状態でなければ -2 (physmem_map でやり直す)
 */
int32_t physmem_map_known(HANDLE p, uint64_t va, uint64_t pa, uint32_t prot, int state);
int32_t physmem_unmap_known(HANDLE p, uint64_t va);
int physmem_ph_known_on(void);
int32_t physmem_map_in_ph(HANDLE p, uint64_t va, uint64_t pa, uint32_t prot);
int32_t physmem_protect_known(HANDLE p, uint64_t va, uint32_t prot);
int32_t physmem_protect_known_range(HANDLE p, uint64_t va, uint64_t size, uint32_t prot);
int32_t physmem_map_big(HANDLE p, uint64_t va, uint64_t pa, uint64_t size, uint32_t prot);
int32_t physmem_map_big_ph(HANDLE p, uint64_t va, uint64_t pa, uint64_t size, uint32_t prot);
int32_t physmem_map_new_64k(HANDLE p, uint64_t va, uint64_t pa, uint32_t prot);
int32_t physmem_map_big_new(HANDLE p, uint64_t va, uint64_t pa, uint64_t size, uint32_t prot);
int32_t physmem_split_ph(HANDLE p, uint64_t va, uint64_t size);
int32_t physmem_split_ph_by(HANDLE p, uint64_t va, uint64_t size, uint64_t piece);

#endif
