#!/usr/bin/env python3
# patches/xnu/0021 (共有キャッシュのビューのための口) を作る。
#   python3 -I tools/wsl/patchgen/0021.py
# 共有キャッシュの読むだけの mapping (__TEXT と __LINKEDIT) を、ホストが書き換え済みの写し (影のファイル) から大きな
# ビューで各 ydkproc に置く (internal/design/shared-cache-view.md)。XNU はこのビューを知らないので、
# 1. タスクの地図に共有領域が入った時 (vm_shared_region_update_task) に arch 層を呼んで置かせる
# 2. 範囲を外す・保護を下げる時 (pmap_remove_options、pmap_protect_options) は、先に arch 層を呼んで影を外させる。
#    x86 の pmap は PTE が 1 つも無い範囲では TLB を消さず、arch 層の同期 (pmap_flush_tlbs の頭、0005) に届かない。
#    影だけで覆われた範囲 (PTE が無い) はそこを通らないので、入口に口が要る
# 3. 地図を壊す時 (vm_map_destroy_options、タスクの終わりの vm_map_terminate) は、その pmap の影はもう外さなくてよい (どのスレッドもその地図で走らない。
#    影は XNU の物理ページを指さない) ことを arch 層に知らせ、外す手間 (触れたページ 1 つ 約 1 µs) を省く
import os, sys
sys.path.insert(0, os.path.dirname(__file__))
from common import make_patch

HEADER = """From: yasirot <none@none.com>
Subject: [PATCH 0021] vm: hooks for a host view of the shared cache text

A user-mode XNU on Windows maps each user address space into a host
process and copies every page the pmap enters as a 4 KB host view. The
read-only, slide-independent parts of the dyld shared cache (__TEXT and
__LINKEDIT) are the same in every process, so the arch layer places them
as a few large read-only views of a host file instead, which XNU does not
know about. When YDK_XNU_USER is defined:

- vm_shared_region_update_task() calls ydk_shared_region_attached() after
  it inserted the shared region submap into the task (and dropped the
  task lock), so that the arch layer can place the views.
- pmap_remove_options() and pmap_protect_options() call
  ydk_pmap_range_cut() first. The x86 pmap does not flush the TLB (where
  the arch layer syncs the host) for a range without any PTE, which is
  exactly a range covered only by the host views, so the arch layer must
  drop its views there before XNU unmaps or write/execute-protects it.
  pmap_protect_options() calls it after the VM_PROT_NONE case, which goes
  through pmap_remove_options().
- vm_map_destroy_options() and vm_map_terminate() call
  ydk_pmap_terminating() before deleting the entries, so that the arch
  layer does not tear the views down range by range for a map that is
  going away (the views never point at XNU's physical pages, and the
  host process goes with the pmap).

Builds without YDK_XNU_USER are unchanged.

"""

EDITS = {
    "osfmk/vm/vm_shared_region.c": [
        ("""	kern_return_t kr = KERN_SUCCESS;
	uuid_t shared_region_uuid;
	_Static_assert(sizeof(shared_region_uuid) == sizeof(task->task_shared_region_uuid),
	    "sizeof task_shared_region_uuid != sizeof uuid_t");
	task_lock(task);""", """	kern_return_t kr = KERN_SUCCESS;
	uuid_t shared_region_uuid;
	_Static_assert(sizeof(shared_region_uuid) == sizeof(task->task_shared_region_uuid),
	    "sizeof task_shared_region_uuid != sizeof uuid_t");
#if defined(YDK_XNU_USER)
	bool ydk_inserted = false; /* yadokari-xnu: patch 0021 */
#endif
	task_lock(task);"""),
        ("""		if (kr == KERN_SUCCESS) {
			task->task_shared_region_slide = shared_region->sr_slide;
			/*
			 * Drop the task lock to avoid potential deadlock if copyin() faults.""", """		if (kr == KERN_SUCCESS) {
			task->task_shared_region_slide = shared_region->sr_slide;
#if defined(YDK_XNU_USER)
			ydk_inserted = true;
#endif
			/*
			 * Drop the task lock to avoid potential deadlock if copyin() faults."""),
        ("""			memcpy(&task->task_shared_region_uuid, shared_region_uuid, sizeof(shared_region_uuid));
		}
	}

	task_unlock(task);
	return kr;
}""", """			memcpy(&task->task_shared_region_uuid, shared_region_uuid, sizeof(shared_region_uuid));
		}
	}

	task_unlock(task);
#if defined(YDK_XNU_USER)
	/* yadokari-xnu: let the arch layer place its host views of the cache (patch 0021) */
	if (ydk_inserted) {
		extern void ydk_shared_region_attached(task_t task, vm_shared_region_t shared_region);
		ydk_shared_region_attached(task, shared_region);
	}
#endif
	return kr;
}"""),
    ],
    "osfmk/i386/pmap_x86_common.c": [
        ("""	pmap_intr_assert();

	if (map == PMAP_NULL || s64 == e64) {
		return;
	}

	is_ept = is_ept_pmap(map);

	PMAP_TRACE(PMAP_CODE(PMAP__REMOVE) | DBG_FUNC_START,""", """	pmap_intr_assert();

	if (map == PMAP_NULL || s64 == e64) {
		return;
	}
#if defined(YDK_XNU_USER)
	/* yadokari-xnu: drop the host views of this range first; no PTE may cover them (patch 0021) */
	{
		extern void ydk_pmap_range_cut(pmap_t pmap, uint64_t start, uint64_t end, vm_prot_t prot);
		ydk_pmap_range_cut(map, s64, e64, VM_PROT_NONE);
	}
#endif

	is_ept = is_ept_pmap(map);

	PMAP_TRACE(PMAP_CODE(PMAP__REMOVE) | DBG_FUNC_START,"""),
    ],
    "osfmk/x86_64/pmap.c": [
        ("""	if (prot == VM_PROT_NONE) {
		pmap_remove_options(map, sva, eva, options);
		return;
	}

	PMAP_TRACE(PMAP_CODE(PMAP__PROTECT) | DBG_FUNC_START,""", """	if (prot == VM_PROT_NONE) {
		pmap_remove_options(map, sva, eva, options);
		return;
	}
#if defined(YDK_XNU_USER)
	/* yadokari-xnu: drop the host views of this range if they allow more than prot (patch 0021) */
	{
		extern void ydk_pmap_range_cut(pmap_t pmap, uint64_t start, uint64_t end, vm_prot_t prot);
		ydk_pmap_range_cut(map, sva, eva, prot);
	}
#endif

	PMAP_TRACE(PMAP_CODE(PMAP__PROTECT) | DBG_FUNC_START,"""),
    ],
    "osfmk/vm/vm_map.c": [
        ("""	map->terminated = true;
	if (vm_map_is_sealed(map)) {
		vm_map_unseal(map);""", """	map->terminated = true;
#if defined(YDK_XNU_USER)
	/* yadokari-xnu: no thread runs in this map any more; keep the host views until the pmap goes (patch 0021) */
	if (map->pmap) {
		extern void ydk_pmap_terminating(pmap_t pmap);
		ydk_pmap_terminating(map->pmap);
	}
#endif
	if (vm_map_is_sealed(map)) {
		vm_map_unseal(map);"""),
        ("""	map->terminated = true;
	map->owning_task = NULL;

	(void)vm_map_remove_and_iunlock(map, map->min_offset, map->max_offset,""", """	map->terminated = true;
	map->owning_task = NULL;
#if defined(YDK_XNU_USER)
	/* yadokari-xnu: the task is going away; keep the host views until the pmap goes (patch 0021) */
	if (map->pmap) {
		extern void ydk_pmap_terminating(pmap_t pmap);
		ydk_pmap_terminating(map->pmap);
	}
#endif

	(void)vm_map_remove_and_iunlock(map, map->min_offset, map->max_offset,"""),
    ],
}

make_patch("0021-vm-hooks-for-a-host-view-of-the-shared-cache-text.patch", HEADER, EDITS)
