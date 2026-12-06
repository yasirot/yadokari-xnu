#!/usr/bin/env python3
# patches/xnu/0009 (コードのページをユーザーに置く時に arch 層に書き換えさせる) を作る。
#   python3 -I tools/wsl/patchgen/0009.py
# yadokari-xnu のユーザーのプロセスは Windows の上で動くので、syscall の命令と %gs の読み書きを書き換えて動かす
# (internal/design/x1-plan.md の「2: %gs のトランポリン」)。ホストのファイル (--hostdir) は hostfs が読む時に書き換える
# が、ディスクのイメージ (--disk。HFS+ などをカーネルが読む) のファイルは、ホストを通らない。そこで、ファイルの
# ページを実行できる形でユーザーの番地に置く時 (vm_fault_enter_prepare) に、arch 層 (src/xnu-arch/patch_ydk.c) に
# ページを渡す。arch 層はページの中身のハッシュでホストの表を引き、書き換える (表はホストが前もって作る。元の中身で
# 引くので、書き換え済みのページは二度は書き換えない)。コード署名の確かめ (vm_page_validate_cs) は、署名を登録した
# ファイルにしか走らないので、そこには置かない。
import os, sys
sys.path.insert(0, os.path.dirname(__file__))
from common import make_patch

HEADER = """From: yasirot <none@none.com>
Subject: [PATCH 0009] vm: let the arch layer rewrite code pages for user mode

A user-mode XNU on Windows runs user processes in host processes and
rewrites their syscall and %gs instructions. Files served by the host are
rewritten as the host reads them, but files on a disk image are read by
the kernel (HFS+ on the image) and never pass through the host. When
YDK_XNU_USER is defined, hand each page of a file-backed object to the
arch layer when it is entered executable into a user pmap
(vm_fault_enter_prepare), with its offset in the file and the file size.
The arch layer looks the page up by a hash of its original contents,
offset and file size in a table the host built beforehand and rewrites
it in place (offset and size tell apart identical pages, such as the
zero-filled padding that holds trampolines). A page that was already
rewritten no longer matches and is left alone. The vnode is passed too,
so that the arch layer can name a file whose page was missing from the
table but looks like it needs rewriting. Pages that are only read (read(2), data mappings) keep the
original bytes until some process maps them executable. Builds without
YDK_XNU_USER are unchanged.

"""

EDITS = {
    "osfmk/vm/vm_fault.c": [
        ("""	object = VM_PAGE_OBJECT(m);

	vm_object_lock_assert_held(object);

#if KASAN
	if (pmap == kernel_pmap) {
		kasan_notify_address(vaddr, PAGE_SIZE);
	}
#endif""", """	object = VM_PAGE_OBJECT(m);

	vm_object_lock_assert_held(object);

#if defined(YDK_XNU_USER)
	/* yadokari-xnu: rewrite syscall and %gs instructions of file code for the host (patch 0009) */
	{
		extern const struct memory_object_pager_ops vnode_pager_ops;
		extern void ydk_code_page_patch(ppnum_t pn, uint64_t fileoff, uint64_t filesize, struct vnode *vp);
		extern off_t ubc_getsize(struct vnode *);
		if (pmap != kernel_pmap && (*prot & VM_PROT_EXECUTE) && !object->internal &&
		    object->pager != MEMORY_OBJECT_NULL && object->pager->mo_pager_ops == &vnode_pager_ops) {
			struct vnode *ydk_vp = vnode_pager_lookup_vnode(object->pager);
			ydk_code_page_patch(VM_PAGE_GET_PHYS_PAGE(m), m->vmp_offset + object->paging_offset,
			    ydk_vp ? (uint64_t)ubc_getsize(ydk_vp) : 0, ydk_vp);
		}
	}
#endif

#if KASAN
	if (pmap == kernel_pmap) {
		kasan_notify_address(vaddr, PAGE_SIZE);
	}
#endif"""),
    ],
}

make_patch("0009-vm-let-the-arch-layer-rewrite-code-pages.patch", HEADER, EDITS)
