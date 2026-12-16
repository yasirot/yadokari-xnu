/*
 * SPDX-License-Identifier: MIT
 *
 * yadokari-xnu の arch 層: arm64 のプロセスの commpage (internal/design/arm64.md の段 3。パッチ 0048 の vm_map_exec から)。
 *
 * arm64 の libsystem は 0xFFFFFC000 (書き換わる値) と 0xFFFFF4000 (変わらない値) を読む。欄の並びは osfmk/arm/cpu_capabilities.h。
 * 2 つの番地で使う欄は重ならないので、同じ 1 枚を両方に読むだけで置く。時刻の欄は 0 のままにし、libsyscall にトラップを使わせる
 * (mach_absolute_time は ydkproc が x86_64 と同じ値を答える)。ページの大きさは、この XNU と同じ 4 KB と答える。
 */
#include <stdint.h>
#include <kern/debug.h>
#include <kern/locks.h>
#include <kern/startup.h>
#include <mach/vm_map.h>
#include <mach/mach_vm.h>
#include <ipc/ipc_port.h>
#include <machine/commpage.h>
#include <vm/vm_kern_xnu.h>
#include <vm/vm_map_xnu.h>
#include <vm/vm_map_internal.h>
#include <vm/vm_map_lock_internal.h>
#include <vm/vm_object_internal.h>

#define A64_COMM_BASE 0x0000000FFFFFC000ull
#define A64_COMM_RO   0x0000000FFFFF4000ull

/* CPU の機能の印 (kHas*)。インタプリタ (src/a64) が受ける M1 の範囲だけ。BF16、I8MM、AFP、SME は立てない */
#define A64_CAPS (0x00000008ull /* FP16 */ | 0x00000040ull /* 128 バイトの行 */ | 0x00000100ull /* AdvSIMD */ | 0x00000200ull /* HPFPCvt */ | \
	0x00000400ull /* VFP */ | 0x00000800ull /* UCNormal */ | 0x00001000ull /* Event */ | 0x00002000ull /* FMA */ | 0x00004000ull /* FHM */ | \
	0x01000000ull /* Crypto */ | 0x02000000ull /* LSE */ | 0x04000000ull /* CRC32 */ | 0x80000000ull /* SHA512 */ | \
	0x0000000100000000ull /* SHA3 */ | 0x0000000200000000ull /* FCMA */ | 0x0000010000000000ull /* FlagM */ | \
	0x0000020000000000ull /* FlagM2 */ | 0x0000040000000000ull /* DotProd */ | 0x0000080000000000ull /* RDM */ | \
	0x0000200000000000ull /* SB */ | 0x0000400000000000ull /* FRINTTS */ | 0x0001000000000000ull /* LRCPC */ | \
	0x0002000000000000ull /* LRCPC2 */ | 0x0004000000000000ull /* JSCVT */ | 0x0008000000000000ull /* PAuth */ | \
	0x0010000000000000ull /* DPB */ | 0x0020000000000000ull /* DPB2 */ | 0x0040000000000000ull /* LSE2 */ | 0x0200000000000000ull /* DIT */)

extern char *commPagePtr64; /* x86_64 の commpage (カーネルの番地)。CPU の数とメモリの量を写す */

static LCK_GRP_DECLARE(a64_comm_grp, "ydk_a64_comm");
static LCK_MTX_DECLARE(a64_comm_mtx, &a64_comm_grp);
static ipc_port_t a64_comm_handle;

static void
a64_comm_fill(uint8_t *p)
{
	const uint8_t *x = (const uint8_t *)commPagePtr64;
	uint8_t ncpu = x[0x22];
	memcpy(p, "commpage 64-bit\0", 16);
	*(uint64_t *)(p + 0x10) = A64_CAPS | ((uint64_t)ncpu << 16);
	*(uint16_t *)(p + 0x1e) = 3; /* 版 */
	*(uint32_t *)(p + 0x20) = (uint32_t)A64_CAPS | ((uint32_t)ncpu << 16);
	p[0x24] = PAGE_SHIFT; /* 32 ビット、64 ビット、カーネルのページの大きさ */
	p[0x25] = PAGE_SHIFT;
	p[0x37] = PAGE_SHIFT;
	*(uint16_t *)(p + 0x26) = 128;
	p[0x2f] = 1; /* CPU の組の数 */
	p[0x34] = x[0x34];
	p[0x35] = x[0x35];
	p[0x36] = x[0x36];
	*(uint64_t *)(p + 0x38) = *(const uint64_t *)(x + 0x38);
	*(uint32_t *)(p + 0x80) = 0x1b588bb3u; /* CPUFAMILY_ARM_FIRESTORM_ICESTORM (M1) */
}

/* 1 枚を作って配線し、メモリの項目にする (osfmk/i386/commpage/commpage.c の commpage_allocate と同じ手順) */
static kern_return_t
a64_comm_make(void)
{
	mach_vm_offset_t ka = 0;
	vm_size_t size = PAGE_SIZE;
	ipc_port_t h = IPC_PORT_NULL;
	kern_return_t kr = mach_vm_map_kernel(kernel_map, vm_sanitize_wrap_addr_ref(&ka), PAGE_SIZE, 0,
	    VM_MAP_KERNEL_FLAGS_ANYWHERE(.vm_tag = VM_KERN_MEMORY_OSFMK), NULL, 0, FALSE, VM_PROT_ALL, VM_PROT_ALL, VM_INHERIT_NONE);
	if (kr != KERN_SUCCESS) {
		return kr;
	}
	kr = vm_map_wire_kernel(kernel_map, ka, ka + PAGE_SIZE, VM_PROT_DEFAULT, VM_KERN_MEMORY_OSFMK, FALSE);
	if (kr != KERN_SUCCESS) {
		return kr;
	}
	vm_map_ilk_lock(kernel_map);
	vm_map_entry_t e = vm_map_lookup(kernel_map, ka);
	if (e == VM_MAP_ENTRY_NULL || e->is_sub_map) {
		vm_map_ilk_unlock(kernel_map);
		return KERN_INVALID_ADDRESS;
	}
	VME_OBJECT(e)->copy_strategy = MEMORY_OBJECT_COPY_NONE; /* 利用者の側に置いても写しを作らない */
	vm_map_ilk_unlock(kernel_map);
	a64_comm_fill((uint8_t *)ka);
	kr = mach_make_memory_entry(kernel_map, &size, ka, VM_PROT_READ, &h, NULL);
	if (kr == KERN_SUCCESS) {
		a64_comm_handle = h;
	}
	return kr;
}

void ydk_a64_commpage_enter(vm_map_t map);
void
ydk_a64_commpage_enter(vm_map_t map)
{
	static const uint64_t at[2] = { A64_COMM_BASE, A64_COMM_RO };
	kern_return_t kr = KERN_SUCCESS;
	lck_mtx_lock(&a64_comm_mtx);
	if (a64_comm_handle == IPC_PORT_NULL) {
		kr = a64_comm_make();
	}
	lck_mtx_unlock(&a64_comm_mtx);
	for (int i = 0; i < 2 && kr == KERN_SUCCESS; i++) {
		mach_vm_offset_t va = at[i];
		kr = mach_vm_map_kernel(map, vm_sanitize_wrap_addr_ref(&va), PAGE_SIZE, 0, VM_MAP_KERNEL_FLAGS_FIXED(), a64_comm_handle, 0, FALSE,
		    VM_PROT_READ, VM_PROT_READ, VM_INHERIT_SHARE);
	}
	if (kr != KERN_SUCCESS) {
		kprintf("ydk: arm64 の commpage を置けない (%d)\n", kr); /* プロセスは commpage を読んだ所で落ちる */
	}
}