/*
 * SPDX-License-Identifier: MIT
 *
 * x86_64 のプロセスに「Rosetta の上で動いている」と見せる (internal/design/arm64.md。起動の引数 ydk_a64=1 の時だけ)。
 *
 * - 訳: LaunchServices は、この Mac の CPU を「自分が Rosetta の上なら arm64、違えば hw.cputype」で決める。x86_64 のアプリを
 *   開けるかは「Rosetta が使えるか」で決める。どちらも liboah (oah_is_current_process_translated と
 *   oah_is_translation_available) が commpage の kIsTranslated の印 (0x7fffffe00017 の 0x40) で答える。Intel の Mac のままなので、
 *   arm64 だけのアプリ (Raycast 2.0 など) は「この Mac では使えない」と断られていた
 * - 形: 名前を挙げたプロセスの commpage (0x7fffffe00000 の 1 ページ) だけを、印を立てた写しに置き替える。commpage は全プロセスで
 *   1 枚なので、それ自体には触らない。共有キャッシュのコードを書き換える形はやめた (この移植ではキャッシュをホストの影で
 *   見せていて XNU の地図からは写せず、写せても署名の確かめで、署名の厳しいプロセスが落ちうる)
 * - 置き替えるのは libpthread の初め (bsdthread_register) で、dyld が済んだ後。dyld は始めに印を見て、Rosetta の上なら
 *   Rosetta の道 (AOT) を探すので、その前には立てない
 * - 写しは 1 度だけ作る。起動の後にも書き換わる欄は「使わない」形にして、libc にシステムコールを使わせる:
 *   gettimeofday (GTOD の世代を 0、新しい形の欄を 0)、mach_approximate_time (使えない印)。nanotime の欄は起動の時に決まり
 *   (この移植は眠らない)、写した値のまま。CPU の数、メモリの量、ページの大きさも写したまま
 * - fork の子は写しを受け継ぐ。exec すると XNU がふつうの commpage を置き直すので、またここを通る
 * - ydk_a64_rosetta=名前,名前 (proc_best_name。空白は ?)。無ければ下の既定。ydk_a64_rosetta=- で切る
 */
#include <stdint.h>
#include <kern/debug.h>
#include <kern/locks.h>
#include <kern/task.h>
#include <mach/vm_map.h>
#include <mach/mach_vm.h>
#include <ipc/ipc_port.h>
#include <machine/commpage.h>
#include <i386/cpu_capabilities.h>
#include <vm/vm_kern_xnu.h>
#include <vm/vm_map_xnu.h>
#include <vm/vm_map_internal.h>
#include <vm/vm_map_lock_internal.h>
#include <vm/vm_object_internal.h>
#include <vm/vm_sanitize_internal.h>
#include <pexpert/pexpert.h>
#include <i386/pmap.h>
#include <kern/misc_protos.h>

extern bool ydk_a64_on(void);
extern bool ydk_a64_self(void);
struct proc;
extern const char *proc_best_name(struct proc *p);
extern int proc_pid(struct proc *p);
extern char *commPagePtr64; /* x86_64 の commpage (カーネルの番地) */

static const char ros_default[] = "launchservicesd,lsd,Finder,Dock,CoreServicesUIAgent,Spotlight,open";

static LCK_GRP_DECLARE(ros_grp, "ydk_rosetta");
static LCK_MTX_DECLARE(ros_mtx, &ros_grp);
static vm_object_t ros_obj; /* 写しのページの object (参照を 1 つ持つ) */
static mach_vm_offset_t ros_kva; /* 写しのカーネルの番地 */
static uint32_t ros_done, ros_fail;

/* 名前の一覧の 1 項目と合うか (user_ydk.c の a64_name_is と同じ。? はどの 1 バイトとも合う) */
static bool
ros_name_is(const char *p, const char *e, const char *name)
{
	while (p < e && *name != 0 && (*p == '?' || *p == *name)) {
		p++;
		name++;
	}
	return p == e && *name == 0;
}

/* 一覧 (起動の引数か既定)。切ってあれば NULL */
static const char *
ros_list(void)
{
	static char list[256];
	static int got = -1;
	if (got < 0) {
		if (!PE_parse_boot_arg_str("ydk_a64_rosetta", list, sizeof(list))) {
			strlcpy(list, ros_default, sizeof(list));
		}
		list[sizeof(list) - 1] = 0;
		got = ydk_a64_on() && list[0] != '-';
	}
	return got ? list : NULL;
}

static bool
ros_named(const char *list, const char *name)
{
	for (const char *p = list; *name != 0 && *p != 0;) {
		const char *e = p;
		while (*e != 0 && *e != ',') {
			e++;
		}
		if (ros_name_is(p, e, name)) {
			return true;
		}
		p = *e != 0 ? e + 1 : e;
	}
	return false;
}

/* 写しの中身: 今の x86_64 の commpage に印を立て、書き換わる時刻の欄を「使わない」形にする */
static void
ros_fill(uint8_t *p)
{
	memcpy(p, commPagePtr64, PAGE_SIZE);
	*(uint64_t *)(p + (_COMM_PAGE_CPU_CAPABILITIES64 - _COMM_PAGE_START_ADDRESS)) |= kIsTranslated;
	*(uint32_t *)(p + (_COMM_PAGE_GTOD_GENERATION - _COMM_PAGE_START_ADDRESS)) = 0;
	memset(p + (_COMM_PAGE_NEWTIMEOFDAY_DATA - _COMM_PAGE_START_ADDRESS), 0, 40);
	*(uint64_t *)(p + (_COMM_PAGE_APPROX_TIME - _COMM_PAGE_START_ADDRESS)) = 0;
	*(uint8_t *)(p + (_COMM_PAGE_APPROX_TIME_SUPPORTED - _COMM_PAGE_START_ADDRESS)) = 0;
}

/* 1 枚を作って配線し、その VM の object を持つ (a64_ydk.c の a64_comm_make と同じ手順) */
static kern_return_t
ros_make(void)
{
	mach_vm_offset_t ka = 0;
	kern_return_t kr = mach_vm_map_kernel(kernel_map, vm_sanitize_wrap_addr_ref(&ka), PAGE_SIZE, 0,
	    VM_MAP_KERNEL_FLAGS_ANYWHERE(.vm_tag = VM_KERN_MEMORY_OSFMK), NULL, 0, FALSE, VM_PROT_ALL, VM_PROT_ALL, VM_INHERIT_NONE);
	if (kr != KERN_SUCCESS) {
		return kr;
	}
	kr = vm_map_wire_kernel(kernel_map, ka, ka + PAGE_SIZE, VM_PROT_DEFAULT, VM_KERN_MEMORY_OSFMK, FALSE);
	if (kr != KERN_SUCCESS) {
		return kr;
	}
	ros_fill((uint8_t *)ka);
	ros_kva = ka;
	vm_map_ilk_lock(kernel_map);
	vm_map_entry_t e = vm_map_lookup(kernel_map, ka);
	if (e == VM_MAP_ENTRY_NULL || e->is_sub_map || VME_OBJECT(e) == VM_OBJECT_NULL) {
		vm_map_ilk_unlock(kernel_map);
		return KERN_INVALID_ADDRESS;
	}
	vm_object_t o = VME_OBJECT(e);
	o->copy_strategy = MEMORY_OBJECT_COPY_NONE; /* 利用者の側に置いても写しを作らない */
	vm_object_reference(o);
	vm_map_ilk_unlock(kernel_map);
	ros_obj = o;
	return KERN_SUCCESS;
}

/* user_ydk.c から: x86_64 のプロセスの bsdthread_register (libpthread の初め。dyld の後) */
void ydk_rosetta_pthread(void);
void
ydk_rosetta_pthread(void)
{
	const char *list = ros_list();
	void *p = get_bsdtask_info(current_task());
	if (list == NULL || p == NULL || ydk_a64_self() || !ros_named(list, proc_best_name((struct proc *)p))) {
		return;
	}
	kern_return_t kr = KERN_SUCCESS;
	lck_mtx_lock(&ros_mtx);
	if (ros_obj == VM_OBJECT_NULL) {
		kr = ros_make();
	}
	lck_mtx_unlock(&ros_mtx);
	/*
	 * commpage の項目はそのままにして、指す object だけを写しに付け替える。項目を外す・上書きで置き替える道は、地図の
	 * 上限より上の範囲では使えなかった (vm_map_delete がすき間と答え、上書きは vm_map_store_remove の NULL で落ちた)
	 */
	uint64_t va = _COMM_PAGE64_BASE_ADDRESS;
	vm_map_t map = current_map();
	vm_object_t old = VM_OBJECT_NULL;
	uint64_t es = 0, ee = 0;
	int sub = 0, up = 0;
	vm_map_t oldmap = VM_MAP_NULL;
	if (kr == KERN_SUCCESS) {
		vm_map_ilk_lock(map);
		vm_map_entry_t e = vm_map_lookup(map, va);
		if (e != VM_MAP_ENTRY_NULL) {
			es = e->vme_start;
			ee = e->vme_end;
			sub = e->is_sub_map;
		}
		/*
		 * XNU は commpage を submap (全プロセスで 1 つの小さな地図) で置く。入れ子のページ表 (use_pmap) でなければ、
		 * その項目をふつうの object の項目に作り替える。入れ子なら外し方がホストのページ表の作りに関わるので、やめておく
		 */
		if (e != VM_MAP_ENTRY_NULL && e->vme_start == va && e->vme_end == va + PAGE_SIZE && e->is_sub_map && !e->use_pmap) {
			oldmap = VME_SUBMAP(e);
			e->is_sub_map = FALSE;
			vm_object_reference(ros_obj);
			VME_OBJECT_SET(e, ros_obj, false, 0);
			VME_OFFSET_SET(e, 0);
		} else if (e != VM_MAP_ENTRY_NULL && e->vme_start == va && e->vme_end == va + PAGE_SIZE && !e->is_sub_map) {
			old = VME_OBJECT(e);
			vm_object_reference(ros_obj);
			VME_OBJECT_SET(e, ros_obj, false, 0);
			VME_OFFSET_SET(e, 0);
		} else {
			kr = KERN_INVALID_ADDRESS;
		}
		up = e != VM_MAP_ENTRY_NULL && e->use_pmap;
		vm_map_ilk_unlock(map);
	}
	if (old != VM_OBJECT_NULL || oldmap != VM_MAP_NULL) {
		pmap_remove(vm_map_pmap(map), va, va + PAGE_SIZE); /* 前のページの写しを外す。次に読む時に写しのページで置かれる */
		if (old != VM_OBJECT_NULL) {
			vm_object_deallocate(old);
		}
		if (oldmap != VM_MAP_NULL) {
			vm_map_deallocate(oldmap);
		}
	}
	/* 確かめ: 写しの印 (kIsTranslated は 0x17 の 0x40)。そのプロセスの番地からは読めない (copyin は地図の上限までしか読まない) */
	uint8_t b = ((const uint8_t *)ros_kva)[0x17];
	uint32_t n = kr == KERN_SUCCESS ? ++ros_done : ++ros_fail;
	if (kr != KERN_SUCCESS || n <= 16) {
		kprintf("ydk_rosetta: %s (pid %d) を Rosetta の上に見せる: %s (%d、印 %#x、項目 %#llx-%#llx%s%s)\n",
		    proc_best_name((struct proc *)p), proc_pid((struct proc *)p), kr == KERN_SUCCESS ? "した" : "できない", kr, b,
		    (unsigned long long)es, (unsigned long long)ee, sub ? " submap" : "", up ? " use_pmap" : "");
	}
}