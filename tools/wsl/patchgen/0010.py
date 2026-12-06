#!/usr/bin/env python3
# patches/xnu/0010 (複数の CPU) を作る。
#   python3 -I tools/wsl/patchgen/0010.py
# yadokari-xnu の CPU は Windows のスレッドで、割り込み (タイマー、IPI) は協調的に配る (src/xnu-arch/idle_ydk.c、
# mp_ydk.c)。CPU を増やすと、本物の x86 なら割り込みで抜けられる回りの待ちと、CPU の kext が無い所が問題になる。
import os, sys
sys.path.insert(0, os.path.dirname(__file__))
from common import make_patch

HEADER = """From: yasirot <none@none.com>
Subject: [PATCH 0010] smp: run a user-mode XNU on more than one CPU

A user-mode XNU on Windows (YDK_XNU_USER) runs each CPU on a host thread.
Interrupts (timers, inter-processor interrupts) are a virtual flag and are
delivered cooperatively, where the flag is turned back on, when an idle
CPU wakes up, and in the places below. Builds without YDK_XNU_USER are
unchanged.

- PE_cpu_machine_init: on a Mac the platform CPU driver (AppleACPICPU)
  registers each CPU with an IOCPU as its cpu_id, and cpu_machine_init
  calls back into it when the CPU starts. Here there is no CPU driver; the
  arch layer registers the CPUs itself (ml_processor_register) without an
  IOCPU, so there is nothing to initialize. Return instead of panicking.
- dyn_dblmap: the first non-boot CPU's cpu_data_alloc double-maps the LDT
  region for the KPTI trampolines. There is no double map (patch 0005:
  doublemap_init does not run and DBLMAP is the identity), so the alias
  would be built at address 0 and pmap_expand asserts. Use the identity
  here too (displacement 0).
- hw_spin_should_keep_spinning: a CPU spinning on a lock with interrupts
  enabled would take interrupts on real hardware, so a cross-call or a
  wake-up from the lock holder's CPU is never stuck behind the spin. Here
  nothing interrupts the spin, so ask the arch layer on every spin
  iteration (handle_pending_TLB_flushes, which also delivers due timers
  and pending IPIs when interrupts are enabled).

Why not only in the arch layer: these places are machine-independent code
(IOKit, the lock spin policy) or boot code the arch layer does not
replace (i386_init.c), with no hook to replace them.
"""

EDITS = {
    "iokit/Kernel/IOCPU.cpp": [
        ("""	IOCPU *targetCPU = OSDynamicCast(IOCPU, (OSObject *)target);

	if (targetCPU == NULL) {
		panic("%s: invalid target CPU %p", __func__, target);
	}
""", """	IOCPU *targetCPU = OSDynamicCast(IOCPU, (OSObject *)target);

#if defined(YDK_XNU_USER)
	/* yadokari-xnu: the arch layer registers CPUs without an IOCPU (there is no platform CPU driver) */
	if (target == NULL) {
		return;
	}
#endif
	if (targetCPU == NULL) {
		panic("%s: invalid target CPU %p", __func__, target);
	}
"""),
    ],
    "osfmk/i386/i386_init.c": [
        ("""	vm_offset_t ava = dblmap_max;

	assert((sz & PAGE_MASK) == 0);
	assert(cva != 0);
""", """	vm_offset_t ava = dblmap_max;

	assert((sz & PAGE_MASK) == 0);
	assert(cva != 0);
#if defined(YDK_XNU_USER)
	/* yadokari-xnu: no double map (see DBLMAP_CHECK); the alias is the address itself */
	if (dblmap_max == 0) {
		return 0;
	}
#endif
"""),
    ],
    "osfmk/kern/locks.c": [
        ("""#if __x86_64__
	if (!to.hwst_interruptible) {
		handle_pending_TLB_flushes();
	}
#endif /* __x86_64__ */
""", """#if __x86_64__
#if defined(YDK_XNU_USER)
	/* yadokari-xnu: nothing interrupts the spin; let the arch layer deliver what an interrupt would */
	handle_pending_TLB_flushes();
#else
	if (!to.hwst_interruptible) {
		handle_pending_TLB_flushes();
	}
#endif
#endif /* __x86_64__ */
"""),
    ],
}

make_patch("0010-smp-run-a-user-mode-xnu-on-more-than-one-cpu.patch", HEADER, EDITS)
