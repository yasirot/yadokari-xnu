/*
 * SPDX-License-Identifier: APSL-2.0
 *
 * このファイルは XNU (xnu-12377.121.6) の osfmk/x86_64/copyio.c の代わりで、関数の一部は元のファイルから写している。
 * そのため APSL 2.0 で配る (MIT ではない。リポジトリの直下の LICENSES/APSL-2.0.txt)。yadokari-xnu の作者が
 * 2026-11-29 から変えている (それより後の変えた日は、このリポジトリの git の記録にある)。
 *
 * Portions Copyright (c) 2009-2024 Apple Inc. All rights reserved.
 *
 * This file contains Original Code and/or Modifications of Original Code
 * as defined in and that are subject to the Apple Public Source License
 * Version 2.0 (the 'License'). You may not use this file except in
 * compliance with the License. Please obtain a copy of the License at
 * http://www.opensource.apple.com/apsl/ and read it before using this
 * file.
 *
 * The Original Code and all software distributed under the License are
 * distributed on an 'AS IS' basis, WITHOUT WARRANTY OF ANY KIND, EITHER
 * EXPRESS OR IMPLIED, AND APPLE HEREBY DISCLAIMS ALL SUCH WARRANTIES,
 * INCLUDING WITHOUT LIMITATION, ANY WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE, QUIET ENJOYMENT OR NON-INFRINGEMENT.
 * Please see the License for the specific language governing rights and
 * limitations under the License.
 *
 * yadokari-xnu の arch 層: ユーザーのメモリの読み書き (osfmk/x86_64/copyio.c の置き換え。X2)。
 *
 * 本物の x86 では、ユーザーの番地はカーネルと同じ番地の空間に見えていて (cr3 がユーザーの pmap)、copyio は
 * locore.s の _bcopy (フォルトから戻れる memcpy) で直接読み書きする。ここではユーザーのメモリはホストの別の
 * プロセス (ydkproc) にあり、カーネルの番地の空間には無い。そこで:
 * - ユーザーの番地をそのタスクの pmap で引き、物理ページを physmap (PHYSMAP_PTOV) から読み書きする
 * - 引けない (置かれていない、書き込みなのに書けない) ページは、そのタスクの map に vm_fault してから引き直す。
 *   vm_fault が失敗したら EFAULT
 * 公開する関数の名前と意味は元と同じ (copyin、copyout、copyinstr、copy{in,out}_atomic{32,64}、copypv など)。
 */
#include <mach_assert.h>
#include <stdint.h>
#include <string.h>
#include <sys/errno.h>
#include <i386/param.h>
#include <i386/misc_protos.h>
#include <i386/cpu_data.h>
#include <i386/machine_cpu.h>
#include <i386/machine_routines.h>
#include <i386/pmap.h>
#include <i386/pmap_internal.h>
#include <vm/pmap.h>
#include <vm/vm_map.h>
#include <vm/vm_map_xnu.h>
#include <vm/vm_kern.h>
#include <vm/vm_fault.h>
#include <kern/thread.h>

/* 元の copyio.c と同じく、見出しの fortify のマクロ (__copyin_chk など) を外す */
#undef copyin
#undef copyout

#define COPYIN          0
#define COPYOUT         1
#define COPYINSTR       2
#define COPYINPHYS      3
#define COPYOUTPHYS     4
#define COPYINATOMIC32  5
#define COPYINATOMIC64  6
#define COPYOUTATOMIC32 7
#define COPYOUTATOMIC64 8

extern int _bcopy(const void *, void *, vm_size_t);
extern void bcopy_phys(addr64_t from, addr64_t to, vm_size_t bytes);
extern int ydk_win_anon_copyio(pmap_t pm, uint64_t va, void *kbuf, uint64_t len, int write);

const int copysize_limit_panic = (64 * MB);

/* ユーザーの番地 va (ページの中) の物理番地。引けなければ (書き込みなら書ける形でなければ) 0 */
static pmap_paddr_t
user_pa(pmap_t pmap, user_addr_t va, boolean_t write)
{
	pt_entry_t *pte = pmap_pte(pmap, (vm_map_offset_t)va);
	if (pte == NULL || !(*pte & INTEL_PTE_VALID) || (write && !(*pte & INTEL_PTE_WRITE))) {
		return 0;
	}
	if (*pte & INTEL_PTE_PS) {
		return (pte_to_pa(*pte) & ~(pmap_paddr_t)(NBPD - 1)) + (va & (NBPD - 1));
	}
	return pte_to_pa(*pte) + (va & PAGE_MASK);
}

/* 引く。引けなければ vm_fault して引き直す。失敗なら 0 */
static pmap_paddr_t
user_pa_fault(vm_map_t map, user_addr_t va, boolean_t write)
{
	pmap_paddr_t pa = user_pa(vm_map_pmap(map), va, write);
	if (pa) {
		return pa;
	}
	kern_return_t kr = vm_fault(map, vm_map_trunc_page(va, PAGE_MASK),
	    write ? (VM_PROT_READ | VM_PROT_WRITE) : VM_PROT_READ, FALSE, VM_KERN_MEMORY_NONE, THREAD_ABORTSAFE, NULL, 0);
	if (kr != KERN_SUCCESS) {
		return 0;
	}
	return user_pa(vm_map_pmap(map), va, write);
}

static int
copyio(int copy_type, user_addr_t user_addr, char *kernel_addr, vm_size_t nbytes, vm_size_t *lencopied,
    int use_kernel_map)
{
	thread_t thread = current_thread();
	vm_map_t map = thread->map;

	if (__improbable(nbytes > (vm_size_t)copysize_limit_panic)) {
		return EINVAL;
	}
	if (nbytes == 0) {
		return 0;
	}
	char *kaddr = kernel_addr;
	if (copy_type == COPYINPHYS || copy_type == COPYOUTPHYS) {
		kaddr = (char *)PHYSMAP_PTOV(kernel_addr);
	}

	/* 「ユーザー」がカーネルの map (カーネルのスレッド、cppvKmap): カーネルの番地どうしの写し */
	if (use_kernel_map || vm_map_pmap(map) == kernel_pmap) {
		if (copy_type >= COPYINATOMIC32 && copy_type <= COPYOUTATOMIC64) {
			return EFAULT;
		}
		const char *src = (copy_type == COPYOUT || copy_type == COPYOUTPHYS) ? kaddr : (const char *)user_addr;
		char *dst = (copy_type == COPYOUT || copy_type == COPYOUTPHYS) ? (char *)user_addr : kaddr;
		if (copy_type == COPYINSTR) {
			for (vm_size_t i = 0; i < nbytes; i++) {
				dst[i] = src[i];
				if (src[i] == '\0') {
					*lencopied = i + 1;
					return 0;
				}
			}
			*lencopied = nbytes;
			return ENAMETOOLONG;
		}
		return _bcopy(src, dst, nbytes) ? EFAULT : 0;
	}

	if (user_addr + nbytes <= user_addr || user_addr + nbytes > vm_map_max(map)) {
		return EFAULT;
	}
	boolean_t out = (copy_type == COPYOUT || copy_type == COPYOUTPHYS || copy_type == COPYOUTATOMIC32 ||
	    copy_type == COPYOUTATOMIC64);
	vm_size_t done = 0;
	while (done < nbytes) {
		user_addr_t va = user_addr + done;
		vm_size_t n = PAGE_SIZE - (va & PAGE_MASK);
		if (n > nbytes - done) {
			n = nbytes - done;
		}
		pmap_paddr_t pa = user_pa(vm_map_pmap(map), va, out);
		if (pa == 0) {
			/* ydk_win_anon=1: Windows ネイティブ委譲領域なら vm_fault せずホスト経由で直接読み書き */
			char wtmp[64];
			if (copy_type == COPYINSTR) {
				vm_size_t rem = n;
				user_addr_t cur = va;
				int handled = 0;
				while (rem > 0) {
					vm_size_t ch = rem < sizeof(wtmp) ? rem : sizeof(wtmp);
					int wr = ydk_win_anon_copyio(vm_map_pmap(map), cur, wtmp, ch, 0);
					if (wr == 1) {
						break;
					}
					handled = 1;
					if (wr < 0) {
						*lencopied = done;
						return EFAULT;
					}
					for (vm_size_t i = 0; i < ch; i++) {
						kaddr[done + i] = wtmp[i];
						if (wtmp[i] == '\0') {
							*lencopied = done + i + 1;
							return 0;
						}
					}
					done += ch;
					cur += ch;
					rem -= ch;
				}
				if (handled) {
					continue;
				}
			} else {
				int wr = ydk_win_anon_copyio(vm_map_pmap(map), va, kaddr + done, n, out ? 1 : 0);
				if (wr == 0) {
					done += n;
					continue;
				}
				if (wr < 0) {
					return EFAULT;
				}
			}
			pa = user_pa_fault(map, va, out);
		}
		if (pa == 0) {
			if (copy_type == COPYINSTR) {
				*lencopied = done;
			}
			return EFAULT;
		}
		char *u = (char *)PHYSMAP_PTOV(pa);
		switch (copy_type) {
		case COPYINSTR:
			for (vm_size_t i = 0; i < n; i++) {
				kaddr[done + i] = u[i];
				if (u[i] == '\0') {
					*lencopied = done + i + 1;
					return 0;
				}
			}
			break;
		case COPYINATOMIC32:
			*(uint32_t *)(void *)kaddr = __atomic_load_n((uint32_t *)(void *)u, __ATOMIC_RELAXED);
			break;
		case COPYINATOMIC64:
			*(uint64_t *)(void *)kaddr = __atomic_load_n((uint64_t *)(void *)u, __ATOMIC_RELAXED);
			break;
		case COPYOUTATOMIC32:
			__atomic_store_n((uint32_t *)(void *)u, *(uint32_t *)(void *)kaddr, __ATOMIC_RELAXED);
			break;
		case COPYOUTATOMIC64:
			__atomic_store_n((uint64_t *)(void *)u, *(uint64_t *)(void *)kaddr, __ATOMIC_RELAXED);
			break;
		default:
			if (out) {
				memcpy(u, kaddr + done, n);
			} else {
				memcpy(kaddr + done, u, n);
			}
			break;
		}
		done += n;
	}
	if (copy_type == COPYINSTR) {
		*lencopied = nbytes;
		return ENAMETOOLONG;
	}
	return 0;
}

static int
copyio_phys(addr64_t source, addr64_t sink, vm_size_t csize, int which)
{
	if (which & cppvPsnk) {
		return copyio(COPYINPHYS, (user_addr_t)source, (char *)sink, csize, NULL, which & cppvKmap);
	}
	return copyio(COPYOUTPHYS, (user_addr_t)sink, (char *)source, csize, NULL, which & cppvKmap);
}

int
copyinmsg(const user_addr_t user_addr, void *kernel_addr, mach_msg_size_t nbytes)
{
	return copyio(COPYIN, user_addr, kernel_addr, nbytes, NULL, 0);
}

int
copyin(const user_addr_t user_addr, void *kernel_addr, vm_size_t nbytes)
{
	return copyio(COPYIN, user_addr, kernel_addr, nbytes, NULL, 0);
}

int
copyin_atomic32(const user_addr_t user_addr, uint32_t *kernel_addr)
{
	if (user_addr & 3) {
		return EINVAL;
	}
	return copyio(COPYINATOMIC32, user_addr, (char *)(uintptr_t)kernel_addr, 4, NULL, 0);
}

int
copyin_atomic32_wait_if_equals(const user_addr_t user_addr, uint32_t value)
{
	uint32_t u32;
	int result = copyin_atomic32(user_addr, &u32);
	if (__improbable(result)) {
		return result;
	}
	if (u32 != value) {
		return ESTALE;
	}
	cpu_pause();
	return 0;
}

int
copyin_atomic64(const user_addr_t user_addr, uint64_t *kernel_addr)
{
	if (user_addr & 7) {
		return EINVAL;
	}
	return copyio(COPYINATOMIC64, user_addr, (char *)(uintptr_t)kernel_addr, 8, NULL, 0);
}

int
copyout_atomic32(uint32_t value, user_addr_t user_addr)
{
	if (user_addr & 3) {
		return EINVAL;
	}
	return copyio(COPYOUTATOMIC32, user_addr, (char *)&value, 4, NULL, 0);
}

int
copyout_atomic64(uint64_t value, user_addr_t user_addr)
{
	if (user_addr & 7) {
		return EINVAL;
	}
	return copyio(COPYOUTATOMIC64, user_addr, (char *)&value, 8, NULL, 0);
}

int
copyinstr(const user_addr_t user_addr, char *kernel_addr, vm_size_t nbytes, vm_size_t *lencopied)
{
	*lencopied = 0;
	return copyio(COPYINSTR, user_addr, kernel_addr, nbytes, lencopied, 0);
}

int
copyoutmsg(const void *kernel_addr, user_addr_t user_addr, mach_msg_size_t nbytes)
{
	return copyio(COPYOUT, user_addr, (char *)(uintptr_t)kernel_addr, nbytes, NULL, 0);
}

int
copyout(const void *kernel_addr, user_addr_t user_addr, vm_size_t nbytes)
{
	return copyio(COPYOUT, user_addr, (char *)(uintptr_t)kernel_addr, nbytes, NULL, 0);
}

int verify_write(const void *source, void *dst, size_t size);
int
verify_write(const void *source, void *dst, size_t size)
{
	int rc;
	disable_preemption();
	rc = _bcopy((const char *)source, (char *)dst, size);
	enable_preemption();
	return rc;
}

kern_return_t
copypv(addr64_t src64, addr64_t snk64, unsigned int size, int which)
{
	if ((which & (cppvPsrc | cppvPsnk)) == 0) {
		panic("copypv: no more than 1 parameter may be virtual");
	}
	int bothphys = (which & (cppvPsrc | cppvPsnk)) == (cppvPsrc | cppvPsnk);
	while (size) {
		unsigned int lop;
		if (bothphys) {
			lop = (unsigned int)(PAGE_SIZE - (snk64 & (PAGE_SIZE - 1)));
			if (lop > (unsigned int)(PAGE_SIZE - (src64 & (PAGE_SIZE - 1)))) {
				lop = (unsigned int)(PAGE_SIZE - (src64 & (PAGE_SIZE - 1)));
			}
		} else if (which & cppvPsrc) {
			lop = (unsigned int)(PAGE_SIZE - (src64 & (PAGE_SIZE - 1)));
		} else {
			lop = (unsigned int)(PAGE_SIZE - (snk64 & (PAGE_SIZE - 1)));
		}
		unsigned int csize = lop < size ? lop : size;
		if (bothphys) {
			bcopy_phys(src64, snk64, csize);
		} else if (copyio_phys(src64, snk64, csize, which)) {
			return KERN_FAILURE;
		}
		size -= csize;
		snk64 += csize;
		src64 += csize;
	}
	return KERN_SUCCESS;
}
