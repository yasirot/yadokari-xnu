/*
 * SPDX-License-Identifier: MIT
 *
 * yadokari-xnu の arch 層: x86 の pmap のページの表を、ホストのビュー (カーネルの窓への 4KB の写し) に写す。
 *
 * x86 の pmap とそのページの表 (物理メモリの中。physmap から読む) はそのまま使い、ホストのビューを TLB として扱う
 * (patches/xnu/0005、internal/design/x1-plan.md の段 2)。
 * - pmap_enter_options が成功したら、その範囲を写す (TLB を埋めるのに当たる)
 * - pmap_flush_tlbs (古くなった訳を消すときに XNU が必ず呼ぶ) で、範囲のビューをページの表に合わせる (置く、保護を
 *   変える、外す)
 * - image と physmap はホストが最初から置いていて、ページの表には無い。ここでは触らず、pmap_find_pa には静的な
 *   物理番地を返す
 * - 本物の CPU が立てる参照と変更のビット (A / D) は誰も立てないので、置くときに両方立てる (pageout が変更を見落とさない
 *   ように、すべて参照も変更もされたと見せる)
 * - 例外の中で埋めることはしない (例外の記録はその場のスタックに積まれるので、スタックが置かれていないと黙って落ちる)
 * ホストの写しに失敗したら panic する。
 *
 * CPU が複数のとき: 同じ pmap の同期は錠 (pmap ごと。番地で分けた表) で 1 つずつにする。同期は「今の PTE を読んで
 * ビューをそれに合わせる」なので、読みと写しをまとめて 1 つずつにすれば、PTE を書いた後に必ず同期が走る限り、最後の
 * 同期は最後の PTE を写す (古い PTE を読んだ同期が、新しい PTE を写した同期の後からビューを戻すことがない)。pmap_enter
 * の同期は pmap のロックの外、page_protect の同期は pmap のロックを持たずに来るが、この錠で足りる。同じ ydkproc
 * (ホストのプロセス) の置き場所の作り直しも、この錠で 1 つずつになる。PTE の参照と変更の印は、XNU の cmpxchg と競う
 * ので atomic に立てる
 */
#include <stdint.h>
#include <mach/vm_param.h>
#include <kern/debug.h>
#include <i386/pmap.h>
#include <i386/pmap_internal.h>
#include <ydk_xnu/host.h>
#include <ydk_xnu/window.h>

extern const struct ydk_host_ops *ydk_host;

/* 調べの時系列 (user_ydk.c。起動の引数 ydk_tl / ydk_tl_name の時だけ) */
extern int ydk_tl_active(void);
extern void ydk_tl_note(char kind, uint64_t a, uint64_t b);

/* pmap ごとの同期の錠 (pmap の番地で引く) */
#define YDK_SYNC_LOCKS 64
static volatile int ydk_sync_locks[YDK_SYNC_LOCKS];

static volatile int *
sync_lock_of(pmap_t pmap)
{
	return &ydk_sync_locks[((uintptr_t)pmap >> 6) % YDK_SYNC_LOCKS];
}

void ydk_pmap_sync_lock(pmap_t pmap);
void
ydk_pmap_sync_lock(pmap_t pmap)
{
	volatile int *l = sync_lock_of(pmap);
	uint64_t t0 = __improbable(ydk_tl_active()) ? mach_absolute_time() : 0;
	disable_preemption();
	while (__atomic_exchange_n(l, 1, __ATOMIC_ACQUIRE)) {
		while (*l) {
			__builtin_ia32_pause();
		}
	}
	if (__improbable(t0 != 0) && mach_absolute_time() - t0 > 1000) {
		ydk_tl_note('w', mach_absolute_time() - t0, pmap == kernel_pmap); /* 調べの時系列: 1 µs を超えた錠の待ち (ns) */
	}
}

void ydk_pmap_sync_unlock(pmap_t pmap);
void
ydk_pmap_sync_unlock(pmap_t pmap)
{
	__atomic_store_n(sync_lock_of(pmap), 0, __ATOMIC_RELEASE);
	enable_preemption();
}

/* image と physmap はホストが置いたまま (ページの表には無い)。ここに入る番地の静的な物理番地を返す。それ以外は 0 */
pmap_paddr_t ydk_pmap_static_pa(addr64_t va);
pmap_paddr_t
ydk_pmap_static_pa(addr64_t va)
{
	uint64_t ib = ydk_xnu_addr(ydk_host->image_base);
	if (va >= ib && va < ib + ydk_host->image_size) {
		return va - VM_MIN_KERNEL_ADDRESS;
	}
	if (va >= YDK_PHYSMAP_BASE_XNU && va < YDK_PHYSMAP_BASE_XNU + ydk_host->phys_size) {
		return va - YDK_PHYSMAP_BASE_XNU;
	}
	return 0;
}

static uint32_t
pte_prot(pt_entry_t pte)
{
	uint32_t p = YDK_PROT_READ;
	if (pte & INTEL_PTE_WRITE) {
		p |= YDK_PROT_WRITE;
	}
	if (!(pte & INTEL_PTE_NX)) {
		p |= YDK_PROT_EXEC;
	}
	return p;
}

static void
host_map(vm_map_offset_t va, pmap_paddr_t pa, uint64_t size, uint32_t prot)
{
	if (ydk_host->kmap(ydk_host_addr(va), pa, size, prot) != 0) {
		panic("ydk: host kmap failed va %#llx pa %#llx size %#llx", (unsigned long long)va,
		    (unsigned long long)pa, (unsigned long long)size);
	}
}

static void
host_unmap(vm_map_offset_t va, uint64_t size)
{
	if (ydk_host->kunmap(ydk_host_addr(va), size) != 0) {
		panic("ydk: host kunmap failed va %#llx size %#llx", (unsigned long long)va, (unsigned long long)size);
	}
}

static void ydk_pmap_sync_locked(pmap_t pmap, vm_map_offset_t start, vm_map_offset_t end);

void ydk_pmap_sync(pmap_t pmap, vm_map_offset_t start, vm_map_offset_t end);
void
ydk_pmap_sync(pmap_t pmap, vm_map_offset_t start, vm_map_offset_t end)
{
	ydk_pmap_sync_lock(pmap);
	if (__improbable(ydk_tl_active())) {
		ydk_tl_note('u', start, ((end - start) >> PAGE_SHIFT) | ((uint64_t)(pmap == kernel_pmap) << 32)); /* 同期の始まり */
	}
	if (pmap != kernel_pmap) {
		/* ユーザーのタスクの pmap は、そのタスクのホストのプロセス (ydkproc) に写す (user_ydk.c) */
		extern void ydk_user_pmap_sync(pmap_t pmap, uint64_t start, uint64_t end);
		ydk_user_pmap_sync(pmap, start, end);
	} else {
		ydk_pmap_sync_locked(pmap, start, end);
	}
	if (__improbable(ydk_tl_active())) {
		ydk_tl_note('v', start, 0); /* 同期の終わり */
	}
	ydk_pmap_sync_unlock(pmap);
}

static void
ydk_pmap_sync_locked(pmap_t pmap, vm_map_offset_t start, vm_map_offset_t end)
{
	vm_map_offset_t va = start & ~(vm_map_offset_t)PAGE_MASK;
	while (va < end) {
		if (ydk_pmap_static_pa(va)) {
			va += PAGE_SIZE;
			continue;
		}
		vm_map_offset_t pd_end = (va + NBPD) & ~(vm_map_offset_t)(NBPD - 1);
		if (pd_end > end || pd_end == 0) {
			pd_end = end;
		}
		pd_entry_t *pdep = pmap_pde(pmap, va);
		if (pdep == PD_ENTRY_NULL || !(*pdep & INTEL_PTE_VALID)) {
			/* この 2MB にはページの表が無い: 全部外す */
			host_unmap(va, pd_end - va);
			va = pd_end;
			continue;
		}
		if (*pdep & INTEL_PTE_PS) {
			/* 2MB のページ */
			pmap_paddr_t base = pte_to_pa(*pdep) & ~(pmap_paddr_t)(NBPD - 1);
			__atomic_fetch_or(pdep, INTEL_PTE_REF | ((*pdep & INTEL_PTE_WRITE) ? INTEL_PTE_MOD : 0), __ATOMIC_RELAXED);
			for (; va < pd_end; va += PAGE_SIZE) {
				host_map(va, base + (va & (NBPD - 1)), PAGE_SIZE, pte_prot(*pdep));
			}
			continue;
		}
		for (; va < pd_end; va += PAGE_SIZE) {
			pt_entry_t *ptep = pmap_pte(pmap, va);
			if (ptep == PT_ENTRY_NULL || !(*ptep & INTEL_PTE_VALID)) {
				host_unmap(va, PAGE_SIZE);
				continue;
			}
			/* 書き込める時だけ「書き換えた」の印 (読むだけの写しを汚れと見ない) */
			__atomic_fetch_or(ptep, INTEL_PTE_REF | ((*ptep & INTEL_PTE_WRITE) ? INTEL_PTE_MOD : 0), __ATOMIC_RELAXED);
			host_map(va, pte_to_pa(*ptep), PAGE_SIZE, pte_prot(*ptep));
		}
	}
}
