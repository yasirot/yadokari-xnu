#!/usr/bin/env python3
# patches/xnu/0014 (読むだけのゾーンのアトミックな書き換えで、ポインタの欄に窓の形を書く) を作る。
#   python3 -I tools/wsl/patchgen/0014.py
# 案 A (internal/design/x1-plan.md) では、ポインタは窓の形、整数は本物の形になる。zalloc_ro_update_field_atomic は
# 値を uint64_t で運ぶので、kauth_cred_proc_update が proc_ro の p_ucred (ポインタの欄) に新しい cred を
# ZRO_ATOMIC_XCHG_LONG で書くと、本物の形の番地がポインタの欄に入る。その後の比べ (proc_ucred_locked(p) == cur_cred)
# が合わなくなり、initgroups が kauth_cred_proc_update の中で回り続けた (Recovery の通常の起動で xpcproxy が止まる)。
# 欄の型は pmap_ro_zone_atomic_op からは見えない (オフセットと 64 ビットの値だけ) ので、arch 層の外の XNU を変える。
import os, sys
sys.path.insert(0, os.path.dirname(__file__))
from common import make_patch

HEADER = """From: yasirot <none@none.com>
Subject: [PATCH 0014] x86_64: keep pointer fields of read-only zones in host form

In the user-mode XNU on Windows, kernel pointers hold host (window) form
addresses while integers hold the real kernel form (upper bits set). The
read-only zone atomics carry the new value as uint64_t, so a pointer
written with ZRO_ATOMIC_XCHG_64 (kauth_cred_proc_update storing the new
credential into proc_ro.p_ucred) lands in memory in real form. Later
loads of that field then disagree with pointers that went through the
host form, and kauth_cred_proc_update loops forever on its
"proc_ucred_locked(p) == cur_cred" check (initgroups never returns).
Only the kernel knows nothing about the field type here, so when
YDK_XNU_USER is defined, an exchange of a 64-bit value that is a real
form kernel address stores the host form, and the old value is handed
back in real form like any other integer. Other operations (or, and,
add, xor) work on integer fields and are left alone. Builds without
YDK_XNU_USER are unchanged.

"""

EDITS = {
    "osfmk/x86_64/pmap.c": [
        ("""	const pmap_paddr_t pa = kvtophys(va + offset);
	vm_size_t value_size = op & 0xf;

	pmap_ro_zone_validate_element_dst(zid, va, offset, value_size);
	/* Write through Physical Aperture */
	return __zalloc_ro_mut_atomic(phystokv(pa), op, value);
}""", """	const pmap_paddr_t pa = kvtophys(va + offset);
	vm_size_t value_size = op & 0xf;

	pmap_ro_zone_validate_element_dst(zid, va, offset, value_size);
#if defined(YDK_XNU_USER)
	/* yadokari-xnu: a pointer exchanged into a read-only field is stored in host form (patch 0014) */
	if (op == ZRO_ATOMIC_XCHG_64) {
		return ydk_xnu_addr(__zalloc_ro_mut_atomic(phystokv(pa), op, ydk_host_addr(value)));
	}
#endif
	/* Write through Physical Aperture */
	return __zalloc_ro_mut_atomic(phystokv(pa), op, value);
}"""),
        ("""#include <vm/vm_page_internal.h>""", """#include <vm/vm_page_internal.h>
#if defined(YDK_XNU_USER)
#include <ydk_xnu/window.h>
#endif"""),
    ],
}

make_patch("0014-x86_64-keep-pointer-fields-of-read-only-zones-in-host-form.patch", HEADER, EDITS)
