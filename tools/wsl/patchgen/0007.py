#!/usr/bin/env python3
# patches/xnu/0007 (共有キャッシュのスライドを arch 層に選ばせる) を作る。
#   python3 -I tools/wsl/patchgen/0007.py
# macOS の共有キャッシュ (x86_64h) は 0x7FF800000000 から約 26 GB に、4 GB ごとの区切りで置かれる。Windows の DLL
# (ntdll など) は同じ範囲のどこか (起動ごとに変わる) にあり、ydkproc から外せない。XNU はスライドを乱数で選ぶので、
# arch 層 (src/xnu-arch/user_ydk.c の ydk_shared_region_slide) が、ydkproc の空きを見て、ぶつからないものに直す。
import os, sys
sys.path.insert(0, os.path.dirname(__file__))
from common import make_patch

HEADER = """From: yasirot <none@none.com>
Subject: [PATCH 0007] bsd: let the arch layer pick the shared cache slide

A user-mode XNU on Windows maps each user address space into a host
process. That process always contains the Windows system DLLs, which the
host OS places somewhere in 0x7FF8'00000000-0x7FFF'FFFFFFFF (the address
changes every boot). The x86_64 shared cache spans about 26 GB of the
shared region in 4 GB strides, so a random slide can land a cache mapping
on a DLL. When YDK_XNU_USER is defined, pass the random slide and the
mappings to ydk_shared_region_slide(), which returns a slide whose
mappings are all free in the host process. Builds without YDK_XNU_USER
are unchanged.

"""

EDITS = {
    "bsd/vm/vm_unix.c": [
        ("""#if DEVELOPMENT || DEBUG
	extern bool bootarg_disable_aslr;
	if (bootarg_disable_aslr) {
		slide_amount = 0;
	}
#endif /* DEVELOPMENT || DEBUG */

	/*
	 * Fix up the mappings to reflect the desired slide.
	 */""", """#if DEVELOPMENT || DEBUG
	extern bool bootarg_disable_aslr;
	if (bootarg_disable_aslr) {
		slide_amount = 0;
	}
#endif /* DEVELOPMENT || DEBUG */
#if defined(YDK_XNU_USER)
	/* yadokari-xnu: keep the cache clear of the host process's own mappings (patch 0007) */
	{
		extern uint32_t ydk_shared_region_slide(uint32_t slide, uint32_t max_slide,
		    const struct shared_file_mapping_slide_np *maps, uint32_t count);
		slide_amount = ydk_shared_region_slide(slide_amount, max_slide, mappings, mappings_count);
	}
#endif

	/*
	 * Fix up the mappings to reflect the desired slide.
	 */"""),
    ],
}

make_patch("0007-bsd-let-the-arch-layer-pick-the-shared-cache-slide.patch", HEADER, EDITS)
