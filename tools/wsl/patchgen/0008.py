#!/usr/bin/env python3
# patches/xnu/0008 (yadokari-xnu で kext を読み込む) を作る。
#   python3 -I tools/wsl/patchgen/0008.py
# yadokari-xnu は KC (kernel collection) を持たないので、本物の Mac の昔の起動の仕方 (boot.efi が /chosen/memory-map の
# Driver-* で kext を渡し、XNU がそれを読み込む) を使う。その道で引っかかる所をここに集める。
import os, sys
sys.path.insert(0, os.path.dirname(__file__))
from common import make_patch

HEADER = """From: yasirot <none@none.com>
Subject: [PATCH 0008] libkern: kext loading for user mode

A user-mode XNU has no kernel collection. Kexts arrive the way boot.efi
handed them over before kernel collections existed: as Driver-* entries
in /chosen/memory-map, read by readBooterExtensions(). When YDK_XNU_USER
is defined:

- OSKext::loadExecutable: the kernel itself loads boot-time kexts (the
  KPI symbol-set kexts of System.kext through loadKernelComponentKexts),
  and the kernel task has no entitlements, so the "collection
  management" entitlement check refused them. Skip the check when the
  caller is the kernel task, or root (kextload sends an mkext through
  kext_request, which already requires the host_priv port).

- OSKext::copyInfo: the kernel is a static image (KCFormatStatic) but
  not inside a kernel collection, so there is no primary KC base
  address. Reporting "OSBundleCacheLoadAddress" for any kext with a load
  address then failed the whole info dictionary, and kextstat (kmutil
  showloaded) listed nothing. Leave that one key out instead.

- Runtime linking (kxld) for kexts that are not prelinked, such as the
  pthread kext built from source and Apple's prebuilt kexts:
  - config/MASTER.x86_64: build kxld (config_kxld). Only yadokari-xnu
    builds use this patch set; the option itself changes no code unless
    a kext is linked at run time.
  - kxld_types.h: accept MH_OBJECT kexts on x86_64 (KXLD_USER_OR_OBJECT).
    The toolchain (ld64.lld) cannot write MH_KEXT_BUNDLE, but it can
    write a relocatable object (ld -r); kxld lays out such objects.
  - kxld_object.c: the running kernel is an MH_DYLIB linked at address 0
    and loaded by the host. Treat it as the kernel, and give its symbols
    the address they have in memory: the header's address plus n_value.
  - Addresses: pointers are kept in "window" form (the address the host
    really mapped, low 44 bits of the real kernel address) and integers,
    Mach-O header addresses included, in the real form. kxld computes in
    the real form throughout (link address, kernel symbols, the kext's
    header), and only the 64-bit absolute pointers it writes into the kext
    (X86_64_RELOC_UNSIGNED) are stored in window form. The kmod_info
    pointer that kxld hands back as an integer is turned into window form.
  - OSKext::initialize: keep the kernel symbol table (keepsyms), which
    kxld reads for every runtime link.
  - kext_alloc.c: kexts are placed within 2 GB below the end of the
    kernel's __TEXT so that rel32 references reach the kernel. In the
    dylib, __DATA and the other segments follow __TEXT, and kexts built
    -static reach kernel data with rel32 too, which overflowed. Measure
    the 2 GB from the end of the whole image instead.
  - kxld_util.c: kxld allocates from KHEAP_DATA_PRIVATE but freed into
    KHEAP_DEFAULT, which zalloc reports as heap confusion (kxld has not
    run in shipping x86_64 kernels for a while). Free into the same heap.

Builds without YDK_XNU_USER are unchanged.

"""

EDITS = {
    "config/MASTER.x86_64": [
        ("""#  LIBKERN_BASE =   [ libkerncpp config_blocks config_kec_fips crypto_sha2 config_img4 ]""",
         """#  LIBKERN_BASE =   [ libkerncpp config_blocks config_kec_fips crypto_sha2 config_img4 config_kxld ]"""),
    ],
    "libkern/libkern/kxld_types.h": [
        ("""#if (!KERNEL || __i386__)
    #define KXLD_USER_OR_OBJECT 1
#endif
""", """#if (!KERNEL || __i386__ || defined(YDK_XNU_USER))
    #define KXLD_USER_OR_OBJECT 1
#endif
"""),
    ],
    "libkern/kxld/kxld_object.c": [
        ("""	case MH_EXECUTE:
		object->is_kernel = TRUE;
		rval = init_from_execute(object);
		require_noerr(rval, finish);
		break;""", """	case MH_EXECUTE:
#if defined(YDK_XNU_USER) && KERNEL
	case MH_DYLIB:  /* yadokari-xnu: the running kernel is a dylib (patch 0008) */
#endif
		object->is_kernel = TRUE;
		rval = init_from_execute(object);
		require_noerr(rval, finish);
		break;"""),
        ("""	require_action(filetype == MH_EXECUTE, finish, rval = KERN_FAILURE;
	    kxld_log(kKxldLogLinking, kKxldLogErr, kKxldLogMalformedMachO
	    "The kernel file is not of type MH_EXECUTE."));""", """#if defined(YDK_XNU_USER) && KERNEL
	require_action(filetype == MH_EXECUTE || filetype == MH_DYLIB, finish, rval = KERN_FAILURE;
	    kxld_log(kKxldLogLinking, kKxldLogErr, kKxldLogMalformedMachO
	    "The kernel file is not of type MH_EXECUTE."));
#else
	require_action(filetype == MH_EXECUTE, finish, rval = KERN_FAILURE;
	    kxld_log(kKxldLogLinking, kKxldLogErr, kKxldLogMalformedMachO
	    "The kernel file is not of type MH_EXECUTE."));
#endif"""),
        ("""	    object->symtab, symtab_hdr, my_file, kernel_linkedit_seg);
	require_noerr(rval, finish);

#if KXLD_USER_OR_OBJECT
	/* Save off the order of section names so that we can lay out kext""", """	    object->symtab, symtab_hdr, my_file, kernel_linkedit_seg);
	require_noerr(rval, finish);

#if defined(YDK_XNU_USER) && KERNEL
	/*
	 * yadokari-xnu (patch 0008): the dylib is linked at 0, so n_value is an offset from the header. Give each
	 * symbol its in-memory address (real form, like the section addresses in the header).
	 */
	if (filetype == MH_DYLIB) {
		KXLDSymtabIterator iter;
		KXLDSym *sym = NULL;
		kxld_addr_t base = (kxld_addr_t)ydk_xnu_addr((unsigned long long)(uintptr_t)my_file);
		kxld_symtab_iterator_init(&iter, object->symtab, kxld_sym_is_defined_locally, FALSE);
		while ((sym = kxld_symtab_iterator_get_next(&iter))) {
			if (!sym->is_absolute) {
				sym->base_addr += base;
				sym->link_addr += base;
			}
		}
	}
#endif

#if KXLD_USER_OR_OBJECT
	/* Save off the order of section names so that we can lay out kext"""),
        ("""		case LC_NOTE:
			/* binary blob of data */
			break;
		case LC_CODE_SIGNATURE:
		case LC_DYLD_INFO:
		case LC_DYLD_INFO_ONLY:
		case LC_FUNCTION_STARTS:
		case LC_DATA_IN_CODE:
		case LC_DYLIB_CODE_SIGN_DRS:
			/* Various metadata that might be stored in the linkedit segment */
			break;""", """		case LC_NOTE:
			/* binary blob of data */
			break;
		case LC_CODE_SIGNATURE:
		case LC_DYLD_INFO:
		case LC_DYLD_INFO_ONLY:
		case LC_FUNCTION_STARTS:
		case LC_DATA_IN_CODE:
		case LC_DYLIB_CODE_SIGN_DRS:
#if defined(YDK_XNU_USER) && KERNEL
		case LC_ID_DYLIB:       /* yadokari-xnu: the running kernel is a dylib (patch 0008) */
#endif
			/* Various metadata that might be stored in the linkedit segment */
			break;"""),
        ("""			/* Don't need to do anything with UNIXTHREAD or MAIN */
			break;
		case LC_CODE_SIGNATURE:""", """			/* Don't need to do anything with UNIXTHREAD or MAIN */
			break;
#if defined(YDK_XNU_USER) && KERNEL
		case LC_DYSYMTAB:
			/*
			 * yadokari-xnu (patch 0008): clang writes LC_DYSYMTAB into every x86_64 object. A kext is compiled
			 * -static, so it has no indirect symbols; the symbol grouping it describes is not needed
			 */
			break;
#endif
		case LC_CODE_SIGNATURE:"""),
        ("""static boolean_t
target_supports_object(const KXLDObject *object)
{
	return object->cputype == CPU_TYPE_I386;
}""", """static boolean_t
target_supports_object(const KXLDObject *object)
{
#if defined(YDK_XNU_USER) && KERNEL
	/* yadokari-xnu: kexts built from source are x86_64 MH_OBJECTs (patch 0008) */
	return object->cputype == CPU_TYPE_I386 || object->cputype == CPU_TYPE_X86_64;
#else
	return object->cputype == CPU_TYPE_I386;
#endif
}"""),
        ("""#include <string.h>
#include <sys/types.h>
""", """#include <string.h>
#include <sys/types.h>
#if defined(YDK_XNU_USER) && KERNEL
#include <stdint.h>
#include <ydk_xnu/window.h>
#endif
"""),
    ],
    "osfmk/kern/kext_alloc.c": [
        ("""	text_end = vm_map_round_page(text->vmaddr + text->vmsize,
	    VM_MAP_PAGE_MASK(kernel_map));""", """	text_end = vm_map_round_page(text->vmaddr + text->vmsize,
	    VM_MAP_PAGE_MASK(kernel_map));
#if defined(YDK_XNU_USER)
	/* yadokari-xnu: kexts reach kernel data (after __TEXT in the dylib) with rel32 as well (patch 0008) */
	text_end = vm_map_round_page(getlastaddr(&_mh_execute_header), VM_MAP_PAGE_MASK(kernel_map));
#endif"""),
    ],
    "libkern/kxld/kxld_reloc.c": [
        ("""		case X86_64_RELOC_UNSIGNED:
			require_action(!pcrel, finish, rval = KERN_FAILURE);

			instr64 += target;
			break;""", """		case X86_64_RELOC_UNSIGNED:
			require_action(!pcrel, finish, rval = KERN_FAILURE);

			instr64 += target;
#if defined(YDK_XNU_USER) && KERNEL
			/* yadokari-xnu: an absolute pointer in kext memory is stored in window form (patch 0008) */
			instr64 = ydk_host_addr(instr64);
#endif
			break;"""),
        ("""#include <AssertMacros.h>

#include "kxld_array.h"
""", """#include <AssertMacros.h>
#if defined(YDK_XNU_USER) && KERNEL
#include <stdint.h>
#include <ydk_xnu/window.h>
#endif

#include "kxld_array.h"
"""),
    ],
    "libkern/kxld/kxld_util.c": [
        ("""#if KERNEL
	kheap_free(KHEAP_DEFAULT, ptr, size);
#else
	free(ptr);
#endif""", """#if KERNEL && defined(YDK_XNU_USER)
	/* yadokari-xnu: free into the heap kxld_alloc used (patch 0008) */
	kheap_free(KHEAP_DATA_PRIVATE, ptr, size);
#elif KERNEL
	kheap_free(KHEAP_DEFAULT, ptr, size);
#else
	free(ptr);
#endif"""),
        ("""#if KERNEL
	kheap_free(KHEAP_DEFAULT, ptr, round_page(size));
#else /* !KERNEL */""", """#if KERNEL && defined(YDK_XNU_USER)
	/* yadokari-xnu: free into the heap kxld_page_alloc_untracked used (patch 0008) */
	kheap_free(KHEAP_DATA_PRIVATE, ptr, round_page(size));
#elif KERNEL
	kheap_free(KHEAP_DEFAULT, ptr, round_page(size));
#else /* !KERNEL */"""),
    ],
    "libkern/c++/OSKext.cpp": [
        ("""	PE_parse_boot_argn("keepsyms", &sKeepSymbols, sizeof(sKeepSymbols));""",
         """	PE_parse_boot_argn("keepsyms", &sKeepSymbols, sizeof(sKeepSymbols));
#if defined(YDK_XNU_USER)
	/* yadokari-xnu: kxld links kexts at run time against the kernel symbol table (patch 0008) */
	sKeepSymbols = true;
#endif"""),
        ("""	/* We've written data & instructions into kernel memory, so flush the data
	 * cache and invalidate the instruction cache.""", """#if defined(YDK_XNU_USER)
	/* yadokari-xnu: kxld stored the kmod_info address as an integer (real form); make it a pointer (patch 0008) */
	kmod_info = (kmod_info_t *)(uintptr_t)ydk_host_addr((unsigned long long)(uintptr_t)kmod_info);
#endif
	/* We've written data & instructions into kernel memory, so flush the data
	 * cache and invalidate the instruction cache."""),
        ("""#include <san/kasan.h>
""", """#include <san/kasan.h>
#if defined(YDK_XNU_USER)
#include <stdint.h>
#include <ydk_xnu/window.h>
#endif
"""),
        ("""	/* <rdar://problem/21444003> all callers must be entitled */
	if (FALSE == IOCurrentTaskHasEntitlement(kOSKextCollectionManagementEntitlement)) {""",
         """	/* <rdar://problem/21444003> all callers must be entitled */
#if defined(YDK_XNU_USER)
	/*
	 * yadokari-xnu (patch 0008): boot-time kexts are loaded by the kernel task, and kextload (an mkext through
	 * kext_request, which already requires the host_priv port) runs as root; neither has entitlements
	 */
	if (current_task() != kernel_task && !kauth_cred_issuser(kauth_cred_get()) &&
	    FALSE == IOCurrentTaskHasEntitlement(kOSKextCollectionManagementEntitlement)) {
#else
	if (FALSE == IOCurrentTaskHasEntitlement(kOSKextCollectionManagementEntitlement)) {
#endif"""),
        ("""				if ((!infoKeys || _OSArrayContainsCString(infoKeys, kOSBundleCacheLoadAddressKey))
				    && loadAddress && loadSize) {""",
         """#if defined(YDK_XNU_USER)
				/* yadokari-xnu: no kernel collection, so no cache base address to report (patch 0008) */
				if ((!infoKeys || _OSArrayContainsCString(infoKeys, kOSBundleCacheLoadAddressKey))
				    && loadAddress && loadSize && PE_get_kc_baseaddress(KCKindPrimary)) {
#else
				if ((!infoKeys || _OSArrayContainsCString(infoKeys, kOSBundleCacheLoadAddressKey))
				    && loadAddress && loadSize) {
#endif"""),
    ],
}

make_patch("0008-libkern-kext-loading-for-user-mode.patch", HEADER, EDITS)
