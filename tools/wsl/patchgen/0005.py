#!/usr/bin/env python3
# patches/xnu/0005 (起動のための近道) を作る。
#   python3 -I tools/wsl/patchgen/0005.py
# 起動 (X1d) を進めるために XNU 側で飛ばす・差し替える所を、YDK_XNU_USER の分岐でここに足していく
# (internal/design/x1-plan.md の「起動の進め方」)。1 か所ずつ、なぜかを HEADER と分岐のコメントに書く。
import os, sys
sys.path.insert(0, os.path.dirname(__file__))
from common import make_patch

HEADER = """From: yasirot <none@none.com>
Subject: [PATCH 0005] i386: boot shortcuts for a user-mode XNU

A user-mode XNU on Windows (YDK_XNU_USER) boots without a real boot loader,
firmware or privileged CPU state. This patch collects the places where the
boot path is skipped or replaced for that case. Builds without YDK_XNU_USER
are unchanged.

- cpuid: XNU knows Intel CPUs up to Ice Lake / Comet Lake and panics with
  "Unsupported CPU" on anything newer (for example Meteor Lake, family 6
  model 170). Report unknown Intel CPUs as Comet Lake, the newest family
  without AVX-512. Feature bits still come from cpuid itself.
- i386_vm_init: vm_kernel_base is the start of __HIB, which is the lowest
  segment of the real kernel. In the dylib, __TEXT (with the Mach-O header)
  comes first and __HIB near the end, so use the header instead.
- pmap: keep the x86 pmap and its page tables (in physical memory, reached
  through physmap), and treat the host's 4KB views of the kernel window as
  the TLB. pmap_enter_options asks the arch layer to install the new entry
  (ydk_pmap_sync), and pmap_flush_tlbs, where every stale translation is
  invalidated, asks it to bring the views in line with the page tables
  instead of flushing hardware TLBs. pmap_cpu_init (CR4, PCID, SMEP/SMAP) is
  skipped. The kernel image and physmap are mapped by the host from the start
  and have no page table entries, so pmap_find_pa returns their static
  physical address (ydk_pmap_static_pa).
- Idle_PTs_release: there are no preallocated boot page tables (vstart's
  Idle_PTs_init does not run), so there is nothing to release.
- kcformat: an x86 kernel that is not a fileset kernel collection reports
  KCFormatDynamic, and kalloc_type_view_parse cannot handle that. The dylib
  is one image that carries its own __kalloc_type / __kalloc_var sections,
  like a static kernelcache, so report KCFormatStatic.
- kalloc: with patch 0001 (no Apple type builtins) every kalloc_type view is
  data-only and goes to the data heaps, so no fixed or variable views are
  left to sort into type zones. The iterator code asserts at least one view;
  return early when there are none. The variable heaps are still created.
- DBLMAP / LDTALIAS: the KPTI double map of descriptor tables and trampolines
  is set up in vstart (doublemap_init), which does not run. No hardware reads
  these descriptors, so the aliases are the addresses themselves.
- machine_init: there is no EFI runtime (efi_init is skipped) and no local
  APIC (smp_init skips i386_smp_init but still sets up the CPU topology and
  cross-CPU calls).
- pmap_lowmem_finalize: the kernel image has no page table entries (the host
  maps it), so do not rewrite text PTEs or coalesce them into large pages.
- Context switch: per-CPU data is not reached through %gs (patch 0002 uses a
  Windows TLS slot). call_continuation asks the arch layer for the CPU data
  (ydk_cpu_data, which keeps the callee-saved registers), and
  act_machine_switch_pcb does not touch segment registers or swapgs, which
  belong to the host. The arch layer replaces cswitch.s.
- trust caches: there are no kexts, so no AppleImage4 / AMFI interface.
  Run without trust caches (queries find nothing) instead of panicking.
  The same when Apple's AppleImage4.kext is loaded but the AMFI
  interface (the arch layer's) has no trust cache functions.
- IOKit: there is no platform kext (AppleACPIPlatform), so the only match
  for the platform device is IOPanicPlatform. Add a personality for the
  generic IOPlatformExpert with a higher probe score.
- pal_hlt / pal_sti / pal_cli: interrupts are a virtual flag, and halting
  waits on the host until the next timer deadline or a wake-up, then
  delivers the due timer interrupt (arch layer).
- IOKitInitializeTime: there are no RTC / NVRAM drivers, so do not wait 30
  seconds for each.
- pthread_init: the pthread kext is not loaded yet; warn instead of
  panicking (processes that do not create threads still run).
- libsa: the dylib has no __PRELINK_INFO section, so getsectbynamefromheader
  returns NULL; treat that like an empty section (no prelinked kexts).
- commpage_allocate: vm_protect (like every vm_map_protect) drops the write
  bit from the kernel PTEs and relies on the next write fault to add it back.
  The timer interrupt updates mach_approximate_time in the commpage, and
  here interrupts are delivered at the points where they are re-enabled, so
  that first write can come from interrupt context, where a page fault
  panics. Touch each page with a write right after vm_protect, in thread
  context.
- bsd_init: register the arch layer's root file system right after
  vfsinit. There are no disk file systems in the kernel and no kexts, so
  the root is an in-memory file system that the arch layer fills from the
  RAM disk (md0, from the RAMDisk entry in /chosen/memory-map). vfs_fsadd
  must run after vfsinit (the vnode operation offsets) and before setconf
  and vfs_mountroot, and no arch-layer hook runs in between.
- locore.s: thread_exception_return and thread_bootstrap_return (the way
  back to user mode) jump to the arch layer instead of return_from_trap.
  User mode runs in a host process; the arch layer resumes it with the
  thread's saved state and parks the kernel thread until the next trap.
- IOService::setRootMedia / publishHiddenMedia: the IOBlockStorageDriver and
  IOMedia classes come from the IOStorageFamily kext, which is not here.
  Without them there is no block storage driver above the root and no media
  to publish, so look for none instead of asserting.
- pmap_destroy / machine_thread_destroy: tell the arch layer, which ends the
  host process (ydkproc) holding the pmap's user mappings, or the host
  thread that ran the thread's user mode.
- kmoutput: the console tty is CS8, but every output byte was cut to 7
  bits, which breaks UTF-8 on the host terminal. Keep the 8th bit when the
  tty is set to 8-bit characters.
- proc_reg.h: control registers (CR0, CR3, CR4, clts) and MSRs belong to
  the host. Each access trapped to the host's emulation, several per
  context switch (about 0.4 ms of every user-mode round trip). Keep shadow
  values in the arch layer instead. pmCPU.c: machine_idle triggered a
  software timer interrupt (int $0xdd) through the local APIC; deliver the
  due timers directly.
- PEGetUTCTimeOfDay: the time of day comes from the RTC
  driver of the platform kext, which is not here, so the generic platform
  expert answered 0 (1970). Ask the arch layer, which asks the host.
- cs_invalid_page: the host rewrites syscall and %gs instructions in the
  pages it serves, so signed pages never validate. Keep the process valid
  instead of killing it (launchd's EndpointSecurity boot task was killed
  with OS_REASON_CODESIGNING) or dropping CS_VALID.
- IOPlatformExpert::start: no NVRAM driver ever calls registerNVRAMController,
  which is where hw.osenvironment is unblocked; launchd blocked on it at boot.
  Unblock it when the generic platform expert starts.
  Also publish the IODTNVRAM made from /options (IODTPlatformExpert does
  this on Intel Macs), so that NVRAM users such as kmutil find it.
- IOPlatformExpert names: for the same reason, hw.machine, hw.model,
  hw.target and hw.product failed with EINVAL (uname printed an error).
  Answer like an Intel Mac: "x86_64", the device tree root's "model", and
  its "bridge-model".

"""

EDITS = {
    "bsd/kern/kern_cs.c": [
        ("""	p = current_proc();

	if (verbose) {
		printf("CODE SIGNING: cs_invalid_page(0x%llx): p=%d[%s]\\n",
		    vaddr, proc_getpid(p), p->p_comm);
	}
""", """	p = current_proc();

#if defined(YDK_XNU_USER)
	/*
	 * yadokari-xnu: the host rewrites syscall and %gs instructions in every page it serves (the CPU cannot run
	 * them as they are), so pages of signed binaries always fail validation. The difference is only the host's
	 * deliberate patch; treat the file's signature as valid: do not kill (CS_KILL), deny (CS_HARD) or drop
	 * CS_VALID, which would also lose entitlements.
	 */
	(void)verbose;
	(void)send_kill;
	(void)retval;
	(void)flags;
	if (cs_killed) {
		*cs_killed = FALSE;
	}
	return 0;
#endif

	if (verbose) {
		printf("CODE SIGNING: cs_invalid_page(0x%llx): p=%d[%s]\\n",
		    vaddr, proc_getpid(p), p->p_comm);
	}
"""),
    ],
    "iokit/Kernel/IOStartIOKit.cpp": [
        ("""	IOService::waitForService(
		IOService::resourceMatching("IORTC"), &t );
#if defined(__i386__) || defined(__x86_64__)
	IOService::waitForService(
		IOService::resourceMatching("IONVRAM"), &t );
#endif
""", """#if !defined(YDK_XNU_USER)
	/* yadokari-xnu: there are no RTC / NVRAM drivers; do not wait 30 seconds for each */
	IOService::waitForService(
		IOService::resourceMatching("IORTC"), &t );
#if defined(__i386__) || defined(__x86_64__)
	IOService::waitForService(
		IOService::resourceMatching("IONVRAM"), &t );
#endif
#endif
"""),
    ],
    "bsd/pthread/pthread_shims.c": [
        ("""	if (!pthread_functions) {
		panic("pthread kernel extension not loaded (function table is NULL).");
	}
	pthread_functions->pthread_init();
""", """	if (!pthread_functions) {
#if defined(YDK_XNU_USER)
		/* yadokari-xnu: no pthread kext yet; processes that do not create threads still run */
		printf("pthread kernel extension not loaded; thread support is unavailable\\n");
		return;
#else
		panic("pthread kernel extension not loaded (function table is NULL).");
#endif
	}
	pthread_functions->pthread_init();
"""),
    ],
    "osfmk/i386/pal_native.h": [
        ("""#define pal_hlt()                       __asm__ volatile ("sti; hlt")
#define pal_sti()                       __asm__ volatile ("sti")
#define pal_cli()                       __asm__ volatile ("cli")
""", """#if defined(YDK_XNU_USER)
/*
 * yadokari-xnu: interrupts are a virtual flag, and halting waits on the host until the next timer deadline or a
 * wake-up, then delivers the due timer interrupt (src/xnu-arch/idle_ydk.c)
 */
extern void ydk_cpu_halt(void);
extern void ydk_pal_sti(void);
extern void ydk_pal_cli(void);
#define pal_hlt()                       ydk_cpu_halt()
#define pal_sti()                       ydk_pal_sti()
#define pal_cli()                       ydk_pal_cli()
#else
#define pal_hlt()                       __asm__ volatile ("sti; hlt")
#define pal_sti()                       __asm__ volatile ("sti")
#define pal_cli()                       __asm__ volatile ("cli")
#endif
"""),
    ],
    "iokit/KernelConfigTables.cpp": [
        ("""const char * gIOKernelConfigTables =
    "("
    "   {"
    "     'IOClass'         = IOPanicPlatform;"
    "     'IOProviderClass' = IOPlatformExpertDevice;"
    "     'IOProbeScore'    = 0:32;"
    "   },"
""", """const char * gIOKernelConfigTables =
    "("
#if defined(YDK_XNU_USER)
    /* yadokari-xnu: no platform kext (AppleACPIPlatform); use the generic platform expert */
    "   {"
    "     'IOClass'         = IOPlatformExpert;"
    "     'IOProviderClass' = IOPlatformExpertDevice;"
    "     'IOProbeScore'    = 1000:32;"
    "   },"
#endif
    "   {"
    "     'IOClass'         = IOPanicPlatform;"
    "     'IOProviderClass' = IOPlatformExpertDevice;"
    "     'IOProbeScore'    = 0:32;"
    "   },"
"""),
    ],
    "bsd/kern/kern_trustcache.c": [
        ("""	/* Image4 interface needs to be available */
	if (img4if == NULL) {
		panic("image4 interface not available");
	}

	/* AMFI interface needs to be available */
	if (amfi == NULL) {
		panic("amfi interface not available");
	} else if (amfi->TrustCache.version < 2) {
		panic("amfi interface is stale: %u", amfi->TrustCache.version);
	}

	trustCacheInitializeRuntime(
		trust_cache_rt,
		trust_cache_mut_rt,
		allow_second_static_cache,
		allow_engineering_caches,
		allow_legacy_caches,""", """#if defined(YDK_XNU_USER)
	/*
	 * yadokari-xnu: no kexts, so no AppleImage4 / AMFI interface; run without trust caches. The arch layer's AMFI
	 * table has no TrustCache functions (version 0), also when Apple's AppleImage4.kext registered img4if
	 */
	if (img4if == NULL || amfi == NULL || amfi->TrustCache.version < 2) {
		printf("trust cache: no image4 / AMFI interface; trust caches are disabled\\n");
		lck_rw_init(&trust_cache_rt_lock, &trust_cache_lck_grp, 0);
		trust_cache_rt = NULL;
		return;
	}
#endif
	/* Image4 interface needs to be available */
	if (img4if == NULL) {
		panic("image4 interface not available");
	}

	/* AMFI interface needs to be available */
	if (amfi == NULL) {
		panic("amfi interface not available");
	} else if (amfi->TrustCache.version < 2) {
		panic("amfi interface is stale: %u", amfi->TrustCache.version);
	}

	trustCacheInitializeRuntime(
		trust_cache_rt,
		trust_cache_mut_rt,
		allow_second_static_cache,
		allow_engineering_caches,
		allow_legacy_caches,"""),
        ("""	/* Lock the runtime as shared */
	lck_rw_lock_shared(&trust_cache_rt_lock);

	TCReturn_t tc_ret = amfi->TrustCache.query(""", """#if defined(YDK_XNU_USER)
	if (trust_cache_rt == NULL) {
		return KERN_NOT_FOUND;
	}
#endif
	/* Lock the runtime as shared */
	lck_rw_lock_shared(&trust_cache_rt_lock);

	TCReturn_t tc_ret = amfi->TrustCache.query("""),
        ("""	/* Lock the runtime as shared */
	lck_rw_lock_shared(&trust_cache_rt_lock);

	TCReturn_t tc_ret = amfi->TrustCache.checkRuntimeForUUID(""", """#if defined(YDK_XNU_USER)
	if (trust_cache_rt == NULL) {
		return KERN_NOT_FOUND;
	}
#endif
	/* Lock the runtime as shared */
	lck_rw_lock_shared(&trust_cache_rt_lock);

	TCReturn_t tc_ret = amfi->TrustCache.checkRuntimeForUUID("""),
    ],
    "libsa/bootstrap.cpp": [
        ("""	prelinkInfoSect = getsectbynamefromheader(mh, kPrelinkInfoSegment, kPrelinkInfoSection);
	if (prelinkInfoSect->size) {""", """	prelinkInfoSect = getsectbynamefromheader(mh, kPrelinkInfoSegment, kPrelinkInfoSection);
#if defined(YDK_XNU_USER)
	/* yadokari-xnu: the dylib has no __PRELINK_INFO section at all (no prelinked kexts) */
	if (prelinkInfoSect && prelinkInfoSect->size) {
#else
	if (prelinkInfoSect->size) {
#endif"""),
    ],
    "osfmk/x86_64/machine_routines_asm.s": [
        ("""	movq	%gs:CPU_KERNEL_STACK,%rsp	/* set the stack */
""", """#if defined(YDK_XNU_USER)
	/* yadokari-xnu: per-CPU data is not at %gs; the stack range is the same thread's */
	call	EXT(ydk_cpu_data)
	movq	CPU_KERNEL_STACK(%rax),%rsp
	/*
	 * cpu_kernel_stack is an integer written by C. With the arch layer's compiler pass (tools/wsl/winpass) integer
	 * kernel addresses have the real upper bits; the host address is the low 44 bits
	 */
	movabsq	$0x00000FFFFFFFFFFF, %rax
	andq	%rax, %rsp
#else
	movq	%gs:CPU_KERNEL_STACK,%rsp	/* set the stack */
#endif
"""),
        ("""	call	*%rcx				/* call continuation */
	movq	%gs:CPU_ACTIVE_THREAD,%rdi
""", """	call	*%rcx				/* call continuation */
#if defined(YDK_XNU_USER)
	call	EXT(ydk_cpu_data)
	movq	CPU_ACTIVE_THREAD(%rax),%rdi
#else
	movq	%gs:CPU_ACTIVE_THREAD,%rdi
#endif
"""),
    ],
    "osfmk/i386/pcb_native.c": [
        ("""	pcb_t   pcb = THREAD_TO_PCB(thread);

#if HYPERVISOR
	if (thread->hv_thread_target) {
		hv_callbacks.thread_destroy(thread->hv_thread_target);""", """	pcb_t   pcb = THREAD_TO_PCB(thread);

#if defined(YDK_XNU_USER)
	/* yadokari-xnu: end the host thread that ran this thread's user mode, if any */
	extern void ydk_thread_destroyed(thread_t);
	ydk_thread_destroyed(thread);
#endif

#if HYPERVISOR
	if (thread->hv_thread_target) {
		hv_callbacks.thread_destroy(thread->hv_thread_target);"""),
        ("""	assert(ml_get_interrupts_enabled() == FALSE);
#ifdef  DIRECTION_FLAG_DEBUG
	if (x86_get_flags() & EFL_DF) {
		panic("Direction flag detected: 0x%lx", x86_get_flags());
	}
#endif

	/*
	 * Clear segment state
	 * unconditionally for DS/ES/FS but more carefully for GS whose
	 * cached state we track.
	 */
	set_ds(NULL_SEG);
	set_es(NULL_SEG);
	set_fs(NULL_SEG);

	if (get_gs() != NULL_SEG) {
		swapgs();               /* switch to user's GS context */
		set_gs(NULL_SEG);
		swapgs();               /* and back to kernel */

		/* record the active machine state lost */
		cdp->cpu_uber.cu_user_gs_base = 0;
	}
""", """	assert(ml_get_interrupts_enabled() == FALSE);
#if defined(DIRECTION_FLAG_DEBUG) && !defined(YDK_XNU_USER)
	if (x86_get_flags() & EFL_DF) {
		panic("Direction flag detected: 0x%lx", x86_get_flags());
	}
#endif

#if !defined(YDK_XNU_USER)
	/* yadokari-xnu: segment registers and swapgs belong to the host */
	/*
	 * Clear segment state
	 * unconditionally for DS/ES/FS but more carefully for GS whose
	 * cached state we track.
	 */
	set_ds(NULL_SEG);
	set_es(NULL_SEG);
	set_fs(NULL_SEG);

	if (get_gs() != NULL_SEG) {
		swapgs();               /* switch to user's GS context */
		set_gs(NULL_SEG);
		swapgs();               /* and back to kernel */

		/* record the active machine state lost */
		cdp->cpu_uber.cu_user_gs_base = 0;
	}
#endif
"""),
    ],
    "osfmk/i386/AT386/model_dep.c": [
        ("""	/*
	 * Initialize EFI runtime services.
	 */
	efi_init();
""", """	/*
	 * Initialize EFI runtime services.
	 */
#if !defined(YDK_XNU_USER)
	/* yadokari-xnu: there is no EFI runtime */
	efi_init();
#endif
"""),
    ],
    "osfmk/i386/mp.c": [
        ("""	if (!i386_smp_init(LAPIC_NMI_INTERRUPT, NMIInterruptHandler,
	    LAPIC_VECTOR(INTERPROCESSOR), cpu_signal_handler)) {
		return;
	}
""", """#if !defined(YDK_XNU_USER)
	/* yadokari-xnu: there is no local APIC; cross-CPU signals go through the host */
	if (!i386_smp_init(LAPIC_NMI_INTERRUPT, NMIInterruptHandler,
	    LAPIC_VECTOR(INTERPROCESSOR), cpu_signal_handler)) {
		return;
	}
#endif
"""),
    ],
    "osfmk/kern/kalloc.c": [
        ("""	kt_count = kalloc_type_view_parse(KTV_FIXED);
	assert(kt_count < KALLOC_TYPE_SIZE_MASK);
""", """	kt_count = kalloc_type_view_parse(KTV_FIXED);
	assert(kt_count < KALLOC_TYPE_SIZE_MASK);
#if defined(YDK_XNU_USER)
	/* yadokari-xnu: with patch 0001 every view is data-only and already redirected */
	if (kt_count == 0) {
		return;
	}
#endif
"""),
        ("""	kt_count = kalloc_type_view_parse(KTV_VAR);
	assert(kt_count < UINT32_MAX);
""", """	kt_count = kalloc_type_view_parse(KTV_VAR);
	assert(kt_count < UINT32_MAX);
#if defined(YDK_XNU_USER)
	/* yadokari-xnu: with patch 0001 every view is data-only and already redirected; the heaps exist */
	if (kt_count == 0) {
		return;
	}
#endif
"""),
    ],
    "pexpert/gen/kcformat.c": [
        ("""#else
			*type = KCFormatDynamic;
#endif""", """#elif defined(YDK_XNU_USER)
			/* yadokari-xnu: one image with its own __kalloc_type sections, like a static kernelcache */
			*type = KCFormatStatic;
#else
			*type = KCFormatDynamic;
#endif"""),
    ],
    "osfmk/i386/pmap.h": [
        ("""DBLMAP_CHECK(uintptr_t x)
{
	uint64_t dbladdr = (uint64_t)x + dblmap_dist;
""", """DBLMAP_CHECK(uintptr_t x)
{
#if defined(YDK_XNU_USER)
	/* yadokari-xnu: no double map (doublemap_init does not run); no hardware reads the aliases */
	if (dblmap_max == 0) {
		return (uint64_t)x;
	}
#endif
	uint64_t dbladdr = (uint64_t)x + dblmap_dist;
"""),
        ("""LDTALIAS_CHECK(uintptr_t x)
{
	uint64_t dbladdr = (uint64_t)x + ldt_alias_offset;
""", """LDTALIAS_CHECK(uintptr_t x)
{
#if defined(YDK_XNU_USER)
	/* yadokari-xnu: no double map (doublemap_init does not run) */
	if (dblmap_max == 0) {
		return (uint64_t)x;
	}
#endif
	uint64_t dbladdr = (uint64_t)x + ldt_alias_offset;
"""),
    ],
    "osfmk/i386/i386_init.c": [
        ("""	/*
	 * Align start to the next large page boundary
	 */
	start = ((start + I386_LPGMASK) & ~I386_LPGMASK);
""", """#if defined(YDK_XNU_USER)
	/* yadokari-xnu: Idle_PTs_init does not run, so there are no boot page tables to release */
	if (start <= end) {
		return;
	}
#endif
	/*
	 * Align start to the next large page boundary
	 */
	start = ((start + I386_LPGMASK) & ~I386_LPGMASK);
"""),
    ],
    "osfmk/i386/i386_vm_init.c": [
        ("""	vm_kernel_base  = sHIB;
""", """	vm_kernel_base  = sHIB;
#if defined(YDK_XNU_USER)
	/* yadokari-xnu: the dylib starts with __TEXT and the Mach-O header; __HIB is near the end */
	vm_kernel_base = (vm_offset_t)&_mh_execute_header;
#endif
"""),
    ],
    "osfmk/x86_64/pmap.c": [
        ("""	if (c == 0) {
		/*
		 * If some cpu is not using the physical pmap pointer that it""", """	if (c == 0) {
#if defined(YDK_XNU_USER)
		/* yadokari-xnu: end the host process (ydkproc) that held this pmap's mappings, if any */
		extern void ydk_pmap_destroyed(pmap_t);
		ydk_pmap_destroyed(p);
#endif
		/*
		 * If some cpu is not using the physical pmap pointer that it"""),
        ("""		kprintf("Kernel text %p-%p to be write-protected\\n",
		    (void *) stext, (void *) etext);
	}

	spl = splhigh();
""", """		kprintf("Kernel text %p-%p to be write-protected\\n",
		    (void *) stext, (void *) etext);
	}

#if defined(YDK_XNU_USER)
	/* yadokari-xnu: the image has no page table entries; the host owns its protection */
	if (stext != 0) {
		return;
	}
#endif
	spl = splhigh();
"""),
        ("""	lck_rw_init(&kernel_pmap->pmap_rwl, &pmap_lck_grp, &pmap_lck_rw_attr);

	pmap_cpu_init();
""", """	lck_rw_init(&kernel_pmap->pmap_rwl, &pmap_lck_grp, &pmap_lck_rw_attr);

#if !defined(YDK_XNU_USER)
	/* yadokari-xnu: CR4, PCID, SMEP and SMAP belong to the host */
	pmap_cpu_init();
#endif
"""),
        ("""	assert(((endv | startv) & PAGE_MASK) == 0);
""", """	assert(((endv | startv) & PAGE_MASK) == 0);

#if defined(YDK_XNU_USER)
	/* yadokari-xnu: the host views are the TLB; bring them in line with the page tables, no hardware flush */
	ydk_pmap_sync(pmap, startv, endv);
	return;
#endif
"""),
        ("""void
pmap_flush_tlbs(pmap_t  pmap, vm_map_offset_t startv, vm_map_offset_t endv, int options, pmap_flush_context *pfc)
{""", """#if defined(YDK_XNU_USER)
extern void ydk_pmap_sync(pmap_t pmap, vm_map_offset_t start, vm_map_offset_t end);
#endif
void
pmap_flush_tlbs(pmap_t  pmap, vm_map_offset_t startv, vm_map_offset_t endv, int options, pmap_flush_context *pfc)
{"""),
    ],
    "osfmk/i386/pmap_x86_common.c": [
        ("""	PMAP_TRACE(PMAP_CODE(PMAP__ENTER) | DBG_FUNC_END, kr);
	return kr;
}
""", """#if defined(YDK_XNU_USER)
	/* yadokari-xnu: install the new entry in the host view (the "TLB fill") */
	if (kr == KERN_SUCCESS) {
		ydk_pmap_sync(pmap, vaddr, vaddr + (superpage ? SUPERPAGE_SIZE : PAGE_SIZE));
	}
#endif
	PMAP_TRACE(PMAP_CODE(PMAP__ENTER) | DBG_FUNC_END, kr);
	return kr;
}
"""),
        ("""	pmap_paddr_t    pa = 0;

	is_ept = is_ept_pmap(pmap);

	if ((pmap != kernel_pmap) && not_in_kdp) {""", """	pmap_paddr_t    pa = 0;

#if defined(YDK_XNU_USER)
	/* yadokari-xnu: the image and physmap have no page table entries */
	if (pmap == kernel_pmap && (pa = ydk_pmap_static_pa(va)) != 0) {
		return pa;
	}
#endif
	is_ept = is_ept_pmap(pmap);

	if ((pmap != kernel_pmap) && not_in_kdp) {"""),
        ("""pmap_paddr_t
pmap_find_pa(pmap_t pmap, addr64_t va)
{""", """#if defined(YDK_XNU_USER)
extern void ydk_pmap_sync(pmap_t pmap, vm_map_offset_t start, vm_map_offset_t end);
extern pmap_paddr_t ydk_pmap_static_pa(addr64_t va);
#endif
pmap_paddr_t
pmap_find_pa(pmap_t pmap, addr64_t va)
{"""),
    ],
    "osfmk/i386/commpage/commpage.c": [
        ("""	kr = vm_protect(kernel_map, kernel_addr, area_used, FALSE, VM_PROT_READ | VM_PROT_WRITE);
	assert(kr == KERN_SUCCESS);
""", """	kr = vm_protect(kernel_map, kernel_addr, area_used, FALSE, VM_PROT_READ | VM_PROT_WRITE);
	assert(kr == KERN_SUCCESS);
#if defined(YDK_XNU_USER)
	/*
	 * yadokari-xnu: vm_protect dropped the write bit from the kernel PTEs; take the write fault now, in thread
	 * context, rather than in the timer interrupt that updates mach_approximate_time here
	 */
	for (size_t off = 0; off < area_used; off += PAGE_SIZE) {
		volatile char *p = (volatile char *)(uintptr_t)(kernel_addr + off);
		*p = *p;
	}
#endif
"""),
    ],
    "osfmk/x86_64/locore.s": [
        ("""#if TERI
.globl	EXT(thread_exception_return_internal)
#else
.globl	EXT(thread_exception_return)
#endif
.globl	EXT(thread_bootstrap_return)
LEXT(thread_bootstrap_return)
""", """#if defined(YDK_XNU_USER)
/*
 * yadokari-xnu: user mode runs in a host process (ydkproc). Returning to user hands the thread's saved state
 * to the arch layer, which resumes the host thread and parks this one until the next trap.
 */
.globl	EXT(thread_exception_return)
LEXT(thread_exception_return)
	jmp	EXT(ydk_thread_exception_return)
.globl	EXT(thread_bootstrap_return)
LEXT(thread_bootstrap_return)
	jmp	EXT(ydk_thread_bootstrap_return)
#else
#if TERI
.globl	EXT(thread_exception_return_internal)
#else
.globl	EXT(thread_exception_return)
#endif
.globl	EXT(thread_bootstrap_return)
LEXT(thread_bootstrap_return)
"""),
        ("""	cli
	xorl	%ecx, %ecx		/* don't check if we're in the PFZ */
	jmp	EXT(return_from_trap)
""", """	cli
	xorl	%ecx, %ecx		/* don't check if we're in the PFZ */
	jmp	EXT(return_from_trap)
#endif /* YDK_XNU_USER */
"""),
    ],
    "iokit/Kernel/IOPlatformExpert.cpp": [
        ("""	PE_parse_boot_argn("enforce_platform_action_safety", &gEnforcePlatformActionSafety,
	    sizeof(gEnforcePlatformActionSafety));

	return configure(provider);
}""", """	PE_parse_boot_argn("enforce_platform_action_safety", &gEnforcePlatformActionSafety,
	    sizeof(gEnforcePlatformActionSafety));

#if defined(YDK_XNU_USER)
	/*
	 * yadokari-xnu: there is no NVRAM driver (AppleEFINVRAM), so registerNVRAMController never runs and the
	 * hw.osenvironment sysctl would wait forever on DEVELOPMENT kernels (launchd reads it at boot)
	 */
	sysctl_unblock_osenvironment();
	/* publish the IODTNVRAM made from the device tree's /options (an in-memory NVRAM; kmutil needs one) */
	publishNVRAM();
#endif
	return configure(provider);
}"""),
        ("""bool
IOPlatformExpert::getMachineName( char * /*name*/, int /*maxLength*/)
{
	return false;
}

bool
IOPlatformExpert::getModelName( char * /*name*/, int /*maxLength*/)
{
	return false;
}

bool
IOPlatformExpert::getTargetName( char * /*name*/, int /*maxLength*/)
{
	return false;
}

bool
IOPlatformExpert::getProductName( char * /*name*/, int /*maxLength*/)
{
	return false;
}""", """#if defined(YDK_XNU_USER)
/*
 * yadokari-xnu: no platform kext (AppleACPIPlatform) here, so the generic platform expert answers the way an
 * Intel Mac does: hw.machine is "x86_64", hw.model and hw.product are the device tree root's "model", and
 * hw.target is its "bridge-model" (empty without a bridge), as IODTPlatformExpert does on x86_64.
 */
static bool
ydk_root_string(IOService *provider, const char *key, char *name, int maxLength)
{
	OSData *prop = provider ? OSDynamicCast(OSData, provider->getProperty(key)) : NULL;
	if (prop == NULL || prop->getLength() == 0 || maxLength <= 0) {
		return false;
	}
	strlcpy(name, (const char *) prop->getBytesNoCopy(), maxLength);
	return true;
}

bool
IOPlatformExpert::getMachineName( char * name, int maxLength)
{
	strlcpy(name, "x86_64", maxLength);
	return true;
}

bool
IOPlatformExpert::getModelName( char * name, int maxLength)
{
	return ydk_root_string(getProvider(), "model", name, maxLength);
}

bool
IOPlatformExpert::getTargetName( char * name, int maxLength)
{
	if (!ydk_root_string(getProvider(), "bridge-model", name, maxLength) && maxLength > 0) {
		name[0] = 0;
	}
	return true;
}

bool
IOPlatformExpert::getProductName( char * name, int maxLength)
{
	return getModelName(name, maxLength);
}
#else
bool
IOPlatformExpert::getMachineName( char * /*name*/, int /*maxLength*/)
{
	return false;
}

bool
IOPlatformExpert::getModelName( char * /*name*/, int /*maxLength*/)
{
	return false;
}

bool
IOPlatformExpert::getTargetName( char * /*name*/, int /*maxLength*/)
{
	return false;
}

bool
IOPlatformExpert::getProductName( char * /*name*/, int /*maxLength*/)
{
	return false;
}
#endif"""),
        ("""void
PEGetUTCTimeOfDay(clock_sec_t * secs, clock_usec_t * usecs)
{
	clock_nsec_t    nsecs = 0;

	*secs = 0;
	if (gIOPlatform) {
		gIOPlatform->getUTCTimeOfDay(secs, &nsecs);
	}
""", """#if defined(YDK_XNU_USER)
/* yadokari-xnu: no RTC driver (platform kext); the arch layer gives the host's time of day */
extern "C" void ydk_utc_time(clock_sec_t *secs, clock_nsec_t *nsecs);
#endif

void
PEGetUTCTimeOfDay(clock_sec_t * secs, clock_usec_t * usecs)
{
	clock_nsec_t    nsecs = 0;

	*secs = 0;
#if defined(YDK_XNU_USER)
	/* also before the platform expert has started (IOKitInitializeTime does not wait for IORTC here) */
	ydk_utc_time(secs, &nsecs);
#else
	if (gIOPlatform) {
		gIOPlatform->getUTCTimeOfDay(secs, &nsecs);
	}
#endif
"""),
    ],
    "iokit/Kernel/IOService.cpp": [
        ("""	iomediaClass = OSMetaClass::getMetaClassWithName(gIOMediaKey);
	assert(iomediaClass);
""", """	iomediaClass = OSMetaClass::getMetaClassWithName(gIOMediaKey);
#if !defined(YDK_XNU_USER)
	assert(iomediaClass);
#endif
"""),
        ("""	if (wasHiding) {
		iomediaClass->applyToInstances(publishHiddenMediaApplier, &ctx);""", """#if defined(YDK_XNU_USER)
	/* yadokari-xnu: no IOStorageFamily kext, so no IOMedia class and no media to publish */
	if (wasHiding && iomediaClass) {
#else
	if (wasHiding) {
#endif
		iomediaClass->applyToInstances(publishHiddenMediaApplier, &ctx);"""),
        ("""	ioblockstoragedriverClass = OSMetaClass::getMetaClassWithName(gIOBlockStorageDriverKey);
	assert(ioblockstoragedriverClass);
""", """	ioblockstoragedriverClass = OSMetaClass::getMetaClassWithName(gIOBlockStorageDriverKey);
#if defined(YDK_XNU_USER)
	/* yadokari-xnu: no IOStorageFamily kext, so no block storage driver; the root is a RAM disk or the host */
	if (!ioblockstoragedriverClass) {
		root = NULL;
	}
#else
	assert(ioblockstoragedriverClass);
#endif
"""),
    ],
    "bsd/kern/bsd_init.c": [
        ("""	bsd_init_kprintf("calling vfsinit\\n");
	vfsinit();
""", """	bsd_init_kprintf("calling vfsinit\\n");
	vfsinit();
#if defined(YDK_XNU_USER)
	/* yadokari-xnu: the arch layer's root file system (no disk file systems or kexts here) */
	{
		extern void ydk_vfs_register(void);
		ydk_vfs_register();
	}
#endif
"""),
    ],
    "bsd/dev/i386/km.c": [
        ("""			/* output the buffer one charatcer at a time */
			*cp = *cp & 0x7f;
""", """			/* output the buffer one charatcer at a time */
#if defined(YDK_XNU_USER)
			/* yadokari-xnu: the host terminal shows UTF-8; keep the 8th bit on an 8-bit tty */
			if ((tp->t_cflag & CSIZE) != CS8) {
				*cp = *cp & 0x7f;
			}
#else
			*cp = *cp & 0x7f;
#endif
"""),
    ],
    "osfmk/i386/proc_reg.h": [
        ("""static inline uintptr_t
get_cr0(void)
""", """#if defined(YDK_XNU_USER)
/*
 * yadokari-xnu: control registers and MSRs belong to the host. Keep shadow values in the arch layer (cpu_ydk.c)
 * instead of executing the privileged instructions, each of which would trap to the host's emulation (several
 * per context switch). The shadows are per CPU: ydk_cr_shadow() returns the current CPU's CR0, CR3, CR4.
 */
extern uintptr_t *ydk_cr_shadow(void);
#define ydk_cr0 (ydk_cr_shadow()[0])
#define ydk_cr3 (ydk_cr_shadow()[1])
#define ydk_cr4 (ydk_cr_shadow()[2])
extern uint64_t ydk_rdmsr64(uint32_t msr);
extern void ydk_wrmsr64(uint32_t msr, uint64_t val);
#endif

static inline uintptr_t
get_cr0(void)
"""),
        ("""static inline uintptr_t
get_cr0(void)
{
	uintptr_t cr0;
	__asm__ volatile ("mov %%cr0, %0" : "=r" (cr0));
	return cr0;
}
""", """static inline uintptr_t
get_cr0(void)
{
#if defined(YDK_XNU_USER)
	return ydk_cr0;
#else
	uintptr_t cr0;
	__asm__ volatile ("mov %%cr0, %0" : "=r" (cr0));
	return cr0;
#endif
}
"""),
        ("""static inline void
set_cr0(uintptr_t value)
{
	__asm__ volatile ("mov %0, %%cr0" : : "r" (value));
}
""", """static inline void
set_cr0(uintptr_t value)
{
#if defined(YDK_XNU_USER)
	ydk_cr0 = value;
#else
	__asm__ volatile ("mov %0, %%cr0" : : "r" (value));
#endif
}
"""),
        ("""static inline uintptr_t
get_cr3_raw(void)
{
	uintptr_t cr3;
	__asm__ volatile ("mov %%cr3, %0" : "=r" (cr3));
	return cr3;
}
""", """static inline uintptr_t
get_cr3_raw(void)
{
#if defined(YDK_XNU_USER)
	return ydk_cr3;
#else
	uintptr_t cr3;
	__asm__ volatile ("mov %%cr3, %0" : "=r" (cr3));
	return cr3;
#endif
}
"""),
        ("""static inline void
set_cr3_raw(uintptr_t value)
{
	__asm__ volatile ("mov %0, %%cr3" : : "r" (value));
}
""", """static inline void
set_cr3_raw(uintptr_t value)
{
#if defined(YDK_XNU_USER)
	ydk_cr3 = value;
#else
	__asm__ volatile ("mov %0, %%cr3" : : "r" (value));
#endif
}
"""),
        ("""static inline uintptr_t
get_cr3_base(void)
{
	uintptr_t cr3;
	__asm__ volatile ("mov %%cr3, %0" : "=r" (cr3));
	return cr3 & ~(0xFFFULL);
}
""", """static inline uintptr_t
get_cr3_base(void)
{
#if defined(YDK_XNU_USER)
	return ydk_cr3 & ~(0xFFFULL);
#else
	uintptr_t cr3;
	__asm__ volatile ("mov %%cr3, %0" : "=r" (cr3));
	return cr3 & ~(0xFFFULL);
#endif
}
"""),
        ("""static inline void
set_cr3_composed(uintptr_t base, uint16_t pcid, uint64_t preserve)
{
	__asm__ volatile ("mov %0, %%cr3" : : "r" (base | pcid | ( (preserve) << 63) ));
}
""", """static inline void
set_cr3_composed(uintptr_t base, uint16_t pcid, uint64_t preserve)
{
#if defined(YDK_XNU_USER)
	ydk_cr3 = base | pcid | ((preserve) << 63);
#else
	__asm__ volatile ("mov %0, %%cr3" : : "r" (base | pcid | ( (preserve) << 63) ));
#endif
}
"""),
        ("""static inline uintptr_t
get_cr4(void)
{
	uintptr_t cr4;
	__asm__ volatile ("mov %%cr4, %0" : "=r" (cr4));
	return cr4;
}
""", """static inline uintptr_t
get_cr4(void)
{
#if defined(YDK_XNU_USER)
	return ydk_cr4;
#else
	uintptr_t cr4;
	__asm__ volatile ("mov %%cr4, %0" : "=r" (cr4));
	return cr4;
#endif
}
"""),
        ("""static inline void
set_cr4(uintptr_t value)
{
	__asm__ volatile ("mov %0, %%cr4" : : "r" (value));
}
""", """static inline void
set_cr4(uintptr_t value)
{
#if defined(YDK_XNU_USER)
	ydk_cr4 = value;
#else
	__asm__ volatile ("mov %0, %%cr4" : : "r" (value));
#endif
}
"""),
        ("""static inline void
clear_ts(void)
{
	__asm__ volatile ("clts");
}
""", """static inline void
clear_ts(void)
{
#if defined(YDK_XNU_USER)
	ydk_cr0 &= ~(uintptr_t)CR0_TS;
#else
	__asm__ volatile ("clts");
#endif
}
"""),
        ("""#define rdmsr(msr, lo, hi) \\
	__asm__ volatile("rdmsr" : "=a" (lo), "=d" (hi) : "c" (msr))

#define wrmsr(msr, lo, hi) \\
	__asm__ volatile("wrmsr" : : "c" (msr), "a" (lo), "d" (hi))
""", """#if defined(YDK_XNU_USER)
/* yadokari-xnu: MSRs are shadowed by the arch layer (see get_cr0) */
#define rdmsr(msr, lo, hi) \\
	do { uint64_t __ydk_v = ydk_rdmsr64(msr); (lo) = (uint32_t)__ydk_v; (hi) = (uint32_t)(__ydk_v >> 32); } while (0)

#define wrmsr(msr, lo, hi) \\
	ydk_wrmsr64((msr), ((uint64_t)(uint32_t)(hi) << 32) | (uint32_t)(lo))
#else
#define rdmsr(msr, lo, hi) \\
	__asm__ volatile("rdmsr" : "=a" (lo), "=d" (hi) : "c" (msr))

#define wrmsr(msr, lo, hi) \\
	__asm__ volatile("wrmsr" : : "c" (msr), "a" (lo), "d" (hi))
#endif
"""),
    ],
    "osfmk/i386/pmCPU.c": [
        ("""		lapic_timer_swi(); /* Trigger software timer interrupt */
""", """#if defined(YDK_XNU_USER)
		/* yadokari-xnu: no local APIC to interrupt itself (int $0xdd); deliver due timers directly */
		{
			extern void ydk_timer_check(void);
			ydk_timer_check();
		}
#else
		lapic_timer_swi(); /* Trigger software timer interrupt */
#endif
"""),
    ],
    "osfmk/i386/cpuid.c": [
        ("""	info_p->cpuid_cpufamily = cpufamily;
	DBG("cpuid_set_cpufamily(%p) returning 0x%x\\n", info_p, cpufamily);
""", """#if defined(YDK_XNU_USER)
	/* yadokari-xnu: newer CPUs than this list run a user-mode XNU fine; report the newest family without AVX-512 */
	if (cpufamily == CPUFAMILY_UNKNOWN) {
		cpufamily = CPUFAMILY_INTEL_COMETLAKE;
	}
#endif
	info_p->cpuid_cpufamily = cpufamily;
	DBG("cpuid_set_cpufamily(%p) returning 0x%x\\n", info_p, cpufamily);
"""),
    ],
}

make_patch("0005-i386-boot-shortcuts-for-user-mode.patch", HEADER, EDITS)
