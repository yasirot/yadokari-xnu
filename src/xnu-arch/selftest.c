/*
 * SPDX-License-Identifier: MIT
 *
 * yadokari-xnu の arch 層: カーネルの窓の自己試験。ydk_xnu_start が最初に呼ぶ。
 *
 * カーネルの窓 (ydk_xnu/window.h、patches/xnu/0003) の番地を、XNU がポインタを詰めて戻す所に通し、元の番地に戻るかを
 * 確かめる。式は写さず、XNU のヘッダのインライン関数と、zalloc.c の中の式 (patches/xnu/0004 が出す関数) をそのまま
 * 呼ぶ。上位のビットを符号拡張で作り直す所 (internal/design/x1-plan.md) を 1 つでも直し忘れると NG が出る。
 *
 * 試す番地 (詰め込みで切り捨てる下位のビットは 0 にそろえる):
 *   kext   窓の先頭の kext の 2GB の中 (VM_MIN_KERNEL_AND_KEXT_ADDRESS + 64KB)
 *   kmin   カーネルの先頭 (VM_MIN_KERNEL_ADDRESS)
 *   image  XNU の dylib の中 (version の番地)
 *   kmax   窓の終わりの近く (VM_MAX_KERNEL_ADDRESS を 64KB に切り下げ)
 * 先頭からの相対の詰め込み (vm_page、vm_map_entry など) は届く範囲が狭いので、基準 + (1 << ずらす量)、image、
 * 届く最後の番地を試す。符号拡張の詰め込みでは kext を試さない (VMN は本物の Mac でも kext の範囲を詰められない)。
 *
 * 上位のビットを印として読む所 (kalloc の配列のビット 47、OSCollectionIterator の最上位 2 ビット) も、窓の番地で
 * 本物と同じ判定になるかを見る。
 *
 * 結果は 1 行ずつ kprintf で出す: NG の行と、最後の「xnu: selftest pack ok N ng M」。
 */
#include <stdint.h>
#include <mach/vm_param.h>
#include <kern/locks.h>
#include <kern/kalloc.h>
#include <kern/lock_ptr.h>
#include <kern/priority_queue.h>
#include <kern/smr_hash.h>
#include <kern/waitq.h>
#include <vm/vm_compressor_xnu.h>
#include <vm/vm_map_store_internal.h>
#include <vm/vm_page_internal.h>
#if __has_include(<sys/event_private.h>)
#include <sys/event_private.h>
#endif

extern const char version[];
extern void kprintf(const char *fmt, ...) __printflike(1, 2);

#if defined(YDK_XNU_USER) && defined(YDK_KADDR_HIGH_BITS)
/*
 * patches/xnu/0004 が出す関数。zalloc.c の zone_pva_* と zone_meta_*、kalloc.c の VM の配列の詰め方
 * (__kalloc_array_encode_vm → __kalloc_array_decode)、OSCollectionIterator::getStorageType の判定を通す
 */
extern vm_offset_t ydk_zone_pva_roundtrip(vm_offset_t addr);
extern vm_offset_t ydk_zone_meta_roundtrip(vm_offset_t addr);
extern vm_address_t ydk_kalloc_array_vm_roundtrip(vm_address_t addr, vm_size_t size, vm_size_t *size_out);
extern uint8_t ydk_oscoll_storage_type(uintptr_t v);
#define YDK_HAVE_ZONE_ROUNDTRIP 1
#endif

static unsigned int ok, ng;

static void
check(const char *what, const char *where, vm_offset_t in, vm_offset_t out)
{
	if (in == out) {
		ok++;
		return;
	}
	ng++;
	kprintf("xnu: selftest NG %s %s %#lx -> %#lx\n", what, where, (unsigned long)in, (unsigned long)out);
}

static void
check_packing(const char *what, vm_packing_params_t p, vm_offset_t kmin, vm_offset_t image, vm_offset_t kmax)
{
	vm_offset_t align = ~(((vm_offset_t)1 << p.vmpp_shift) - 1);
	if (p.vmpp_base_relative) {
		vm_offset_t first = p.vmpp_base + ((vm_offset_t)1 << p.vmpp_shift);
		vm_offset_t last = vm_packing_max_packable(p);
		check(what, "first", first, vm_unpack_pointer(vm_pack_pointer(first, p), p));
		if (image > p.vmpp_base && image <= last) {
			check(what, "image", image & align, vm_unpack_pointer(vm_pack_pointer(image & align, p), p));
		}
		check(what, "last", last, vm_unpack_pointer(vm_pack_pointer(last, p), p));
		return;
	}
	vm_offset_t pts[] = { kmin, image, kmax };
	const char *names[] = { "kmin", "image", "kmax" };
	for (int i = 0; i < 3; i++) {
		vm_offset_t a = pts[i] & align;
		check(what, names[i], a, vm_unpack_pointer(vm_pack_pointer(a, p), p));
	}
}

void ydk_selftest_window(void);
void
ydk_selftest_window(void)
{
	const vm_offset_t pg64k = ~(vm_offset_t)0xFFFF;
	vm_offset_t pts[] = {
		VM_MIN_KERNEL_AND_KEXT_ADDRESS + 0x10000,
		VM_MIN_KERNEL_ADDRESS,
		(vm_offset_t)version & pg64k,
		VM_MAX_KERNEL_ADDRESS & pg64k,
	};
	const char *names[] = { "kext", "kmin", "image", "kmax" };
	ok = ng = 0;

	/* osfmk/mach/vm_param.h の vm_pack_pointer / vm_unpack_pointer */
	check_packing("VME", VM_PACKING_PARAMS(VME_PACKED_PTR), pts[1], pts[2], pts[3]);
	check_packing("VMN", VM_PACKING_PARAMS(VMN_PACKED_PTR), pts[1], pts[2], pts[3]);
	check_packing("VM_PAGE", VM_PACKING_PARAMS(VM_PAGE_PACKED_PTR), pts[1], pts[2], pts[3]);
	check_packing("C_SLOT", VM_PACKING_PARAMS(C_SLOT_PACKED_PTR), pts[1], pts[2], pts[3]);
#ifdef KNOTE_KQ_PACKED_BITS
	check_packing("KNOTE_KQ", VM_PACKING_PARAMS(KNOTE_KQ_PACKED), pts[1], pts[2], pts[3]);
#else
	kprintf("xnu: selftest skip KNOTE_KQ (sys/event_private.h が見えない)\n");
#endif

	for (int i = 0; i < 4; i++) {
		vm_offset_t a = pts[i];
		const char *w = names[i];
#ifdef YDK_HAVE_ZONE_ROUNDTRIP
		/* osfmk/kern/zalloc.c: (int32_t)(番地 >> 12) に詰め、符号拡張で戻す */
		check("zone_pva", w, a, ydk_zone_pva_roundtrip(a));
		check("zone_meta", w, a, ydk_zone_meta_roundtrip(a));
		/* osfmk/kern/kalloc.c: VM の配列はビット 47 が印で、大きさはページの数で入る */
		vm_size_t sz = 0;
		check("kalloc_vm", w, a, ydk_kalloc_array_vm_roundtrip(a, 3 * PAGE_SIZE, &sz));
		check("kalloc_vm_size", w, 3 * PAGE_SIZE, sz);
		/* libkern/c++/OSCollectionIterator.cpp: 最上位 2 ビットが 11 なら「ポインタ」(3) */
		check("oscoll_type", w, 3, ydk_oscoll_storage_type(a));
#endif
		/* osfmk/kern/lock_ptr.h: 46 ビットのビットフィールドの符号拡張 */
		hw_lck_ptr_t l = { .lck_ptr_value = 0 };
		l.lck_ptr_bits = (intptr_t)a;
		check("lock_ptr", w, a, (vm_offset_t)__hw_lck_ptr_value(l));
		/* osfmk/kern/waitq.h: ビット 48〜55 を最上位のビットから作り直す */
		check("waitq", w, a, (vm_offset_t)waitq_untyped_event(WAITQ_TYPED_EVENT64(0x5a, a)));
		/* osfmk/kern/priority_queue.h: child は 48 ビットの long のビットフィールド */
		struct priority_queue_entry pqe = { .next = NULL };
		pqe.child = (long)a;
		check("priority_queue", w, a, (vm_offset_t)pqe.child);
		/* osfmk/kern/kalloc.c: 配列の番地と大きさ。詰める側 (__kalloc_array_encode_zone) は kalloc.c の中なので写す */
		vm_address_t ka = (a & ((1ull << 47) - 1)) | (5ull << 48);
		check("kalloc_array", w, a, (vm_offset_t)__kalloc_array_decode(ka).addr);
		/* osfmk/vm/vm_map_store_internal.h: guard の chunk の先頭 (32 ビットに詰め、符号拡張で戻す) */
		struct vm_guard_object_chunk c = { .vgoc_start = (uint32_t)(a >> VMGO_START_SHIFT) };
		check("vmgo_chunk", w, a, (vm_offset_t)vmgo_chunk_start(&c));
		/* osfmk/kern/smr_hash.h: ビット 48〜55 に次数を入れる。詰める側 (smr_hash_array_encode) は smr.c の中なので写す */
		struct smr_hash h = { .smrh_array = (a & ~SMRH_ARRAY_ORDER_MASK) | ((uintptr_t)7 << SMRH_ARRAY_ORDER_SHIFT) };
		check("smr_hash", w, a, (vm_offset_t)smr_hash_array_decode(&h).smrh_array);
	}
#ifdef YDK_PHYSMAP_BASE
	/* physmap は本物と同じく「カーネルの番地ではない」(VM_KERNEL_ADDRESS が偽) と判定される */
	check("physmap_not_kernel", "physmap", 0, VM_KERNEL_ADDRESS(YDK_PHYSMAP_BASE) ? 1 : 0);
#endif
#ifdef YDK_HAVE_ZONE_ROUNDTRIP
	/* OSCollectionIterator の残りの種類 (NULL は未割り当て 0、10 は内に持つ 2) は窓でも変わらない */
	check("oscoll_type", "null", 0, ydk_oscoll_storage_type(0));
	check("oscoll_type", "inline", 2, ydk_oscoll_storage_type(1ull << 63));
#endif
	kprintf("xnu: selftest pack ok %u ng %u\n", ok, ng);
}
