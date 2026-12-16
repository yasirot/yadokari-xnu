/*
 * SPDX-License-Identifier: MIT
 *
 * yadokari-xnu の arch 層: ユーザーのモード (X2。internal/design/x1-plan.md の「busybox までの道筋」の 4、5)。
 *
 * 本物の x86 では、thread_exception_return / thread_bootstrap_return (locore.s) が return_from_trap に飛び、AST を
 * 処理してから iret / sysret でユーザーのモードに戻る。ユーザーが syscall やフォルトを起こすと、idt64.s の入口が
 * x86_saved_state64 (PCB) を作り、unix_syscall64 や user_trap を呼ぶ。
 *
 * ここではユーザーのモードはホストのプロセス (ydkproc。src/ydkproc) で走る。
 * - pmap ごとに ydkproc を 1 つ作る (最初にユーザーへ戻るときに作り、それまでのページの表を全部写す)。以後、
 *   pmap_sync.c がユーザーの pmap の変更をここ (ydk_user_pmap_sync) に回し、ydkproc の番地に写す
 * - ユーザーへ戻る (パッチ 0005 が locore.s をここに回す): AST を処理し、PCB のレジスタで ydkproc のスレッドを走らせ
 *   (host の urun)、このスレッドは continuation つきで待つ。XNU の CPU は持ったままにしない
 * - ydkproc のスレッドのトラップは、ホストが mailbox の数を増やして CPU を起こす。割り込みを許したときと CPU が
 *   止まっているとき (idle_ydk.c) に ydk_user_poll が受け取り、そのスレッドを起こす。起きたスレッドは PCB に
 *   レジスタを入れ、syscall なら unix_syscall64 などへ、フォルトと例外なら user_trap へ渡す (どれも最後に
 *   thread_exception_return でここに戻る)
 *
 * まだ無いもの: ユーザーのモードで走っているスレッドへの AST (シグナル、終わらせる) は、次のトラップまで届かない。
 * 待ちが中断されたら (thread_abort)、ホストのスレッドを捨てて AST を処理する (終わらせるとき以外は誤り)。
 */
#include <stdint.h>
#include <kern/ast.h>
#include <kern/debug.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <kern/task.h>
#include <kern/kalloc.h>
#include <i386/cpu_data.h>
#include <i386/machine_routines.h>
#include <i386/pmap.h>
#include <i386/pmap_internal.h>
#include <i386/seg.h>
#include <i386/thread.h>
#include <i386/trap.h>
#include <mach/exception_types.h>
#include <mach/i386/thread_status.h>
#include <mach/i386/syscall_sw.h>
#include <mach/shared_region.h>
#include <vm/vm_fault.h>
#include <kern/clock.h>
#include <vm/vm_map.h>
#include <vm/vm_map_xnu.h>
#include <vm/vm_map_internal.h>
#include <vm/vm_map_lock_internal.h>
#include <vm/vm_object_internal.h>
#include <vm/vm_page_internal.h>
#include <vm/cpm_internal.h>
#include <vm/vm_sanitize_internal.h>
#include <pexpert/pexpert.h>
#include <ydk_xnu/host.h>
#include <ydk_xnu/window.h>

extern const struct ydk_host_ops *ydk_host;
extern void kprintf(const char *fmt, ...) __printflike(1, 2);
extern void unix_syscall64(x86_saved_state_t *state) __attribute__((noreturn));
extern void mach_call_munger64(x86_saved_state_t *state) __attribute__((noreturn));
extern void machdep_syscall64(x86_saved_state_t *state) __attribute__((noreturn));
extern int diagCall64(x86_saved_state_t *state);
extern void user_trap(x86_saved_state_t *saved_state);
extern void i386_exception(int exc, mach_exception_code_t code, mach_exception_subcode_t subcode);
extern void ast_taken_user(void);

#define YDK_USER_MAX 0x0000800000000000ULL
#define YDK_USER_HOST_MIN 0x10000ULL /* Windows のプロセスに置ける一番下 */

/* --- pmap と ydkproc --- */

/*
 * ydkd-xnu の MAX_UPROC と同じ。入れた macOS の設定アシスタントのセッションで 256 を超えた (g3smc3。本物の Mac でも
 * ログインの頃には数百のプロセスがある)。ユーザーに戻るたびに探すので、使った所の上端 (upmap_hi) までだけ見る
 */
#define MAX_UPMAP 1024
#define YDK_WANON_MAX_CHUNKS 256
struct ydk_wa_tab {
	uint32_t n;
	struct {
		uint64_t lo, hi;
	} c[YDK_WANON_MAX_CHUNKS];
};

static struct {
	pmap_t pmap;
	int32_t upid;
	/*
	 * 地図を壊している (vm_map_destroy、タスクの終わりの vm_map_terminate。パッチ 0021 の ydk_pmap_terminating)。
	 * その地図に戻るユーザーのモードはもう無く、ydkproc は pmap_destroy で消えるので、その後の pmap_remove の同期で
	 * ydkproc のページを 1 つずつ外さない (posix_spawn 1 回あたり uunmap 約 100 回、1.4 ms を使っていた)
	 */
	volatile uint8_t dying;
	volatile uint8_t init_done;   /* ydk_upid_unlock=1: 初期化 (user_sync_range と reserve_host_busy) が終わったら 1 */
	volatile uint8_t lazy_synced; /* ydk_lazy_sync=1/2: 初回の全ページ同期を飛ばした pmap */
	volatile uint8_t has_wanon;   /* ydk_win_anon=1: Windows ネイティブ委譲の無名メモリを持つ pmap */
	volatile uint8_t has_wspill;  /* ydk_win_anon=1: evict 後の未回収 spill ページがある pmap */
	volatile uint8_t mat_busy;    /* ydk_win_anon=1: evict→drain 復元中 (別スレッドの fault を直列化) */
	volatile uint8_t is_veh;      /* YDK_TRAP=hybrid: この pmap が VEH 専用 ydkproc を使っているか */
	struct ydk_wa_tab *wa;        /* 委譲中チャンク一覧 (ydk_pmap_sync_lock(pm) で保護) */
	uint64_t mmap_hint;           /* ydk_align64k=1: 直近の 64KB 整列ヒント */
} upmap[MAX_UPMAP];
static int upmap_hi; /* upmap[upmap_hi] から先は一度も使っていない。増えるだけ (錠 ydk_upmap_mtx の中で) */

static int ydk_win_anon_overlaps(pmap_t pm, uint64_t lo, uint64_t hi);

static int ydk_lazy_sync = -1;
static int ydk_upid_unlock = -1;
static int ydk_win_anon = -1;
static int ydk_execstack = -1;
static int ydk_align64k = -1;
static int ydk_subview = -1;
static int ydk_faramp = -1;

static inline int
subview_mode(void)
{
	if (ydk_subview < 0) {
		int v = 0;
		(void)PE_parse_boot_argn("ydk_subview", &v, sizeof(v));
		ydk_subview = v > 0 ? 1 : 0;
	}
	return ydk_subview;
}

static inline int
faramp_mode(void)
{
	if (ydk_faramp < 0) {
		int v = 0;
		(void)PE_parse_boot_argn("ydk_faramp", &v, sizeof(v));
		ydk_faramp = v > 0 ? 1 : 0;
	}
	return ydk_faramp;
}
static uint64_t lazy_sync_skips, lazy_sync_hits, lazy_sync_pages, lazy_sync_pre2;
/* 吸い上げの理由別の回数とページ (12-12、調べ): 0 fork など全部、1 MIG、2 OOL、3 io_connect、4 mprotect、5 MADV_ZERO、6 直の I/O、7 ioctl / mlock など */
static uint64_t wanon_mat_n[8], wanon_mat_pg[8];
static int32_t wanon_mig_ids[8];
#define WMAT(r, call)                                                                                              \
	do {                                                                                                           \
		uint64_t _c0 = __atomic_load_n(&wanon_mat_calls, __ATOMIC_RELAXED);                                    \
		uint64_t _p0 = __atomic_load_n(&wanon_mat_pages, __ATOMIC_RELAXED);                                    \
		call;                                                                                                  \
		__atomic_fetch_add(&wanon_mat_n[(r)], __atomic_load_n(&wanon_mat_calls, __ATOMIC_RELAXED) - _c0, __ATOMIC_RELAXED); \
		__atomic_fetch_add(&wanon_mat_pg[(r)], __atomic_load_n(&wanon_mat_pages, __ATOMIC_RELAXED) - _p0, __ATOMIC_RELAXED); \
	} while (0)
static uint64_t wanon_allocs, wanon_bytes, wanon_cuts, wanon_copyio, wanon_mat_calls, wanon_mat_pages, wanon_ool, wanon_sync_hits, wanon_refused, wanon_resident_skip, wanon_willneed, wanon_race, wanon_stale, wanon_restored, wanon_drain_drop;

static int
win_anon_mode(void)
{
	if (ydk_win_anon < 0) {
		int v = 0;
		(void)PE_parse_boot_argn("ydk_win_anon", &v, sizeof(v));
		ydk_win_anon = v;
	}
	return ydk_win_anon;
}

static int
lazy_sync_mode(void)
{
	if (ydk_lazy_sync < 0) {
		int v = 0;
		(void)PE_parse_boot_argn("ydk_lazy_sync", &v, sizeof(v));
		ydk_lazy_sync = v;
	}
	return ydk_lazy_sync;
}

static int
upid_unlock_mode(void)
{
	if (ydk_upid_unlock < 0) {
		int v = 0;
		(void)PE_parse_boot_argn("ydk_upid_unlock", &v, sizeof(v));
		ydk_upid_unlock = v > 0;
	}
	return ydk_upid_unlock;
}

#define UPMAP_HASH_SIZE 2048
static int16_t upmap_hash[UPMAP_HASH_SIZE];

static inline uint32_t
upmap_hidx(pmap_t pmap)
{
	return (uint32_t)((((uintptr_t)pmap >> 6) * 0x9E3779B97F4A7C15ull) >> 53) & (UPMAP_HASH_SIZE - 1);
}

static int
upmap_slot_fast(pmap_t pmap)
{
	uint32_t h = upmap_hidx(pmap);
	int16_t c = __atomic_load_n(&upmap_hash[h], __ATOMIC_RELAXED);
	if (c > 0) {
		int idx = c - 1;
		if (__atomic_load_n(&upmap[idx].pmap, __ATOMIC_ACQUIRE) == pmap) {
			return idx;
		}
	}
	int hi = __atomic_load_n(&upmap_hi, __ATOMIC_ACQUIRE);
	for (int i = 0; i < hi; i++) {
		if (__atomic_load_n(&upmap[i].pmap, __ATOMIC_ACQUIRE) == pmap) {
			__atomic_store_n(&upmap_hash[h], (int16_t)(i + 1), __ATOMIC_RELAXED);
			return i;
		}
	}
	return -1;
}

static int32_t
upid_of(pmap_t pmap)
{
	int idx = upmap_slot_fast(pmap);
	if (idx < 0 || !__atomic_load_n(&upmap[idx].init_done, __ATOMIC_ACQUIRE)) {
		return 0; /* 初期化中: 呼び出し元は割り込み許可で upid_get に入り完了を待つ */
	}
	return upmap[idx].upid;
}

int32_t ydk_upid_of(pmap_t pmap);
int32_t
ydk_upid_of(pmap_t pmap)
{
	return upid_of(pmap);
}

/* 共有キャッシュのビュー (shadow_ydk.c) */
struct ydk_shadow_pm;
extern struct ydk_shadow_pm *ydk_shadow_of(pmap_t pmap);
extern int ydk_shadow_take(struct ydk_shadow_pm *s, uint64_t va, uint64_t pte, uint64_t *next);
extern int ydk_shadow_fault(pmap_t pmap, uint64_t va);
/* Phase 1a: shared page table の dry-run (shadow_ydk.c。internal/todo/plan-sharedtable-2026-12-11.md) */
struct ydk_sp_tok {
	int sidx;
	uint64_t idx;
	uint32_t pred;
	int valid;
};
extern int ydk_sptab_pre(pmap_t pmap, uint64_t va, uint64_t err, struct ydk_sp_tok *t);
extern void ydk_sptab_post(pmap_t pmap, vm_map_t map, uint64_t va, const struct ydk_sp_tok *t, uint64_t ns_trap, uint64_t ns_umap,
    uint64_t n_umap, int umap_ok);
extern void ydk_shadow_new_pmap(pmap_t pmap, int32_t upid);
extern void ydk_shadow_pmap_destroyed(pmap_t pmap);
extern int ydk_shadow_slide_align(void);
/* exec の直後の共有領域のフォルトの記録と再生 (replay_ydk.c) */
extern void ydk_replay_note(pmap_t pmap, uint64_t va, uint64_t err);
extern void ydk_replay_exec(task_t task);
extern int ydk_proc_did_exec(void *p);
extern int ydk_pfkind_self(void);
extern void ydk_pfkind_seq(uint32_t seq, int prev, int next);
extern void ydk_replay_dump(void);
static void tl_note(char kind, uint64_t a, uint64_t b); /* 調べの時系列 (起動の引数 ydk_tl) */

static uint32_t
pte_prot(uint64_t pte)
{
	uint32_t p = YDK_PROT_READ;
	if (pte & INTEL_PTE_WRITE) {
		p |= YDK_PROT_WRITE;
	}
	if (!(pte & INTEL_PTE_NX)) {
		p |= YDK_PROT_EXEC;
	}
	return p;
}

static void
uunmap(int32_t upid, uint64_t va, uint64_t size)
{
	if (ydk_host->uunmap(upid, va, size) != 0) {
		panic("ydk: user unmap failed upid %d va %#llx size %#llx", upid, va, size);
	}
}

/* Phase 1a (ydk_sptab=1): CPU ごとの umap の時間の合計 (page fault の中の host 側の時間を分けるため。shadow_ydk.c が立てる) */
int ydk_sp_measure;
static uint64_t sp_umap_ns_cpu[MAX_CPUS];
static uint64_t sp_umap_n_cpu[MAX_CPUS]; /* 回数 (read fault 1 回で umap が何回走るか) */

static inline void
sp_umap_account(uint64_t t0)
{
	int c = cpu_number();
	if (c < MAX_CPUS) {
		uint64_t ns = 0;
		absolutetime_to_nanoseconds(mach_absolute_time() - t0, &ns);
		__atomic_fetch_add(&sp_umap_ns_cpu[c], ns, __ATOMIC_RELAXED);
		__atomic_fetch_add(&sp_umap_n_cpu[c], 1, __ATOMIC_RELAXED);
	}
}

/* band_ydk.c (起動の引数 ydk_band=1) */
extern volatile int ydk_band_active;
extern void ydk_band_note(uint64_t pa);

static void
umap(int32_t upid, uint64_t va, uint64_t pa, uint32_t prot)
{
	uint64_t t0 = ydk_sp_measure ? mach_absolute_time() : 0;
	if (ydk_host->umap(upid, va, pa, PAGE_SIZE, prot) != 0) {
		panic("ydk: user map failed upid %d va %#llx pa %#llx (the host process may use this address)", upid, va, pa);
	}
	if (__improbable(ydk_band_active != 0)) {
		ydk_band_note(pa); /* band_ydk.c: band のページの中身が揃った印 */
	}
	if (t0) {
		sp_umap_account(t0);
	}
}

/*
 * [start, end) のユーザーのページの表を ydkproc に写す。表の階層ごとに、無い所はまとめて外して飛ばす。PTE の無い 4KB が
 * 続く所も 1 回の uunmap にまとめる。fresh (作ったばかりの ydkproc への全体の写し) なら何も置いていないので外さない。
 * 前は PTE の無いページごとに uunmap を呼び、fork と exit で 1 プロセスあたり 2 万回を超えていた (tools/perf/ubench)
 */
static uint64_t
user_sync_range(pmap_t pmap, int32_t upid, uint64_t start, uint64_t end, int fresh);

/* 続きの物理ページ (下の ct_*。起動の引数 ydk_contig) */
static int ydk_contig;
static bool ct_defers(pmap_t pmap, uint64_t start, uint64_t end);
/*
 * 起動の引数 ydk_bigrun=1 (ydk_contig と、ydkd-xnu の YDK_BIGVIEW=2 と組): 0 埋めの先置きの窓の中で、64KB の塊を置き終えても
 * 席を終えずに次の 16 枚を取り足し、窓の終わりにまとめて同期する。同期は物理番地でも続いた塊の並びを 1 回の umap
 * (64KB の倍数) で渡し、ホストはビュー 1 つで置く (exp/e14-view-batch: 1MB のビューは置く + 外すが 64KB の 3 分の 1)
 */
static int ydk_bigrun;

/*
 * va から 64KB の 16 枚の PTE が、物理番地の上りに続いて同じ保護なら、その頭の物理番地を返す (0 は違う)。ホストに
 * ビュー 1 つで置ける形 (ydkd-xnu の YDK_BIGVIEW=1)
 */
static inline uint64_t
run64_pa_pt(const pt_entry_t *pt)
{
	uint64_t pa0 = 0, prot0 = 0;
	for (int i = 0; i < 16; i++) {
		pt_entry_t v = pt[i];
		if (!(v & INTEL_PTE_VALID)) {
			return 0;
		}
		uint64_t pa = pte_to_pa(v), pr = (v & INTEL_PTE_WRITE) | (v & INTEL_PTE_NX);
		if (i == 0) {
			pa0 = pa;
			prot0 = pr;
		} else if (pa != pa0 + (uint64_t)i * PAGE_SIZE || pr != prot0) {
			return 0;
		}
	}
	return pa0;
}

static uint64_t
run64_pa(pmap_t pmap, uint64_t va)
{
	pd_entry_t *l2 = pmap_pde(pmap, va);
	if (l2 == NULL || !(*l2 & INTEL_PTE_VALID) || (*l2 & INTEL_PTE_PS)) {
		return 0;
	}
	pt_entry_t *pt = pmap_pte(pmap, va);
	return pt != NULL ? run64_pa_pt(pt) : 0;
}

static void
user_sync(pmap_t pmap, int32_t upid, uint64_t start, uint64_t end)
{
	user_sync_range(pmap, upid, start, end, 0);
}

/* 返すのは umap で置いたページの数 (調べるため。shadow_ydk.c の drop_all が出す) */
static void wanon_sync_note(pmap_t pmap, uint64_t start, uint64_t end);
static uint8_t wanon_rbuf[MAX_CPUS][PAGE_SIZE] __attribute__((aligned(PAGE_SIZE))); /* wanon_sync_note が退避のページを読む所 (CPU ごと。同期の錠の中) */

#define UMAP_BATCH_MAX 128
struct umap_buf {
	struct ydk_umap_ent ents[UMAP_BATCH_MAX];
	uint32_t n;
	uint32_t flags;
};

static inline void
umap_buf_flush(int32_t upid, struct umap_buf *b)
{
	if (b == NULL || b->n == 0) {
		return;
	}
	uint32_t n = b->n;
	b->n = 0;
	uint64_t ut0 = ydk_sp_measure ? mach_absolute_time() : 0;
	if (ydk_host->version >= 41 && ydk_host->umap_batch != NULL && (n > 1 || b->flags != 0)) {
		if (ydk_host->umap_batch(upid, b->ents, n, b->flags) != 0) {
			panic("ydk: user map_batch failed upid %d n %u va0 %#llx", upid, n,
			    (unsigned long long)b->ents[0].va);
		}
	} else {
		for (uint32_t i = 0; i < n; i++) {
			if (ydk_host->umap(upid, b->ents[i].va, b->ents[i].pa, b->ents[i].size, b->ents[i].prot) != 0) {
				panic("ydk: user map failed upid %d va %#llx pa %#llx size %#llx", upid,
				    (unsigned long long)b->ents[i].va, (unsigned long long)b->ents[i].pa,
				    (unsigned long long)b->ents[i].size);
			}
		}
	}
	if (ut0) {
		sp_umap_account(ut0);
	}
}

static inline void
umap_buf_push(int32_t upid, struct umap_buf *b, uint64_t va, uint64_t pa, uint64_t size, uint32_t prot)
{
	if (b == NULL) {
		if (size == PAGE_SIZE) {
			umap(upid, va, pa, prot);
		} else {
			uint64_t ut0 = ydk_sp_measure ? mach_absolute_time() : 0;
			if (ydk_host->umap(upid, va, pa, size, prot) != 0) {
				panic("ydk: user map failed upid %d va %#llx pa %#llx size %#llx", upid, va, pa, size);
			}
			if (ut0) {
				sp_umap_account(ut0);
			}
		}
		return;
	}
	if (b->n == UMAP_BATCH_MAX) {
		umap_buf_flush(upid, b);
	}
	struct ydk_umap_ent *e = &b->ents[b->n++];
	e->va = va;
	e->pa = pa;
	e->size = size;
	e->prot = prot;
	e->pad = 0;
}

static uint64_t
user_sync_range_buf(pmap_t pmap, int32_t upid, uint64_t start, uint64_t end, int fresh, struct umap_buf *ub)
{
	uint64_t nput = 0;
	if (__improbable(ydk_win_anon > 0)) {
		wanon_sync_note(pmap, start, end);
	}
	if (end > YDK_USER_MAX) {
		end = YDK_USER_MAX;
	}
	/* 共有キャッシュのビュー (影) の pmap なら、影の上のページは shadow_ydk.c に聞く */
	struct ydk_shadow_pm *sh = ydk_shadow_of(pmap);
	uint64_t va = start & ~(uint64_t)PAGE_MASK;
	while (va < end) {
		uint64_t e4 = (va + NBPML4) & ~(NBPML4 - 1);
		e4 = (e4 > end || e4 == 0) ? end : e4;
		pml4_entry_t *l4 = pmap64_pml4(pmap, va);
		/*
		 * カーネルの PML4 の欄 (窓、kext、physmap。パッチ 0005 で下半分に移した) は、どのユーザーの pmap にも
		 * カーネルの pmap と同じ値で入っている。ydkproc には写さない (ydkproc の中には置いていない)
		 */
		pml4_entry_t *k4 = pmap64_pml4(kernel_pmap, va);
		if (l4 != NULL && k4 != NULL && *l4 == *k4 && (*l4 & INTEL_PTE_VALID)) {
			va = e4;
			continue;
		}
		if (l4 == NULL || !(*l4 & INTEL_PTE_VALID)) {
			if (!fresh) {
				umap_buf_flush(upid, ub);
				uunmap(upid, va, e4 - va);
			}
			va = e4;
			continue;
		}
		uint64_t e3 = (va + NBPDPT) & ~(NBPDPT - 1);
		e3 = (e3 > end || e3 == 0) ? end : e3;
		pdpt_entry_t *l3 = pmap64_pdpt(pmap, va);
		if (l3 == NULL || !(*l3 & INTEL_PTE_VALID)) {
			if (!fresh) {
				umap_buf_flush(upid, ub);
				uunmap(upid, va, e3 - va);
			}
			va = e3;
			continue;
		}
		uint64_t e2 = (va + NBPD) & ~(NBPD - 1);
		uint64_t e2full = e2;
		e2 = (e2 > end || e2 == 0) ? end : e2;
		pd_entry_t *l2 = pmap_pde(pmap, va);
		if (l2 == NULL || !(*l2 & INTEL_PTE_VALID)) {
			/*
			 * PDE が無ければ、その 2MB には何も写っていない。2MB の塊ごと外す。superpage を外すとき、XNU は先頭の
			 * 4KB の範囲でしか TLB を消さない (本物の CPU では invlpg 1 回で大きいページが消える) ので、範囲で
			 * 切ると残りのビューが解放済みのページを指したまま残る (x1-plan.md の段 7 の監査)。physmem_unmap は
			 * 置いたビューにしか触らない
			 */
			uint64_t b2 = va & ~(uint64_t)(NBPD - 1);
			if (!fresh) {
				umap_buf_flush(upid, ub);
				uunmap(upid, b2, (e2full ? e2full : end) - b2);
			}
			va = e2;
			continue;
		}
		if (*l2 & INTEL_PTE_PS) {
			/* superpage: 範囲に掛かったら 2MB を丸ごと写し直す (保護の変更なども 4KB の範囲でしか届かない) */
			uint64_t base = pte_to_pa(*l2) & ~(uint64_t)(NBPD - 1);
			/* 書き込める時だけ「書き換えた」の印を付ける (読むだけのページを汚れと見ると、XNU が書き戻しに行く。
			 * 共有キャッシュの shared_region_pager は書き戻しを受けず panic する) */
			__atomic_fetch_or(l2, INTEL_PTE_REF | ((*l2 & INTEL_PTE_WRITE) ? INTEL_PTE_MOD : 0), __ATOMIC_RELAXED);
			for (uint64_t v = va & ~(uint64_t)(NBPD - 1); v < e2full && v != 0; v += PAGE_SIZE) {
				umap_buf_push(upid, ub, v, base + (v & (NBPD - 1)), PAGE_SIZE, pte_prot(*l2));
				nput++;
			}
			va = e2;
			continue;
		}
		pt_entry_t *pt0 = pmap_pte(pmap, va & ~(uint64_t)(NBPD - 1));
		if (pt0 == NULL) {
			if (!fresh) {
				umap_buf_flush(upid, ub);
				uunmap(upid, va, e2 - va);
			}
			va = e2;
			continue;
		}
		uint64_t hole = 0; /* PTE の無いページの並びの頭 (0 なら並びの中でない) */
		for (; va < e2; va += PAGE_SIZE) {
			uint32_t pi = (uint32_t)((va >> PAGE_SHIFT) & 0x1ffu);
			pt_entry_t *pte = &pt0[pi];
			if (!(*pte & INTEL_PTE_VALID)) {
				if (!hole) {
					hole = va;
				}
				continue;
			}
			if (hole) {
				if (!fresh) {
					umap_buf_flush(upid, ub);
					uunmap(upid, hole, va - hole);
				}
				hole = 0;
			}
			if (ydk_contig > 0 && (va & 0xffffull) == 0 && va + 0x10000ull <= e2 && va >= YDK_USER_HOST_MIN &&
			    va < 0x7FF800000000ull) {
				/* 64KB の境から 16 枚が物理番地の上りに続いて同じ保護: 1 回の umap で渡す (ホストがビュー 1 つで置く) */
				uint64_t pa0 = run64_pa_pt(&pt0[pi]);
				if (pa0 != 0) {
					uint32_t prot = pte_prot(*pte);
					uint64_t n = 1; /* 64KB の塊の数 */
					if (ydk_bigrun > 0) {
						/* 次の塊も 16 枚続きで、物理番地でもこの続き、保護も同じなら、まとめて渡す (この 2MB の中で) */
						uint64_t bits0 = *pte & (INTEL_PTE_WRITE | INTEL_PTE_NX);
						while (n < 32 && va + (n + 1) * 0x10000ull <= e2 && va + (n + 1) * 0x10000ull <= 0x7FF800000000ull) {
							uint32_t ci = pi + (uint32_t)(n * 16);
							if (run64_pa_pt(&pt0[ci]) != pa0 + n * 0x10000ull) {
								break;
							}
							pt_entry_t *q = &pt0[ci];
							if ((*q & (INTEL_PTE_WRITE | INTEL_PTE_NX)) != bits0 || pte_prot(*q) != prot) {
								break;
							}
							n++;
						}
					}
					for (uint64_t i = 0; i < n * 16; i++) {
						pt_entry_t *p2 = &pt0[pi + i];
						__atomic_fetch_or(p2, INTEL_PTE_REF | ((*p2 & INTEL_PTE_WRITE) ? INTEL_PTE_MOD : 0), __ATOMIC_RELAXED);
					}
					nput += n * 16;
					umap_buf_push(upid, ub, va, pa0, n * 0x10000ull, prot);
					if (__improbable(ydk_band_active != 0)) {
						for (uint64_t i = 0; i < n * 16; i++) {
							ydk_band_note(pa0 + i * PAGE_SIZE);
						}
					}
					va += n * 0x10000ull - PAGE_SIZE;
					continue;
				}
			}
			if (sh != NULL) {
				uint64_t nx = 0;
				int t = ydk_shadow_take(sh, va, *pte, &nx);
				if (t == 1) {
					continue; /* 影に任せる (中身と保護が同じ。ホストに置かない) */
				}
				if (t == 2) {
					va = nx - PAGE_SIZE; /* 違ったので粒を穴にし、その粒は写し終えた */
					continue;
				}
			}
			if (va < YDK_USER_HOST_MIN) {
				/* Windows のプロセスは 64KB より下に何も置けない。ゲストはそこを使えない */
				static int warned;
				if (!warned++) {
					kprintf("ydk: user page at %#llx is below the lowest host address; not mapped\n", va);
				}
				continue;
			}
			/* ホストの写しでは CPU が印を付けない。書き込めるページは書き換えたとみなす (読むだけのものは付けない) */
			extern bool ydk_shadow_in_chunk(const struct ydk_shadow_pm *s, uint64_t va);
			if (subview_mode() > 0 && va >= YDK_USER_HOST_MIN && va < 0x7FF800000000ull && !ydk_shadow_in_chunk(sh, va)) {
				uint32_t prot0 = pte_prot(*pte);
				if (prot0 == (YDK_PROT_READ | YDK_PROT_WRITE)) {
					uint64_t pa0 = pte_to_pa(*pte);
					uint64_t bits0 = *pte & (INTEL_PTE_WRITE | INTEL_PTE_NX);
					uint64_t cend = ((va | 0xffffull) + 1);
					if (cend > e2) {
						cend = e2;
					}
					uint64_t run = 1;
					while (va + run * PAGE_SIZE < cend) {
						pt_entry_t *q = &pt0[pi + (uint32_t)run];
						if (!(*q & INTEL_PTE_VALID) || (*q & (INTEL_PTE_WRITE | INTEL_PTE_NX)) != bits0 ||
						    pte_to_pa(*q) != pa0 + run * PAGE_SIZE) {
							break;
						}
						run++;
					}
					if (run >= 2) {
						for (uint64_t k = 0; k < run; k++) {
							pt_entry_t *p2 = &pt0[pi + (uint32_t)k];
							__atomic_fetch_or(p2, INTEL_PTE_REF | ((*p2 & INTEL_PTE_WRITE) ? INTEL_PTE_MOD : 0),
							    __ATOMIC_RELAXED);
						}
						umap_buf_push(upid, ub, va, pa0, run * PAGE_SIZE, prot0);
						if (__improbable(ydk_band_active != 0)) {
							for (uint64_t k = 0; k < run; k++) {
								ydk_band_note(pa0 + k * PAGE_SIZE);
							}
						}
						nput += run;
						va += run * PAGE_SIZE - PAGE_SIZE;
						continue;
					}
				}
			}
			__atomic_fetch_or(pte, INTEL_PTE_REF | ((*pte & INTEL_PTE_WRITE) ? INTEL_PTE_MOD : 0), __ATOMIC_RELAXED);
			umap_buf_push(upid, ub, va, pte_to_pa(*pte), PAGE_SIZE, pte_prot(*pte));
			nput++;
		}
		if (hole && !fresh) {
			umap_buf_flush(upid, ub);
			uunmap(upid, hole, va - hole);
		}
	}
	return nput;
}

static uint64_t
user_sync_range(pmap_t pmap, int32_t upid, uint64_t start, uint64_t end, int fresh)
{
	if (end - start <= PAGE_SIZE) {
		return user_sync_range_buf(pmap, upid, start, end, fresh, NULL);
	}
	struct umap_buf ub;
	ub.n = 0;
	ub.flags = 0;
	uint64_t n = user_sync_range_buf(pmap, upid, start, end, fresh, &ub);
	umap_buf_flush(upid, &ub);
	return n;
}

/* shadow_ydk.c から (pmap の同期の錠を持って): [start, end) を写し直す。umap で置いたページの数を返す */
uint64_t ydk_user_sync_range(pmap_t pmap, int32_t upid, uint64_t start, uint64_t end);
uint64_t
ydk_user_sync_range(pmap_t pmap, int32_t upid, uint64_t start, uint64_t end)
{
	return user_sync_range(pmap, upid, start, end, 0);
}

uint64_t ydk_user_sync_range_fresh(pmap_t pmap, int32_t upid, uint64_t start, uint64_t end);
uint64_t
ydk_user_sync_range_fresh(pmap_t pmap, int32_t upid, uint64_t start, uint64_t end)
{
	return user_sync_range(pmap, upid, start, end, 1);
}

/* replay_ydk.c / pp_snapshot / fork の間、1 ページごとの同期を止めて最後に一括同期する (12-14) */
#define RP_DEFER_SLOTS 32
static volatile int ydk_replay_defer_active;
static struct {
	thread_t th;
	pmap_t pmap;
	uint64_t lo, hi;
	uint64_t *c_vas; /* 非 NULL なら単一ページ同期の VA を収集するモード (単一スレッド fork 用) */
	uint32_t *c_n;
	uint32_t c_cap;
} rp_defer[RP_DEFER_SLOTS];

static bool
replay_defers(pmap_t pmap, uint64_t start, uint64_t end)
{
	if (__atomic_load_n(&ydk_replay_defer_active, __ATOMIC_RELAXED) == 0) {
		return false;
	}
	thread_t th = current_thread();
	for (int i = 0; i < RP_DEFER_SLOTS; i++) {
		if (rp_defer[i].th == th && rp_defer[i].pmap == pmap &&
		    start >= rp_defer[i].lo && end <= rp_defer[i].hi) {
			if (rp_defer[i].c_vas != NULL) {
				if (end - start == PAGE_SIZE && *rp_defer[i].c_n < rp_defer[i].c_cap) {
					rp_defer[i].c_vas[(*rp_defer[i].c_n)++] = start & ~(uint64_t)PAGE_MASK;
					return true;
				}
				return false;
			}
			return true;
		}
	}
	return false;
}

static int
ydk_replay_sync_begin_range(pmap_t pmap, uint64_t lo, uint64_t hi)
{
	thread_t th = current_thread();
	for (int i = 0; i < RP_DEFER_SLOTS; i++) {
		thread_t z = THREAD_NULL;
		if (__atomic_compare_exchange_n(&rp_defer[i].th, &z, th, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
			rp_defer[i].lo = lo;
			rp_defer[i].hi = hi;
			rp_defer[i].c_vas = NULL;
			rp_defer[i].c_n = NULL;
			rp_defer[i].c_cap = 0;
			rp_defer[i].pmap = pmap;
			__atomic_fetch_add(&ydk_replay_defer_active, 1, __ATOMIC_RELEASE);
			return i;
		}
	}
	return -1;
}

static int
ydk_replay_sync_begin_collect(pmap_t pmap, uint64_t *vas, uint32_t cap, uint32_t *n_out)
{
	thread_t th = current_thread();
	for (int i = 0; i < RP_DEFER_SLOTS; i++) {
		thread_t z = THREAD_NULL;
		if (__atomic_compare_exchange_n(&rp_defer[i].th, &z, th, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
			*n_out = 0;
			rp_defer[i].lo = 0;
			rp_defer[i].hi = UINT64_MAX;
			rp_defer[i].c_vas = vas;
			rp_defer[i].c_n = n_out;
			rp_defer[i].c_cap = cap;
			rp_defer[i].pmap = pmap;
			__atomic_fetch_add(&ydk_replay_defer_active, 1, __ATOMIC_RELEASE);
			return i;
		}
	}
	return -1;
}

int ydk_replay_sync_begin(pmap_t pmap);
int
ydk_replay_sync_begin(pmap_t pmap)
{
	return ydk_replay_sync_begin_range(pmap, 0, UINT64_MAX);
}

static void
replay_sync_end_slot(int slot)
{
	if (slot < 0 || slot >= RP_DEFER_SLOTS) {
		return;
	}
	rp_defer[slot].pmap = PMAP_NULL;
	rp_defer[slot].lo = 0;
	rp_defer[slot].hi = 0;
	rp_defer[slot].c_vas = NULL;
	rp_defer[slot].c_n = NULL;
	rp_defer[slot].c_cap = 0;
	__atomic_fetch_sub(&ydk_replay_defer_active, 1, __ATOMIC_RELEASE);
	__atomic_store_n(&rp_defer[slot].th, THREAD_NULL, __ATOMIC_RELEASE);
}

extern void ydk_pmap_sync_lock(pmap_t pmap);
extern void ydk_pmap_sync_unlock(pmap_t pmap);

static void
replay_sync_flush_impl(int slot, pmap_t pmap, uint64_t *vas, uint32_t n, int fresh, int prefetch)
{
	if (slot < 0) {
		return;
	}
	replay_sync_end_slot(slot);
	if (n == 0) {
		return;
	}
	int idx = upmap_slot_fast(pmap);
	if (idx < 0 || upmap[idx].upid <= 0 || upmap[idx].dying) {
		return;
	}
	int32_t upid = upmap[idx].upid;
	/* 昇順に並べて隣接ページを 1 回の user_sync_range にまとめる (挿入ソート、n <= 513) */
	for (uint32_t i = 1; i < n; i++) {
		uint64_t v = vas[i];
		uint32_t j = i;
		while (j > 0 && vas[j - 1] > v) {
			vas[j] = vas[j - 1];
			j--;
		}
		vas[j] = v;
	}
	ydk_pmap_sync_lock(pmap);
	struct umap_buf ub;
	ub.n = 0;
	ub.flags = prefetch ? YDK_UMAP_F_PREFETCH : 0;
	uint32_t i = 0;
	while (i < n) {
		uint64_t lo = vas[i], hi = lo + PAGE_SIZE;
		i++;
		while (i < n && vas[i] <= hi) {
			if (vas[i] == hi) {
				hi += PAGE_SIZE;
			}
			i++;
		}
		(void)user_sync_range_buf(pmap, upid, lo, hi, fresh, &ub);
	}
	umap_buf_flush(upid, &ub);
	ydk_pmap_sync_unlock(pmap);
}

void ydk_replay_sync_flush_ex(int slot, pmap_t pmap, uint64_t *vas, uint32_t n, int prefetch);
void
ydk_replay_sync_flush_ex(int slot, pmap_t pmap, uint64_t *vas, uint32_t n, int prefetch)
{
	replay_sync_flush_impl(slot, pmap, vas, n, 1, prefetch);
}

void ydk_replay_sync_flush(int slot, pmap_t pmap, uint64_t *vas, uint32_t n);
void
ydk_replay_sync_flush(int slot, pmap_t pmap, uint64_t *vas, uint32_t n)
{
	ydk_replay_sync_flush_ex(slot, pmap, vas, n, 0);
}

/* pmap_sync.c から: ユーザーの pmap の [start, end) が変わった */
extern bool ydk_pmap_protect_consume(pmap_t pmap, uint64_t start, uint64_t end, uint32_t *keep_mask);

static bool
range_has_superpage(pmap_t pmap, uint64_t start, uint64_t end)
{
	if (end > YDK_USER_MAX) {
		end = YDK_USER_MAX;
	}
	for (uint64_t va = start & ~(uint64_t)PAGE_MASK; va < end;) {
		pml4_entry_t *l4 = pmap64_pml4(pmap, va);
		if (l4 == NULL || !(*l4 & INTEL_PTE_VALID)) {
			uint64_t e4 = (va + NBPML4) & ~(NBPML4 - 1);
			va = (e4 > end || e4 == 0) ? end : e4;
			continue;
		}
		pdpt_entry_t *l3 = pmap64_pdpt(pmap, va);
		if (l3 == NULL || !(*l3 & INTEL_PTE_VALID)) {
			uint64_t e3 = (va + NBPDPT) & ~(NBPDPT - 1);
			va = (e3 > end || e3 == 0) ? end : e3;
			continue;
		}
		pd_entry_t *l2 = pmap_pde(pmap, va);
		if (l2 != NULL && (*l2 & INTEL_PTE_VALID) && (*l2 & INTEL_PTE_PS)) {
			return true;
		}
		uint64_t e2 = (va + NBPD) & ~(NBPD - 1);
		va = (e2 > end || e2 == 0) ? end : e2;
	}
	return false;
}

void ydk_user_pmap_sync(pmap_t pmap, uint64_t start, uint64_t end);
void
ydk_user_pmap_sync(pmap_t pmap, uint64_t start, uint64_t end)
{
	if (ct_defers(pmap, start, end) || replay_defers(pmap, start, end)) {
		return; /* 続きのページ / replay を置いている途中: 置き終えた時にまとめて流す */
	}
	int i = upmap_slot_fast(pmap);
	if (i >= 0 && upmap[i].upid > 0 && !upmap[i].dying) {
		uint32_t km = 0;
		if (end - start > PAGE_SIZE && !upmap[i].has_wanon && !upmap[i].has_wspill &&
		    ydk_pmap_protect_consume(pmap, start, end, &km)) {
			if (!range_has_superpage(pmap, start, end)) {
				uint64_t e = end > YDK_USER_MAX ? YDK_USER_MAX : end;
				uint64_t s = start & ~(uint64_t)PAGE_MASK;
				if (e > s && ydk_host->uprotect(upmap[i].upid, s, e - s, km) == 0) {
					return;
				}
			}
			(void)user_sync_range(pmap, upmap[i].upid, start, end, 1);
			return;
		}
		user_sync(pmap, upmap[i].upid, start, end);
	}
}

/* shadow_ydk.c の ydk_pmap_terminating から (パッチ 0021。同期の錠の外): 地図を壊し始めた */
void ydk_user_pmap_dying(pmap_t pmap);
void
ydk_user_pmap_dying(pmap_t pmap)
{
	int i = upmap_slot_fast(pmap);
	if (i >= 0) {
		upmap[i].dying = 1;
	}
}

/*
 * ydkproc の中で Windows が使っている範囲 (DLL、CFG の bitmap などの予約、ydkproc 自身) を、ゲストの地図で先に取る
 * (アクセスできない、ユーザーが外せないメモリ)。XNU がそこをゲストに配ると ydkproc に置けない (umap が失敗して
 * panic)。Windows の配置は起動ごとに 1 度決まり、どの ydkproc でも同じ (DLL と同じ) なので、fork の子とも合う。
 * 4GB より下は __PAGEZERO の中なので飛ばす。地図の項目とぶつかる所 (共有領域の中の DLL など) は 64KB まで分けて、
 * 空いている所だけを取る
 */
/*
 * 起動の引数 ydk_resfast=1: 予約に断られた範囲が、もうすき間なく地図の項目で埋まっていれば (fork の子は親の予約を
 * VM_INHERIT_COPY で受け継ぐ)、割らずに終える。前の形は 64KB まで半分に割って試し続け、fork の子 1 つで約 2.8 ms
 * 掛かっていた (internal/design/perf-3.md の 22)。埋まっている時は割った先もみな断られるので、結果は同じ
 */
static int ydk_resfast = -1;

static void
reserve_range(vm_map_t map, uint64_t a, uint64_t b)
{
	if (b <= a) {
		return;
	}
	if (ydk_resfast < 0) {
		int v = 0;
		(void)PE_parse_boot_argn("ydk_resfast", &v, sizeof(v));
		ydk_resfast = v > 0;
	}
	/* fork の子は親の予約を VM_INHERIT_COPY で受け継いでいるため、共有ロックで先に確認して排他 vm_map_enter を省く */
	if (ydk_resfast > 0 && vm_map_check_protection(map, a, b, VM_PROT_NONE, VM_SANITIZE_CALLER_USERACC)) {
		return;
	}
	vm_map_offset_t addr = a;
	kern_return_t kr = vm_map_enter(map, &addr, b - a, 0, VM_MAP_KERNEL_FLAGS_FIXED_PERMANENT(), VM_OBJECT_NULL, 0,
	    FALSE, VM_PROT_NONE, VM_PROT_NONE, VM_INHERIT_COPY);
	if (kr == KERN_SUCCESS || b - a <= 0x10000) {
		return;
	}
	uint64_t mid = (a + (b - a) / 2) & ~(uint64_t)0xffff;
	if (mid <= a || mid >= b) {
		return;
	}
	reserve_range(map, a, mid);
	reserve_range(map, mid, b);
}

static void
reserve_host_busy(vm_map_t map, int32_t upid, int unlocked)
{
	static uint64_t r_static[2 * 512];
	uint64_t *r = r_static;
	int heap = 0;
	if (unlocked) {
		r = kalloc_data(sizeof(uint64_t) * 2 * 512, Z_WAITOK);
		if (r != NULL) {
			heap = 1;
		} else {
			/* 万が一確保できなければ static を使うため呼び出し元で直列化は不要なサイズに落とす */
			return;
		}
	}
	int32_t n = ydk_host->ubusy(upid, r, 512);
	for (int32_t i = 0; i < n; i++) {
		uint64_t a = r[2 * i] & ~(uint64_t)PAGE_MASK, b = (r[2 * i + 1] + PAGE_MASK) & ~(uint64_t)PAGE_MASK;
		if (a < 0x100000000ULL) {
			a = 0x100000000ULL;
		}
		if (b > YDK_USER_MAX) {
			b = YDK_USER_MAX;
		}
		reserve_range(map, a, b);
	}
	if (heap) {
		kfree_data(r, sizeof(uint64_t) * 2 * 512);
	}
}

/*
 * pmap の ydkproc (無ければ作り、それまでのページの表を全部写す)。表に載せるのは錠 (ydk_upmap_mtx) の中で 1 つずつ。表に
 * 載せることと全部を写すことは pmap の同期の錠 (pmap_sync.c) の中でする: ほかの CPU のその pmap の同期は、その前なら
 * 全部の写しに含まれ、後なら表から upid を見つける
 */
static LCK_GRP_DECLARE(ydk_user_lck_grp, "ydk_user");
static LCK_MTX_DECLARE(ydk_upmap_mtx, &ydk_user_lck_grp);
static LCK_MTX_DECLARE(ydk_wanon_mat_mtx, &ydk_user_lck_grp);

/*
 * デバッガーが書いた番地 (パッチ 0036。debugserver の mach_vm_write がほかの task に書いた所 = ブレークポイント)。
 * そこで起きた int3 は、書き換えた %gs の命令や sidt と見なさずにデバッガーへ渡す (ydk_gs_int3_emulate などを跳ばす)。
 * ホストの側 (書き換えた syscall と %gs の判定をホストがする) にも知らせる (host ops 版 34 の udbg_site)。
 * 表は全体で YDK_DBGS_N 個の輪 (古いものから上書き)。process が終われば upid ごとに消す (ydk_user_pmap_destroy)
 */
#define YDK_DBGS_N 512
static struct {
	int32_t upid;
	uint64_t lo, hi;
} ydk_dbgs[YDK_DBGS_N];
static uint32_t ydk_dbgs_next;
static LCK_SPIN_DECLARE(ydk_dbgs_lck, &ydk_user_lck_grp);

void ydk_vm_write_note(vm_map_t map, mach_vm_address_t addr, mach_vm_size_t size);
void
ydk_vm_write_note(vm_map_t map, mach_vm_address_t addr, mach_vm_size_t size)
{
	if (size == 0 || size > 16) {
		return; /* ブレークポイントは 1 バイト。大きな書き込み (メモリの書き換え) は覚えない */
	}
	int32_t upid = upid_of(vm_map_pmap(map));
	if (upid <= 0) {
		return;
	}
	lck_spin_lock(&ydk_dbgs_lck);
	int dup = 0;
	for (int i = 0; i < YDK_DBGS_N; i++) {
		if (ydk_dbgs[i].upid == upid && ydk_dbgs[i].lo == addr && ydk_dbgs[i].hi == addr + size) {
			dup = 1;
			break;
		}
	}
	if (!dup) {
		uint32_t k = ydk_dbgs_next++ % YDK_DBGS_N;
		ydk_dbgs[k].upid = upid;
		ydk_dbgs[k].lo = addr;
		ydk_dbgs[k].hi = addr + size;
	}
	lck_spin_unlock(&ydk_dbgs_lck);
	if (!dup && ydk_host->version >= 34 && ydk_host->udbg_site) {
		ydk_host->udbg_site(upid, addr, size);
	}
	static int logged;
	if (!dup && logged < 40) {
		logged++;
		kprintf("ydk: デバッガーが upid %d の %#llx に %llu バイト書いた (%d 回目)\n", upid, (unsigned long long)addr,
		    (unsigned long long)size, logged);
	}
}

/* rip (int3 の番地) がデバッガーの書いた所か */
static bool
ydk_dbg_site(int32_t upid, uint64_t at)
{
	if (upid <= 0) {
		return false;
	}
	bool hit = false;
	lck_spin_lock(&ydk_dbgs_lck);
	for (int i = 0; i < YDK_DBGS_N; i++) {
		if (ydk_dbgs[i].upid == upid && at >= ydk_dbgs[i].lo && at < ydk_dbgs[i].hi) {
			hit = true;
			break;
		}
	}
	lck_spin_unlock(&ydk_dbgs_lck);
	return hit;
}

static void
ydk_dbgs_forget(int32_t upid)
{
	lck_spin_lock(&ydk_dbgs_lck);
	for (int i = 0; i < YDK_DBGS_N; i++) {
		if (ydk_dbgs[i].upid == upid) {
			ydk_dbgs[i].upid = 0;
		}
	}
	lck_spin_unlock(&ydk_dbgs_lck);
}

/* 既に登録されている pmap のスロット番号 (無ければ -1)。init_done を待たない */
static int
upmap_slot_of(pmap_t pmap)
{
	int hi = __atomic_load_n(&upmap_hi, __ATOMIC_ACQUIRE);
	for (int i = 0; i < hi; i++) {
		if (__atomic_load_n(&upmap[i].pmap, __ATOMIC_ACQUIRE) == pmap) {
			return i;
		}
	}
	return -1;
}

static int32_t
upid_wait_slot(int slot)
{
	while (!__atomic_load_n(&upmap[slot].init_done, __ATOMIC_ACQUIRE)) {
		assert_wait((event_t)&upmap[slot], THREAD_UNINT);
		if (__atomic_load_n(&upmap[slot].init_done, __ATOMIC_ACQUIRE)) {
			clear_wait(current_thread(), THREAD_AWAKENED);
			break;
		}
		thread_block(THREAD_CONTINUE_NULL);
	}
	return upmap[slot].upid;
}

static bool ydk_veh_for_self(void);

/*
 * 起動の引数 ydk_keepro=1 (既定 0。12-16): fork の子の ydkproc に、前の同じ親の子が使ったものを頼む。そこに残してある読むだけの
 * ビューは、同じ物理ページを置こうとした時だけ使われ、残りは走る前に外される (ydkd-xnu の uproc.c の keep_touch)
 */
extern int ydk_proc_did_exec(void *p);
extern int ydk_proc_ppid(void *p);
static int ydk_keepro = -1;

static uint32_t
keepro_hint(pmap_t pmap)
{
	if (ydk_keepro < 0) {
		int v = 0;
		(void)PE_parse_boot_argn("ydk_keepro", &v, sizeof(v));
		ydk_keepro = v > 0 && ydk_host->version >= 41 && ydk_host->uproc_create_ex != NULL && ydk_host->umap_batch != NULL;
	}
	if (ydk_keepro <= 0 || current_map()->pmap != pmap) {
		return 0;
	}
	void *p = get_bsdtask_info(current_task());
	int ppid = (p != NULL && !ydk_proc_did_exec(p)) ? ydk_proc_ppid(p) : 0;
	return ppid > 0 && ppid < (1 << (32 - YDK_UCREATE_FORK_SHIFT)) ? (uint32_t)ppid : 0;
}

/* 置き終えた: まだ確かめていないビューを全部外させる (ほかの CPU の同期と重ならないように同期の錠の中で) */
static void
keepro_done(pmap_t pmap, int32_t upid)
{
	if (ydk_keepro > 0 && upid > 0) {
		ydk_pmap_sync_lock(pmap);
		(void)ydk_host->umap_batch(upid, NULL, 0, YDK_UMAP_F_KEEP_DONE);
		ydk_pmap_sync_unlock(pmap);
	}
}

static int32_t
upid_get(pmap_t pmap)
{
	int32_t upid = upid_of(pmap);
	if (upid > 0) {
		return upid;
	}
	int existing = upmap_slot_of(pmap);
	if (existing >= 0) {
		return upid_wait_slot(existing);
	}
	/* ホストのプロセスを作るのは時間がかかる (数十 ms) ので、錠の外で。ほかが先に作っていたら、こちらのは捨てる */
	tl_note('T', 0, 0);
	int use_veh = (ydk_host->trap_debug == 0) || (ydk_host->trap_debug == 2 && ydk_veh_for_self());
	uint32_t khint = use_veh ? 0 : keepro_hint(pmap);
	int32_t mine = (use_veh && ydk_host->version >= 40 && ydk_host->uproc_create_ex != NULL) ?
	    ydk_host->uproc_create_ex(YDK_UCREATE_VEH) :
	    khint ? ydk_host->uproc_create_ex(khint << YDK_UCREATE_FORK_SHIFT) : ydk_host->uproc_create();
	tl_note('a', (uint64_t)mine, 0);
	if (mine <= 0) {
		panic("ydk: cannot create the host process for a user address space");
	}
	int lazy_on = lazy_sync_mode();
	int unlock_on = upid_unlock_mode();
	lck_mtx_lock(&ydk_upmap_mtx);
	existing = upmap_slot_of(pmap);
	if (existing >= 0) {
		lck_mtx_unlock(&ydk_upmap_mtx);
		ydk_host->uproc_destroy(mine);
		return upid_wait_slot(existing);
	}
	upid = mine;
	int slot = -1;
	for (int i = 0; i < MAX_UPMAP; i++) {
		if (upmap[i].pmap == NULL) {
			slot = i;
			break;
		}
	}
	if (slot < 0) {
		panic("ydk: too many user address spaces");
	}
	if (slot >= upmap_hi) {
		__atomic_store_n(&upmap_hi, slot + 1, __ATOMIC_RELEASE); /* pmap を載せる前に (upid_of が見落とさない) */
	}
	upmap[slot].upid = upid;
	upmap[slot].dying = 0;
	upmap[slot].lazy_synced = (lazy_on > 0) ? 1 : 0;
	upmap[slot].has_wanon = 0;
	upmap[slot].has_wspill = 0;
	upmap[slot].mat_busy = 0;
	upmap[slot].is_veh = (uint8_t)use_veh;
	upmap[slot].wa = NULL;
	upmap[slot].mmap_hint = 0;
	upmap[slot].init_done = unlock_on ? 0 : 1;
	if (unlock_on) {
		__atomic_store_n(&upmap[slot].pmap, pmap, __ATOMIC_RELEASE);
		lck_mtx_unlock(&ydk_upmap_mtx);
		ydk_pmap_sync_lock(pmap);
		if (lazy_on <= 0) {
			user_sync_range(pmap, upid, 0, YDK_USER_MAX, 1);
		} else {
			__atomic_fetch_add(&lazy_sync_skips, 1, __ATOMIC_RELAXED);
		}
		ydk_pmap_sync_unlock(pmap);
		tl_note('b', 0, 0);
		if (current_map()->pmap == pmap) {
			reserve_host_busy(current_map(), upid, 1);
		}
		__atomic_store_n(&upmap[slot].init_done, 1, __ATOMIC_RELEASE);
		thread_wakeup((event_t)&upmap[slot]);
	} else {
		ydk_pmap_sync_lock(pmap);
		__atomic_store_n(&upmap[slot].pmap, pmap, __ATOMIC_RELEASE);
		if (lazy_on <= 0) {
			user_sync_range(pmap, upid, 0, YDK_USER_MAX, 1); /* 作ったばかりの ydkproc には何も置いていない */
		} else {
			__atomic_fetch_add(&lazy_sync_skips, 1, __ATOMIC_RELAXED);
		}
		ydk_pmap_sync_unlock(pmap);
		tl_note('b', 0, 0);
		if (current_map()->pmap == pmap) {
			/*
			 * 地図の項目を作る (vm_map_enter)。ここで写すページは無い (アクセスできない予約)。範囲の表は static なので
			 * mutex の中で
			 */
			reserve_host_busy(current_map(), upid, 0);
		}
		lck_mtx_unlock(&ydk_upmap_mtx);
	}
	tl_note('c', 0, 0);
	if (current_map()->pmap == pmap) {
		/* fork の子など: 地図に共有領域が入っていれば、共有キャッシュのビューを置く (shadow_ydk.c) */
		ydk_shadow_new_pmap(pmap, upid);
	}
	tl_note('d', 0, 0);
	return upid;
}

/*
 * 共有領域の mapping の範囲 (スライドを足した番地) と種類。フォルトの分け (fault_classify) で、共有領域の読みが
 * __TEXT / __DATA_CONST / __DATA / __LINKEDIT のどれかを数えるため (__DATA_CONST の影を作るかを決める。7.5)。
 * 種類: 0 実行できる (__TEXT)、1 slide info があり初めは読むだけ (__DATA_CONST)、2 slide info があり書ける (__DATA)、
 * 3 そのほか (__LINKEDIT)
 */
#define FC_SRMAPS 64
static struct {
	uint64_t lo, hi;
	uint8_t kind;
} fc_srmaps[FC_SRMAPS];
static uint32_t fc_nsr;

static void
fc_note_sr_maps(const struct shared_file_mapping_slide_np *maps, uint32_t count, uint32_t slide)
{
	if (fc_nsr != 0) {
		return; /* 最初の共有領域だけ (ほかのキャッシュは数えない) */
	}
	for (uint32_t i = 0; i < count && i < FC_SRMAPS; i++) {
		uint8_t k = (maps[i].sms_init_prot & VM_PROT_EXECUTE) ? 0 :
		    maps[i].sms_slide_size ? ((maps[i].sms_init_prot & VM_PROT_WRITE) ? 2 : 1) : 3;
		fc_srmaps[i].lo = maps[i].sms_address + slide;
		fc_srmaps[i].hi = maps[i].sms_address + slide + maps[i].sms_size;
		fc_srmaps[i].kind = k;
	}
	__atomic_store_n(&fc_nsr, count < FC_SRMAPS ? count : FC_SRMAPS, __ATOMIC_RELEASE);
}

/* va が共有キャッシュの mapping の中なら種類 (0〜3)、外なら -1 (replay_ydk.c が使う) */
int ydk_sr_kind(uint64_t va);
int
ydk_sr_kind(uint64_t va)
{
	uint32_t n = __atomic_load_n(&fc_nsr, __ATOMIC_ACQUIRE);
	for (uint32_t i = 0; i < n; i++) {
		if (va >= fc_srmaps[i].lo && va < fc_srmaps[i].hi) {
			return fc_srmaps[i].kind;
		}
	}
	return -1;
}

/*
 * patches/xnu/0007 から: 共有キャッシュのスライド。XNU が乱数で選んだ slide から 2MB ずつ (max_slide で巡回して) 試し、
 * どの mapping も今のプロセスの ydkproc で空いている最初のものを返す (Windows の DLL は起動ごとに場所が変わり、
 * キャッシュの範囲の中にある)。見つからなければ XNU の選んだまま返す (後で写すときに panic して名指しする)
 */
uint32_t ydk_shared_region_slide(uint32_t slide, uint32_t max_slide, const struct shared_file_mapping_slide_np *maps,
    uint32_t count);
uint32_t
ydk_shared_region_slide(uint32_t slide, uint32_t max_slide, const struct shared_file_mapping_slide_np *maps,
    uint32_t count)
{
	int32_t upid = upid_of(current_map()->pmap);
	if (upid <= 0 || count == 0) {
		return slide;
	}
	const uint32_t step = 0x200000;
	uint32_t tries = max_slide / step + 1;
	/*
	 * 版 26: XNU の乱数の slide から始めず、0 から試す (起動の引数 ydk_slide_random=1 で前のとおり)。スライドが Windows の
	 * DLL の置き場所だけで決まり、同じ Windows の起動の間は変わらないので、スライドを当てた __DATA_CONST の影の
	 * ファイル (ydkd-xnu の shadow.c) を作り直さずに使える
	 */
	static int slide_random = -1;
	if (slide_random < 0) {
		int v = 0;
		slide_random = PE_parse_boot_argn("ydk_slide_random", &v, sizeof(v)) ? v : 0;
	}
	if (!slide_random) {
		slide = 0;
	}
	for (uint32_t k = 0; k < tries; k++) {
		/* 共有キャッシュのビューを使うなら 64KB の倍数 (ビューの頭を Windows の割り当ての単位にそろえる。shadow_ydk.c) */
		uint32_t align = ydk_shadow_slide_align() ? 0xffff : 0xfff;
		uint32_t s = max_slide ? (uint32_t)(((uint64_t)slide + (uint64_t)k * step) % max_slide) & ~align : 0;
		uint32_t i;
		for (i = 0; i < count; i++) {
			if (ydk_host->ufree(upid, maps[i].sms_address + s, maps[i].sms_size) != 0) {
				break;
			}
		}
		if (i == count) {
			kprintf("ydk: shared cache slide %#x (asked %#x, max %#x)\n", s, slide, max_slide);
			fc_note_sr_maps(maps, count, s);
			return s;
		}
		if (max_slide == 0) {
			break;
		}
	}
	kprintf("ydk: no shared cache slide is free of host mappings (max %#x)\n", max_slide);
	return slide;
}

/* --- ユーザーのスレッド --- */

struct ydk_uthread {
	thread_t th;
	int32_t upid, utid;
	volatile int pending;
	struct ydk_uevent ev;
	uint64_t strace_no; /* 起動の引数 ydk_strace: 戻り値を出す syscall の番号 (0 なら出さない) */
	uint64_t strace_stat; /* stat64 系の結果の置き場 (戻るときに st_size と st_mode を出す) */
	uint64_t strace_path; /* ydk_strace_err: パスの番地 (誤りで戻った時だけ出す) */
	uint64_t strace_name; /* ydk_strace_err: setxattr 系の属性の名前の番地 */
	uint8_t strace_err;   /* ydk_strace_err: 入口では出さず、誤りで戻った時だけ出す */
	int strace_mib[4];    /* ydk_strace_err: sysctl の MIB の頭 (誤りで戻った時に出す) */
	/* syscall のやり直しの向け直し (sys_restart_target): 調べた rip と、向け直す先 (0 なら向け直さない) */
	uint64_t rs_from, rs_to;
	/* 続けての書き込みのフォルトの先置き (fault_around): 最後に書きで置いたページと、続けて隣を踏んだ回数 */
	uint64_t fa_last;
	uint32_t fa_seq;
	/* 続けてのファイルの読みのフォルトの先置き (ydk_faround_file=1): 最後に読みで置いたページと、続けて隣を踏んだ回数 */
	uint64_t fr_last;
	uint32_t fr_seq;
	/* ydk_protfault=1: VM_PROT_COPY つきの mach_vm_protect に入る時に PTE のあったページ (pp_lo から 64 ページまで) */
	uint64_t pp_lo, pp_hi, pp_bits;
	pmap_t pp_pmap;
	int pp_dslot; /* rp_defer の枠 + 1 (0 は未使用。全ページ RO の時のみ unmap を遅延し prot_prefault で一括同期) */
	/* ydk_forkcow=1: fork から戻った後にこのスレッドが書いたページ (次の fork の戻りで書きで先に解く) */
	uint64_t fc_va[64];
	uint32_t fc_n;
	uint32_t fc_runs;
	uint8_t fc_rec;
	/* 単一スレッド fork の pmap 同期集約: 親の 50+ 回の RO 降格 + forkcow の RW 昇格を 1 回の umap_batch にまとめる (12-14) */
	int fk_dslot;
	pmap_t fk_pmap;
	uint32_t fk_nvas;
	uint64_t fk_vas[256];
	/* alloc_prof: 直近の無名確保 8 件を控え、50ms 以内の初回フォルト位置を学習して次回先置き (12-14) */
#define YDK_AP_RING 8
	struct {
		pmap_t pmap;
		uint64_t base, end, t0;
		uint32_t tag, npg, cs_id;
	} ap_rec[YDK_AP_RING];
	uint8_t ap_cur, ap_n;
	/* ydk_contig: トラップの道の前に取った続きのページの席の番号 + 1 (0 は無い。fault_around が引き継ぐ) */
	int32_t ct_pre;
	/* 起動の引数 ydk_scstat: 今の syscall の表の番号 + 1 (0 は数えていない) と入った時刻 */
	uint32_t sc_idx;
	uint64_t sc_t0;
	/* ydk_scstat: ulock (515 / 516 / 544) なら operation の表 (ul_tab) の番号 + 1 (0 は ulock でない) */
	uint32_t sc_ul;
	/* ydk_scstat=3: 引数の表 (sa_tab) に入れる鍵 (0 は入れない)。kevent_id は戻りの数を足すので戻る時に入れる */
	uint32_t sc_akey;
	/* 起動の引数 ydk_simdev: 今の stat 系のパスと結果の置き場 (0 は見ない)、このスレッドが stat した dyld_sim の st_dev */
	uint64_t sd_path, sd_buf;
	int32_t sd_dev;
	uint8_t sd_have;
	/* 長いフォルトの見本 (fs_*): 入れた表の番号 + 1 (0 は入れていない) */
	int fs_slot;
	/* レジスタを後で取ったフォルトの rip (戻る時に PCB の rip と比べる。lazy_* の所) */
	uint64_t lazy_rip;
	/* ydk_lazy_sync=1/2: 無限ループ防止のため直前にオンデマンド同期した (va_page, err) を覚える */
	uint64_t lazy_last_va;
	uint64_t lazy_last_err;
	/* VEH/Hybrid + ydk_lazy_sync: このスレッドで ydkproc へ同期済みのスタック範囲 [lo, hi) */
	uint64_t veh_stack_lo, veh_stack_hi;
	/* ydk_kslot=1: 見張る枠の state の番地 (host の uslot が返したもの) と、それを引いた時の upid / utid */
	volatile int32_t *ks_state;
	int32_t ks_upid, ks_utid;
	/*
	 * ydk_kspin_adapt=1: urun した時刻 (rdtsc。0 は測っていない)、urun から次のトラップまでの間隔のならし (rdtsc の数。0 は
	 * 分からない)、長いと見て空回りを飛ばした回数 (16 回に 1 回は試す)
	 */
	uint64_t ks_t_run;
	uint64_t ks_gap;
	uint32_t ks_probe;
};

/*
 * 長いフォルトが何を待っているかの見本 (internal/design/perf-3.md の 6。1 ms 以上のフォルトの 2〜3% が XNU の時間の 2/3 で、
 * ディスクの時間では説明がつかない)。user_trap でフォルトを処理している間、そのスレッドを表に入れておき、CPU 0 の
 * ydk_timer_check から 1 ms ごとに、1 ms を超えて処理中のものの状態を数える: 走っている / 走れるのに CPU を待つ /
 * 待ち (block_hint ごと。hint の無い待ちは wait_event の番地の上位)。30 秒ごとに ydk_fc の行と一緒に出す。
 * 読むのは錠なしの覗き見 (見本なので揺れてよい)。スレッドの取り違えは thread_id で弾く。
 * 限界: ホストの取り決め (ディスクの読みなど) の中で待つスレッドは「走る」に数える (CPU 0 がその中なら見本も取れない)。
 * 起動の引数 ydk_fs=1 の時だけ
 */
#define FS_SLOTS 256
#define FS_HINTS 0x30
#define FS_EVS 24
static thread_t fs_thread[FS_SLOTS];
static uint64_t fs_tid[FS_SLOTS], fs_start[FS_SLOTS];
static uint64_t fs_samples, fs_running, fs_runnable, fs_other, fs_hint[FS_HINTS];
static struct {
	uint64_t ev, n;
} fs_ev[FS_EVS];
static uint64_t fs_last, fs_1ms;
/* カーネルの錠 (hint 1) を待っているスレッドの止まった所の呼び出しの鎖 (戻り番地 FS_STK 段) の上位 */
#define FS_STK 7
#define FS_SIGS 16
static struct {
	uint64_t ret[FS_STK], n;
} fs_sig[FS_SIGS];

static void
fs_note_stack(thread_t th)
{
	vm_offset_t kstack = th->kernel_stack;
	if (!kstack) {
		return;
	}
	struct x86_kernel_state *ks = STACK_IKS(kstack);
	uint64_t r[FS_STK] = {0};
	r[0] = ks->k_rip;
	uint64_t lo = kstack, hi = kstack + kernel_stack_size, fp = ydk_xnu_addr(ks->k_rbp);
	for (int i = 1; i < FS_STK; i++) {
		if (fp < lo || fp > hi - 16 || (fp & 7)) {
			break;
		}
		volatile uint64_t *f = (volatile uint64_t *)(uintptr_t)fp;
		r[i] = f[1];
		uint64_t nx = ydk_xnu_addr(f[0]);
		if (nx <= fp) {
			break;
		}
		fp = nx;
	}
	int k, lo_k = 0;
	for (k = 0; k < FS_SIGS && memcmp(fs_sig[k].ret, r, sizeof(r)) != 0; k++) {
		if (fs_sig[k].n < fs_sig[lo_k].n) {
			lo_k = k;
		}
	}
	if (k == FS_SIGS) {
		k = lo_k;
		memcpy(fs_sig[k].ret, r, sizeof(r));
		fs_sig[k].n = 0;
	}
	fs_sig[k].n++;
}

/* 起動の引数 ydk_fs=1 の時だけ見本を取る (既定は取らない。調べる時だけ) */
static int fs_on = -1;

static bool
fs_enabled(void)
{
	if (fs_on < 0) {
		uint32_t v = 0;
		(void)PE_parse_boot_argn("ydk_fs", &v, sizeof(v));
		fs_on = v ? 1 : 0;
	}
	return fs_on == 1;
}

static void
fs_enter(struct ydk_uthread *u, thread_t th)
{
	if (!u || !fs_enabled()) {
		return;
	}
	for (int i = 0; i < FS_SLOTS; i++) {
		thread_t exp = NULL;
		if (fs_thread[i] == NULL && __atomic_compare_exchange_n(&fs_thread[i], &exp, th, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
			fs_tid[i] = th->thread_id;
			__atomic_store_n(&fs_start[i], mach_absolute_time(), __ATOMIC_RELEASE);
			u->fs_slot = i + 1;
			return;
		}
	}
}

static void
fs_leave(struct ydk_uthread *u)
{
	if (!u || !u->fs_slot) {
		return;
	}
	int i = u->fs_slot - 1;
	u->fs_slot = 0;
	__atomic_store_n(&fs_start[i], 0, __ATOMIC_RELEASE);
	__atomic_store_n(&fs_thread[i], NULL, __ATOMIC_RELEASE);
}

void ydk_fault_sample(void);
void
ydk_fault_sample(void)
{
	if (cpu_number() != 0 || !fs_enabled()) {
		return;
	}
	uint64_t now = mach_absolute_time();
	if (!fs_1ms) {
		nanoseconds_to_absolutetime(1000000, &fs_1ms);
	}
	if (now - fs_last < fs_1ms) {
		return;
	}
	fs_last = now;
	for (int i = 0; i < FS_SLOTS; i++) {
		thread_t th = __atomic_load_n(&fs_thread[i], __ATOMIC_ACQUIRE);
		uint64_t st = __atomic_load_n(&fs_start[i], __ATOMIC_ACQUIRE);
		if (!th || !st || now - st < fs_1ms || th->thread_id != fs_tid[i]) {
			continue;
		}
		fs_samples++;
		int state = th->state;
		if (state & TH_WAIT) {
			unsigned h = (unsigned)th->block_hint;
			fs_hint[h < FS_HINTS ? h : 0]++;
			if (h == 1) {
				fs_note_stack(th);
			}
			/*
			 * 待っている event の番地の上位 (錠の待ちなら event は錠の中の番地。LCK_MTX_EVENT など)。静的な錠なら
			 * xnu.dylib の記号で引ける。上の 8 ビットに hint を入れる (番地はカーネルの窓の中で上が 0)
			 */
			uint64_t ev = ((uint64_t)th->wait_event & 0x00ffffffffffffffull) | ((uint64_t)(h & 0xff) << 56);
			int k, lo = 0;
			for (k = 0; k < FS_EVS && fs_ev[k].ev != ev; k++) {
				if (fs_ev[k].n < fs_ev[lo].n) {
					lo = k;
				}
			}
			if (k == FS_EVS) {
				k = lo; /* いちばん少ないものと入れ替える (上位だけ残ればよい) */
				fs_ev[k].ev = ev;
				fs_ev[k].n = 0;
			}
			fs_ev[k].n++;
		} else if (state & TH_RUN) {
			processor_t p = th->last_processor;
			if (p && p->active_thread == th) {
				fs_running++;
			} else {
				fs_runnable++;
			}
		} else {
			fs_other++;
		}
	}
}

static void
fs_print(void)
{
	if (!fs_samples) {
		return;
	}
	char line[1024];
	int n = snprintf(line, sizeof(line), "ydk_fs: 1 ms を超えたフォルトの見本 %llu (1 ms ごと): 走る %llu、CPU 待ち %llu、ほか %llu、待ち:",
	    (unsigned long long)fs_samples, (unsigned long long)fs_running, (unsigned long long)fs_runnable,
	    (unsigned long long)fs_other);
	for (int h = 0; h < FS_HINTS && n < (int)sizeof(line) - 24; h++) {
		if (fs_hint[h]) {
			n += snprintf(line + n, sizeof(line) - (size_t)n, " %#x=%llu", h, (unsigned long long)fs_hint[h]);
		}
	}
	kprintf("%s\n", line);
	/* 待ちの event の上位 (hint:番地=回数)。1 行に 6 つずつ */
	n = 0;
	for (int k = 0; k < FS_EVS; k++) {
		if (!fs_ev[k].n) {
			continue;
		}
		if (n == 0) {
			n = snprintf(line, sizeof(line), "ydk_fs:   待ちの event:");
		}
		n += snprintf(line + n, sizeof(line) - (size_t)n, " %#llx:%#llx=%llu", (unsigned long long)(fs_ev[k].ev >> 56),
		    (unsigned long long)(fs_ev[k].ev & 0x00ffffffffffffffull), (unsigned long long)fs_ev[k].n);
		if (n > (int)sizeof(line) - 64) {
			kprintf("%s\n", line);
			n = 0;
		}
	}
	if (n) {
		kprintf("%s\n", line);
	}
	/* 錠を待つ所の呼び出しの鎖の上位 (多い順に 5 つ。番地は ksym で引く) */
	bool used[FS_SIGS] = {false};
	for (int j = 0; j < 5; j++) {
		int b = -1;
		for (int k = 0; k < FS_SIGS; k++) {
			if (!used[k] && fs_sig[k].n && (b < 0 || fs_sig[k].n > fs_sig[b].n)) {
				b = k;
			}
		}
		if (b < 0) {
			break;
		}
		used[b] = true;
		n = snprintf(line, sizeof(line), "ydk_fs:   錠の待ち %llu:", (unsigned long long)fs_sig[b].n);
		for (int i = 0; i < FS_STK && fs_sig[b].ret[i] && n < (int)sizeof(line) - 80; i++) {
			char sb[96];
			if (!ydk_host->addr2sym(ydk_host_addr(fs_sig[b].ret[i]), sb, sizeof(sb))) {
				snprintf(sb, sizeof(sb), "%#llx", (unsigned long long)fs_sig[b].ret[i]);
			}
			n += snprintf(line + n, sizeof(line) - (size_t)n, " %s", sb);
		}
		kprintf("%s\n", line);
	}
}

/*
 * 起動の引数 ydk_strace=1: syscall ごとに「pid 番号(引数...) = rax rdx (CF)」を出す (本物の Mac の記録と比べる)。
 * 番号は rax のまま (0x2000000 + n が BSD、0x1000000 + n が Mach のトラップ、0x3000000 + n が機種依存)
 */
/* ydk_strace=N (N > 1): pid が N 以上のプロセスだけ出す (起動の後に手で動かすものだけを見るため) */
static int ydk_strace = -1;
extern int proc_pid(struct proc *p);

static int
strace_pid(void)
{
	struct proc *p = (struct proc *)get_bsdtask_info(current_task());
	return p ? proc_pid(p) : -1;
}

/*
 * 調べ (起動の引数 ydk_tl=pid、ydk_tl_parent=pid): ユーザーに戻る直前 (R) と、トラップが届いた時 (S = syscall の番号、
 * F = フォルトの番地と誤りの印、E = 例外、X = exec / fork の後の初めての走り) の時刻を表に書き、pid 1 の終わりに出す。
 * 差がゲストのコードを走っていた時間 (R → 次) と XNU の中 (届いた → R)。ydk_tl の pid 以上のプロセスが初めて来てから、
 * それらと ydk_tl_parent のプロセスを TL_N 件まで
 */
#define TL_N 8192
static int ydk_tl = -1, ydk_tl_parent, tl_started;
static struct {
	uint64_t t;
	int32_t pid;
	uint32_t tid; /* スレッドの番号 (thread_tid の下の 32 ビット) */
	char kind;
	uint64_t a, b;
} tl[TL_N];
static uint32_t tl_n;
/* 起動の引数 ydk_tl_name=<名前> (12-13): pid でなく名前で絞る (macOS 全体では pid が回ごとに変わる)。電源を切る前にも出す */
static char tl_name[32];
/* 起動の引数 ydk_tl_from=<syscall の番号 (rax のまま)> (12-16): その syscall が初めて来てから記録を始める (表が起動の分で埋まらないように) */
static uint64_t tl_from;
extern void proc_selfname(char *buf, int size);

static void
tl_note(char kind, uint64_t a, uint64_t b)
{
	if (ydk_tl < 0) {
		int v = 0, pp = 0;
		(void)PE_parse_boot_argn("ydk_tl", &v, sizeof(v));
		(void)PE_parse_boot_argn("ydk_tl_parent", &pp, sizeof(pp));
		if (PE_parse_boot_argn("ydk_tl_name", tl_name, sizeof(tl_name)) && tl_name[0] && v <= 0) {
			v = 1;
		}
		(void)PE_parse_boot_argn("ydk_tl_from", &tl_from, sizeof(tl_from));
		ydk_tl_parent = pp;
		ydk_tl = v;
	}
	if (ydk_tl <= 0) {
		return;
	}
	int pid = strace_pid();
	if (tl_name[0]) {
		char nm[32] = "";
		proc_selfname(nm, sizeof(nm));
		if (strncmp(nm, tl_name, sizeof(tl_name)) != 0) {
			return;
		}
	} else if (pid >= ydk_tl) {
		tl_started = 1;
	} else if (!tl_started || pid != ydk_tl_parent) {
		return;
	}
	if (tl_from != 0) {
		if (kind != 'S' || a != tl_from) {
			return;
		}
		tl_from = 0;
	}
	uint32_t i = __atomic_fetch_add(&tl_n, 1, __ATOMIC_RELAXED);
	if (i < TL_N) {
		tl[i].t = mach_absolute_time();
		tl[i].pid = pid;
		tl[i].tid = (uint32_t)thread_tid(current_thread());
		tl[i].kind = kind;
		tl[i].a = a;
		tl[i].b = b;
	}
}

/* ほかのファイル (replay_ydk.c など) から時系列に印を入れる口 (起動の引数 ydk_tl / ydk_tl_name の時だけ記録) */
void ydk_tl_note(char kind, uint64_t a, uint64_t b);
void
ydk_tl_note(char kind, uint64_t a, uint64_t b)
{
	tl_note(kind, a, b);
}

/* 時系列の調べが有効か (調べのためだけの数えを、ふだんの道で払わないように。tl_note を 1 回呼んだ後に正しい) */
int ydk_tl_active(void);
int
ydk_tl_active(void)
{
	return ydk_tl > 0;
}

static void
tl_dump(void)
{
	uint32_t n = tl_n < TL_N ? tl_n : TL_N;
	if (n == 0) {
		return;
	}
	uint64_t t0 = tl[0].t;
	kprintf("ydk_tl: %u 件 (µs pid 種類 値)\n", n);
	for (uint32_t i = 0; i < n; i++) {
		kprintf("ydk_tl: %llu.%03llu %d %c %#llx %#llx t%u\n", (unsigned long long)((tl[i].t - t0) / 1000),
		    (unsigned long long)((tl[i].t - t0) % 1000), tl[i].pid, tl[i].kind, (unsigned long long)tl[i].a,
		    (unsigned long long)tl[i].b, tl[i].tid);
	}
}

/*
 * 起動の引数 ydk_uexc=1: ユーザーの例外 (ページフォルト以外。int3 の真似で済んだものは除く) と、番地の無い所や
 * 権限の足りない所へのページフォルトを出す。2 ならページフォルトを全部 (3 は 1 と同じフォルトに、例外の詳しい記録を足す)。デーモンが SIGSEGV などで落ちる所を探すため (ydk_strace より軽い)
 */
static int ydk_uexc = -1;
extern void proc_selfname(char *buf, int size);

static int
uexc_level(void)
{
	if (ydk_uexc < 0) {
		int v = 0;
		ydk_uexc = PE_parse_boot_argn("ydk_uexc", &v, sizeof(v)) ? v : 0;
	}
	return ydk_uexc;
}

static void
uexc_log(const char *what, unsigned code, uint64_t rip, uint64_t addr)
{
	char name[32] = "";
	proc_selfname(name, sizeof(name));
	kprintf("uexc: %d %s %s %u rip %#llx addr %#llx\n", strace_pid(), name, what, code, (unsigned long long)rip,
	    (unsigned long long)addr);
}

/*
 * ydk_uexc=3: 番地を含む領域のファイル (osfmk/vm/bsd_vm.c の task_find_region_details) と、領域の頭からの位置を出す
 * (共有キャッシュの無いイメージで、どの dylib で落ちたかを見るため)。options は AT_OFFSET 1 | GET_VNODE 2
 */
extern int vn_getpath(struct vnode *vp, char *pathbuf, int *len);
extern int vnode_put(struct vnode *vp);

static void
uexc_region(uint64_t addr)
{
	uintptr_t vp = 0;
	uint32_t vid = 0;
	bool shared = false;
	uint64_t start = 0, len = 0;
	if (!task_find_region_details(current_task(), addr, 3, &vp, &vid, &shared, &start, &len) || vp == 0) {
		return;
	}
	char path[256];
	int plen = sizeof(path);
	if (vn_getpath((struct vnode *)vp, path, &plen) != 0) {
		path[0] = 0;
	}
	vnode_put((struct vnode *)vp);
	kprintf("uexc:     %#llx = %s region %#llx +%#llx\n", (unsigned long long)addr, path, (unsigned long long)start,
	    (unsigned long long)(addr - start));
}

/*
 * フォルトの種類を数える (install-stage3.md の 7.5。どこを直すと効くかを決めるため)。vm_fault の前に XNU の PTE を見る:
 *   0 PTE なし (初めて触る、外された)、1 PTE があり権限も足りる (ホストの ydkproc に写っていないだけ。arch 層の問題)、
 *   2 PTE はあるが権限が足りない (読むだけへの書き込み = COW か汚れの印、NX への実行)
 * 読み (0) と書き (1) に分ける。名前 (p_comm) ごとにも 64 の箱で数える (箱の取り合いは目安でよい)。30 秒ごとに
 * 全体と、多い名前の上位 10 を出す
 */
#define FC_NAMES 512
static uint64_t fc_all[3][2];
/* 共有領域の読み (PTE なし) の種類ごと (fc_srmaps の kind、4 は範囲の外) */
static uint64_t fc_sr_read[5];
static struct {
	char name[17];
	uint64_t n[3][2];
} fc_name[FC_NAMES];
static uint64_t fc_last_print;
static void lazy_print(void);
static void faround_print(void);

/*
 * 調べるため: フォルトの道から呼ぶ task_find_region_details (その番地がファイルの領域かを聞く。先置きの判断) の回数と時間を
 * 呼ぶ所ごとに数え、ydk_fc の行に出す (起動の引数 ydk_tfrd=1 の時だけ)。この XNU (12377) は番地から地図の終わりまでの範囲の錠を取るので、領域の多い
 * プロセス (WindowServer) で高くつくかを見る (decisions-2026-12-04.md の「最初に打つ区間」。WindowServer の読みのフォルトが
 * 1 回 0.6 ms)。所: 0 fa_anonymous、1 ファイルの読みの先置き、2 トラップの前の席、3 保護を上げた範囲、4 先置きの窓の先
 */
#define TFRD_SITES 5
static uint64_t tfrd_n[TFRD_SITES], tfrd_ns[TFRD_SITES], tfrd_max[TFRD_SITES], tfrd_slow[TFRD_SITES];

static int
ydk_tfrd(int site, uint64_t off, int opt, uintptr_t *vp, uint32_t *vid, bool *sh, uint64_t *start, uint64_t *len)
{
	/* 数えるのは起動の引数 ydk_tfrd=1 の時だけ (既定の道は変えない) */
	static int tfrd_on = -1;
	if (tfrd_on < 0) {
		int v = 0;
		(void)PE_parse_boot_argn("ydk_tfrd", &v, sizeof(v));
		tfrd_on = v > 0;
	}
	if (!tfrd_on) {
		return task_find_region_details(current_task(), off, opt, vp, vid, sh, start, len);
	}
	uint64_t t0 = mach_absolute_time(), ns = 0;
	int r = task_find_region_details(current_task(), off, opt, vp, vid, sh, start, len);
	absolutetime_to_nanoseconds(mach_absolute_time() - t0, &ns);
	__atomic_fetch_add(&tfrd_n[site], 1, __ATOMIC_RELAXED);
	__atomic_fetch_add(&tfrd_ns[site], ns, __ATOMIC_RELAXED);
	if (ns > 100000) {
		__atomic_fetch_add(&tfrd_slow[site], 1, __ATOMIC_RELAXED);
	}
	if (ns > tfrd_max[site]) {
		tfrd_max[site] = ns; /* 競ってもよい (目安) */
	}
	return r;
}
static void
fault_classify_print(void)
{
	for (int i = 0; i < TFRD_SITES; i++) {
		if (tfrd_n[i] != 0) {
			kprintf("ydk_fc: 領域の問い合わせ 所 %d: %llu 回、合計 %llu ms、100 µs を超えた %llu 回、最大 %llu µs\n", i,
			    (unsigned long long)tfrd_n[i], (unsigned long long)(tfrd_ns[i] / 1000000), (unsigned long long)tfrd_slow[i],
			    (unsigned long long)(tfrd_max[i] / 1000));
		}
	}
	kprintf("ydk_fc: 全体 PTEなし r/w %llu/%llu、写っていない r/w %llu/%llu、権限 r/w %llu/%llu\n",
	    (unsigned long long)fc_all[0][0], (unsigned long long)fc_all[0][1], (unsigned long long)fc_all[1][0],
	    (unsigned long long)fc_all[1][1], (unsigned long long)fc_all[2][0], (unsigned long long)fc_all[2][1]);
	kprintf("ydk_fc: 共有領域の読み (PTEなし) TEXT %llu、DATA_CONST %llu、DATA %llu、LINKEDIT %llu、範囲の外 %llu\n",
	    (unsigned long long)fc_sr_read[0], (unsigned long long)fc_sr_read[1], (unsigned long long)fc_sr_read[2],
	    (unsigned long long)fc_sr_read[3], (unsigned long long)fc_sr_read[4]);
	bool used[FC_NAMES] = {false};
	for (int k = 0; k < 10; k++) {
		int best = -1;
		uint64_t bt = 0;
		for (int i = 0; i < FC_NAMES; i++) {
			uint64_t t = 0;
			for (int c = 0; c < 3; c++) {
				t += fc_name[i].n[c][0] + fc_name[i].n[c][1];
			}
			if (!used[i] && fc_name[i].name[0] && t > bt) {
				bt = t;
				best = i;
			}
		}
		if (best < 0) {
			break;
		}
		used[best] = true;
		uint64_t (*n)[2] = fc_name[best].n;
		kprintf("ydk_fc:   %-16s PTEなし %llu/%llu 写っていない %llu/%llu 権限 %llu/%llu\n", fc_name[best].name,
		    (unsigned long long)n[0][0], (unsigned long long)n[0][1], (unsigned long long)n[1][0],
		    (unsigned long long)n[1][1], (unsigned long long)n[2][0], (unsigned long long)n[2][1]);
	}
	fs_print();
	lazy_print();
	faround_print();
}

/*
 * 続けての書き込みのフォルトの先置き (起動の引数 ydk_faround=枚数、既定 8、0 で切る)。g6c では 9 割のフォルトが
 * 「PTE なし (初めて触る)」で、WindowServer の書き込みが 550 秒で 419 万回だった。無名のメモリへの書き込みで、同じ
 * スレッドが隣のページを 2 回続けて踏んだら、その先の枚数を vm_fault で先に置く (トラップの往復を省く)。
 * 先に置くのは無名のメモリだけ: ファイルの写し (書くと汚れる、COW の写しが増える) と共有領域 (共有キャッシュ) は
 * 置かない。前の fault-around (perf-2.md) は共有領域の読みに無条件で掛けて、置く数が増えて負けた。今度は続けて
 * 書いている時だけにする (install-stage3.md の 7.5)
 */
static int ydk_faround = -1;
/*
 * 先置きの枚数は、同じ続きの中でトラップごとに倍にする (ydk_faround → 2 倍 → … → ydk_famax。既定 64。読み込みの先読みと
 * 同じ形)。続きが途切れると ydk_faround に戻る。使わずに終わるページは最後の窓の分 (続けて触った枚数より少ない) だけ。
 * ydk_famax=ydk_faround で前の形 (いつも同じ枚数)
 */
static int ydk_famax = -1;
static uint64_t fa_pages, fa_trips;
/*
 * 起動の引数 ydk_faprev=1 (既定 0 で前の形): 続きが 0 か 1 の書きのフォルトでも、1 つ前のページがもう置いてあって書ける
 * なら、無名の先置きを始める (窓は初めの値 ydk_faround のまま)。続きはスレッドごとに「最後の 1 ページ」しか覚えないので、
 * いくつかの領域を交互に伸ばすプログラム (WebKit の WebContent: ページのロードで書きのフォルト 3 万回、先置きが始まるのは
 * 7%) では続きと見なされない。前のページが置いてあるのは伸びている領域の続きの印 (続きでない書きの 77% がこれで、次の
 * ページが置いてあるのは 17%。internal/todo/decisions-2026-12-04.md の「ページのロード」)。引数が無ければ PTE も読まない
 */
static int ydk_faprev = -1;
static uint64_t fp_pages, fp_trips;
/*
 * 起動の引数 ydk_fablk=1 (既定 0 で前の形。12-12): 無名のメモリの PTE の無いページへの書きのフォルトなら、続きでなくても、同じ 64KB の塊の
 * 残り (そのページより後ろ、同じ地図の項目の中) を書きで先に置く。Safari を 2 回開いた区間の無名のメモリの fault (ydk_pftag=Safari) は
 * malloc の nano (tag 11) が 12.4 万回で触った 64KB の塊は 7,903 個 (塊あたり 15.7 回)、malloc の large 11.8 回、small 10.3 回、dyld 17.6 回。
 * nano は大きさの組ごとに別の場所を伸ばすので、スレッドの「続き」に入らず、今の先置き (3 ページ続いた時) が掛からない。
 * 無名かは fa_anonymous (task_find_region_details、1 回 9 µs) でなく地図の項目の object で見る (fab_entry)
 */
static int ydk_fablk = -1;
static uint64_t fb_pages, fb_trips, fb_rpages, fb_rtrips, fb_slots;

/* va の地図の項目が無名のメモリ (object が無いか内側の object で、下にファイルが無い) なら 1 と項目の終わり */
static bool
fab_entry(vm_map_t map, uint64_t va, uint64_t *entry_end)
{
	vm_map_entry_t e = VM_MAP_ENTRY_NULL;
	bool ok = false;
	vm_map_ilk_lock_shared(map);
	if (vm_map_lookup_or_next(map, (vm_map_address_t)va, &e) && e->vme_start <= va && !e->is_sub_map &&
	    (e->protection & VM_PROT_WRITE)) {
		vm_object_t o = VME_OBJECT(e);
		ok = o == VM_OBJECT_NULL || (o->internal && (o->shadow == VM_OBJECT_NULL || o->shadow->internal));
		*entry_end = e->vme_end;
	}
	vm_map_ilk_unlock_shared(map);
	return ok;
}

static bool
fa_anonymous(uint64_t va)
{
	if (va >= 0x7FF800000000ull) {
		return false; /* 共有領域と commpage */
	}
	uintptr_t vp = 0;
	uint32_t vid = 0;
	bool shared = false;
	uint64_t start = 0, len = 0;
	/* AT_OFFSET だけ: ファイルの写しなら 1 (vnode の参照は取らない)、無名なら 0 */
	return !ydk_tfrd(0, va, 1, &vp, &vid, &shared, &start, &len);
}

/*
 * 続けてのファイルの読みのフォルトの先置き (起動の引数 ydk_faround_file=1。既定 0 で前の形)。共有領域より下のファイルの
 * 領域で、同じスレッドが隣のページを続けて読みで踏んだら (2 枚目から)、その領域の中の先を読みで vm_fault して置く
 * (書き込みと同じく枚数は倍々で ydk_famax まで、置いてあるページで止める)。ubench の fault_file_read は 1 ページ 20 µs
 * (Mac 1.04 µs) で、ほとんどがトラップの往復 (internal/design/perf-3.md の 19)。共有領域は影が受けるので掛けない
 */
static int ydk_faround_file = -1;
static uint64_t fr_pages, fr_trips;
static int ydk_facow = -1; /* 下の cow_write_around */
static uint64_t fw_pages, fw_trips;
static int ydk_faround_exec = -1; /* 下の file_exec_around */
static uint64_t fx_pages, fx_trips;
/* 12-12 の調べ: 1 枚でも置いた先置きの時間の合計 (ns) と、置いた後の 64KB の塊の物理番地 (上り / ばらばら / 穴 / 項目の端に掛かる) */
static uint64_t fx_ns, fx_c64_up, fx_c64_mixed, fx_c64_hole, fx_c64_edge;
static int ydk_faround_shr = -1; /* 下の shared_read_around */
static uint64_t fs_pages, fs_trips;

static void
file_read_around(struct ydk_uthread *u, vm_map_t map, uint64_t pg)
{
	u->fr_seq = (u->fr_last + PAGE_SIZE == pg) ? u->fr_seq + 1 : 0;
	u->fr_last = pg;
	if (u->fr_seq < 1 || pg >= 0x7FF800000000ull) {
		return;
	}
	uintptr_t vp = 0;
	uint32_t vid = 0;
	bool shared = false;
	uint64_t start = 0, len = 0;
	if (!ydk_tfrd(1, pg, 1, &vp, &vid, &shared, &start, &len) || vp == 0) {
		return; /* 無名のメモリ (読みの 0 埋めは書き込みの先置きに任せる) */
	}
	uint64_t end = start + len;
	pmap_t pmap = vm_map_pmap(map);
	int win = ydk_faround > 0 ? ydk_faround : 8;
	for (uint32_t s = 1; s < u->fr_seq && win < ydk_famax; s++) {
		win *= 2;
	}
	if (win > ydk_famax) {
		win = ydk_famax;
	}
	uint64_t last = pg;
	int batch = faramp_mode() > 0 && win >= 2;
	int dslot = batch ? ydk_replay_sync_begin(pmap) : -1;
	uint64_t done[64];
	uint32_t ndone = 0;
	for (int i = 1; i <= win; i++) {
		uint64_t va = pg + (uint64_t)i * PAGE_SIZE;
		if (va >= end) {
			break;
		}
		pt_entry_t *pte = pmap_pte(pmap, va);
		if (pte != NULL && (*pte & INTEL_PTE_VALID)) {
			break;
		}
		if (vm_fault(map, va, VM_PROT_READ, FALSE, VM_KERN_MEMORY_NONE, THREAD_UNINT, NULL, 0) != KERN_SUCCESS) {
			break;
		}
		last = va;
		__atomic_fetch_add(&fr_pages, 1, __ATOMIC_RELAXED);
		if (dslot >= 0) {
			done[ndone++] = va;
			if (ndone == 64) {
				ydk_replay_sync_flush_ex(dslot, pmap, done, ndone, 1);
				ndone = 0;
				dslot = (i < win) ? ydk_replay_sync_begin(pmap) : -1;
			}
		}
	}
	if (dslot >= 0) {
		ydk_replay_sync_flush_ex(dslot, pmap, done, ndone, 1);
	}
	__atomic_fetch_add(&fr_trips, 1, __ATOMIC_RELAXED);
	u->fr_last = last;
}

/*
 * 調べ (計画の 5 番の前): 0 埋めの先置きで続けて置いたページが、物理番地でも続いているか。64KB の塊ごとに、16 枚の PTE が
 * 物理番地の上り (ビュー 1 つで置ける形) / 下り / ばらばら のどれかを数える。上りが多ければ vm_page_grab に手を入れずに
 * 64KB のビューにまとめられる
 */
static uint64_t fa_c64_up, fa_c64_down, fa_c64_mixed;

/*
 * 続きの物理ページ (起動の引数 ydk_contig=1。計画の 5 番の段 1。2 で渡したページが 0 かも確かめる)。0 埋めの先置きの窓の
 * うち、64KB の塊がまるごと入り、その 2MB のページの表がもうあるもの (ページの表を足す pmap_expand がページを取らない)
 * に、cpm_allocate で物理番地の 64KB の境から 16 枚続きを取り、このスレッドに持たせて vm_fault を呼ぶ。パッチ 0027
 * の vm_page_grab_options の口 (ydk_page_grab_take) が、持たせたページを順に返す。取ったページは vm_page_grablo と同じく
 * busy にして gobbled を外してから持たせる (口は錠を取らずに 1 枚渡すだけ)。使い残しは vm_fault と同じく VM_PAGE_FREE で返す。
 * 空きが少ない時は呼ばない (cpm_allocate は見つからないと zone_gc や使用中のページの付け替えに入る)。失敗したら 1 秒休む
 */
#define CT_SLOTS 64
static int ydk_contig = -1;
volatile int ydk_page_grab_active; /* パッチ 0027 が読む: 持たせているスレッドの数 */
static struct {
	thread_t th;
	vm_page_t head;
	/* ホストへの同期を止めている範囲 (このスレッドがこの pmap の [lo, hi) に置く間。ct_end でまとめて流す) */
	pmap_t dpmap;
	uint64_t lo, hi;
} ct_slot[CT_SLOTS];

static bool
ct_defers(pmap_t pmap, uint64_t start, uint64_t end)
{
	if (__atomic_load_n(&ydk_page_grab_active, __ATOMIC_RELAXED) == 0) {
		return false;
	}
	thread_t th = current_thread();
	for (int i = 0; i < CT_SLOTS; i++) {
		if (ct_slot[i].th == th) {
			return ct_slot[i].dpmap == pmap && start >= ct_slot[i].lo && end <= ct_slot[i].hi;
		}
	}
	return false;
}
static uint64_t ct_runs, ct_fail, ct_lowmem, ct_handed, ct_left, ct_tsc, ct_tsc_max, ct_backoff, ct_nonzero, ct_checked, ct_slow;
static uint64_t ct_released; /* ct_release_thread で終えた席 */
static int ydk_protfault;         /* 下の prot_prefault (faround_print が出す) */
static uint64_t pp_calls, pp_pages, pp_copy_pages, mf_calls, mf_pages;
static int ydk_mmapfault;
static int ydk_forkcow;
static uint64_t fk_calls, fk_pages;
static int ydk_stackfault;
static uint64_t sf_calls, sf_pages;
static uint64_t sf_blocks; /* 12-13: スタックの 64KB の塊を 16 枚続きの席で置いた回数 (stack_prefault) */

vm_page_t ydk_page_grab_take(void);
vm_page_t
ydk_page_grab_take(void)
{
	thread_t th = current_thread();
	for (int i = 0; i < CT_SLOTS; i++) {
		if (ct_slot[i].th == th) {
			vm_page_t m = ct_slot[i].head;
			if (m == VM_PAGE_NULL) {
				return VM_PAGE_NULL;
			}
			ct_slot[i].head = NEXT_PAGE(m);
			NEXT_PAGE(m) = VM_PAGE_NULL;
			__atomic_fetch_add(&ct_handed, 1, __ATOMIC_RELAXED);
			return m;
		}
	}
	return VM_PAGE_NULL;
}

/*
 * band_ydk.c から: 用意したページ m (busy、gobbled を外した) を 1 枚、パッチ 0027 の口で vm_page_grab_finalize に通して返す。
 * このスレッドが席を持っていればその頭に積み、無ければ空いた席を借りる。席が無ければ VM_PAGE_NULL (m は使わない)
 */
vm_page_t ydk_page_grab_give(vm_page_t m, int options);
vm_page_t
ydk_page_grab_give(vm_page_t m, int options)
{
	thread_t th = current_thread();
	int slot = -1, own = 0;
	for (int i = 0; i < CT_SLOTS; i++) {
		if (ct_slot[i].th == th) {
			slot = i;
			break;
		}
	}
	if (slot < 0) {
		thread_t none = THREAD_NULL;
		for (int i = 0; i < CT_SLOTS && slot < 0; i++) {
			if (ct_slot[i].th == THREAD_NULL &&
			    __atomic_compare_exchange_n(&ct_slot[i].th, &none, th, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
				slot = i;
				own = 1;
			}
			none = THREAD_NULL;
		}
		if (slot < 0) {
			return VM_PAGE_NULL;
		}
		ct_slot[slot].head = VM_PAGE_NULL;
		ct_slot[slot].dpmap = PMAP_NULL;
		__atomic_fetch_add(&ydk_page_grab_active, 1, __ATOMIC_ACQ_REL);
	}
	NEXT_PAGE(m) = ct_slot[slot].head;
	ct_slot[slot].head = m;
	vm_page_t r = vm_page_grab_options((vm_grab_options_t)options);
	if (own) {
		__atomic_fetch_sub(&ydk_page_grab_active, 1, __ATOMIC_ACQ_REL);
		ct_slot[slot].head = VM_PAGE_NULL;
		__atomic_store_n(&ct_slot[slot].th, THREAD_NULL, __ATOMIC_RELEASE);
	}
	return r;
}

/* 16 枚続きを取り、ふつうに取ったページの形にする (取れなければ VM_PAGE_NULL。休みの間と空きが少ない時も) */
static uint64_t ct_refills; /* ydk_bigrun: 席を終えずに取り足した回数 */
static vm_page_t
ct_grab16(void)
{
	uint64_t now = mach_absolute_time();
	if (now < __atomic_load_n(&ct_backoff, __ATOMIC_RELAXED)) {
		return VM_PAGE_NULL;
	}
	if (vm_page_free_count < 2 * vm_page_free_target) {
		__atomic_fetch_add(&ct_lowmem, 1, __ATOMIC_RELAXED);
		return VM_PAGE_NULL;
	}
	vm_page_t list = VM_PAGE_NULL;
	uint64_t t0 = mach_absolute_time();
	kern_return_t kr = cpm_allocate(16 * PAGE_SIZE, &list, 0, 15, FALSE, 0);
	uint64_t dt = mach_absolute_time() - t0; /* x86 の mach_absolute_time は ns */
	__atomic_fetch_add(&ct_tsc, dt, __ATOMIC_RELAXED);
	if (dt > ct_tsc_max) {
		ct_tsc_max = dt;
	}
	if (kr != KERN_SUCCESS || list == VM_PAGE_NULL) {
		__atomic_fetch_add(&ct_fail, 1, __ATOMIC_RELAXED);
		uint64_t pause = 0;
		nanoseconds_to_absolutetime(NSEC_PER_SEC, &pause);
		__atomic_store_n(&ct_backoff, now + pause, __ATOMIC_RELAXED);
		return VM_PAGE_NULL;
	}
	if (dt > 200 * NSEC_PER_USEC) {
		/*
		 * 取れたが重かった (メモリが細かく割れていると、cpm_allocate は表を全部走り、使用中のページを付け替え、その間
		 * ページの列の錠を持つ): 0.1 秒休む
		 */
		__atomic_fetch_add(&ct_slow, 1, __ATOMIC_RELAXED);
		uint64_t pause = 0;
		nanoseconds_to_absolutetime(100 * NSEC_PER_MSEC, &pause);
		__atomic_store_n(&ct_backoff, now + pause, __ATOMIC_RELAXED);
	}
	extern void ydk_band_ct_check(vm_page_t list); /* band_ydk.c: band の物理ページが混ざっていないかを数える */
	ydk_band_ct_check(list);
	vm_page_lockspin_queues();
	for (vm_page_t m = list; m != VM_PAGE_NULL; m = NEXT_PAGE(m)) {
		m->vmp_busy = TRUE;
		m->vmp_gobbled = FALSE;
		vm_page_gobble_count--;
		vm_page_wire_count--;
	}
	vm_page_unlock_queues();
	__atomic_fetch_add(&ct_runs, 1, __ATOMIC_RELAXED);
	return list;
}

/* 16 枚続きを取り、このスレッドの席に置く。席の番号 (取れなければ -1) */
static LCK_SPIN_DECLARE(ydk_ct_small_lck, &ydk_user_lck_grp);
static vm_page_t ct_small_head;
static int ct_small_cnt;

/* ydk_subview=1: 2〜15 枚の連続物理ページを 16 枚プールから切り出して席に置く (pthread_t 8KB、execstack 32KB 用) */
static int
ct_begin_small(int want)
{
	if (want < 2 || want > 15) {
		return -1;
	}
	vm_page_t mine = VM_PAGE_NULL, rem = VM_PAGE_NULL;
	lck_spin_lock(&ydk_ct_small_lck);
	if (ct_small_cnt >= want) {
		mine = ct_small_head;
		vm_page_t tail = mine;
		for (int i = 1; i < want; i++) {
			tail = NEXT_PAGE(tail);
		}
		ct_small_head = NEXT_PAGE(tail);
		NEXT_PAGE(tail) = VM_PAGE_NULL;
		ct_small_cnt -= want;
	} else {
		rem = ct_small_head;
		ct_small_head = VM_PAGE_NULL;
		ct_small_cnt = 0;
	}
	lck_spin_unlock(&ydk_ct_small_lck);
	while (rem != VM_PAGE_NULL) {
		vm_page_t nx = NEXT_PAGE(rem);
		NEXT_PAGE(rem) = VM_PAGE_NULL;
		VM_PAGE_FREE(rem);
		rem = nx;
	}
	if (mine == VM_PAGE_NULL) {
		vm_page_t list = ct_grab16();
		if (list == VM_PAGE_NULL) {
			return -1;
		}
		mine = list;
		vm_page_t tail = mine;
		for (int i = 1; i < want; i++) {
			tail = NEXT_PAGE(tail);
		}
		vm_page_t rest = NEXT_PAGE(tail);
		NEXT_PAGE(tail) = VM_PAGE_NULL;
		lck_spin_lock(&ydk_ct_small_lck);
		if (ct_small_cnt == 0 && rest != VM_PAGE_NULL) {
			ct_small_head = rest;
			ct_small_cnt = 16 - want;
			rest = VM_PAGE_NULL;
		}
		lck_spin_unlock(&ydk_ct_small_lck);
		while (rest != VM_PAGE_NULL) {
			vm_page_t nx = NEXT_PAGE(rest);
			NEXT_PAGE(rest) = VM_PAGE_NULL;
			VM_PAGE_FREE(rest);
			rest = nx;
		}
	}
	int slot = -1;
	thread_t none = THREAD_NULL;
	for (int i = 0; i < CT_SLOTS && slot < 0; i++) {
		if (ct_slot[i].th == THREAD_NULL &&
		    __atomic_compare_exchange_n(&ct_slot[i].th, &none, current_thread(), false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
			slot = i;
		}
		none = THREAD_NULL;
	}
	if (slot < 0) {
		while (mine != VM_PAGE_NULL) {
			vm_page_t nx = NEXT_PAGE(mine);
			NEXT_PAGE(mine) = VM_PAGE_NULL;
			VM_PAGE_FREE(mine);
			mine = nx;
		}
		return -1;
	}
	ct_slot[slot].head = mine;
	ct_slot[slot].dpmap = PMAP_NULL;
	ct_slot[slot].lo = 0;
	ct_slot[slot].hi = 0;
	__atomic_fetch_add(&ydk_page_grab_active, 1, __ATOMIC_ACQ_REL);
	return slot;
}

/* replay_ydk.c から: 連続物理ページの確保・解放 (ydk_subview=1 かつ ydk_contig=1 の時だけ) */
int ydk_ct_begin_small(int want);
int
ydk_ct_begin_small(int want)
{
	if (subview_mode() <= 0 || ydk_contig <= 0) {
		return -1;
	}
	return ct_begin_small(want);
}

static void ct_end(int slot);

void ydk_ct_end_small(int slot);
void
ydk_ct_end_small(int slot)
{
	if (slot >= 0) {
		ct_end(slot);
	}
}

static int
ct_begin(void)
{
	int slot = -1;
	thread_t none = THREAD_NULL;
	for (int i = 0; i < CT_SLOTS && slot < 0; i++) {
		if (ct_slot[i].th == THREAD_NULL &&
		    __atomic_compare_exchange_n(&ct_slot[i].th, &none, current_thread(), false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
			slot = i;
		}
		none = THREAD_NULL;
	}
	if (slot < 0) {
		return -1;
	}
	vm_page_t list = ct_grab16();
	if (list == VM_PAGE_NULL) {
		__atomic_store_n(&ct_slot[slot].th, THREAD_NULL, __ATOMIC_RELEASE);
		return -1;
	}
	ct_slot[slot].head = list;
	__atomic_fetch_add(&ydk_page_grab_active, 1, __ATOMIC_ACQ_REL);
	return slot;
}

/*
 * ydk_bigrun: 席を終えずに次の 16 枚続きを取り足す (cpm_allocate は前に見つけた所の続きから探すので、たいてい物理番地
 * でも前の塊の続きになる)。取れたら true
 */
static bool
ct_refill(int slot)
{
	vm_page_t list = ct_grab16();
	if (list == VM_PAGE_NULL) {
		return false;
	}
	if (ct_slot[slot].head == VM_PAGE_NULL) {
		ct_slot[slot].head = list;
	} else {
		vm_page_t t = ct_slot[slot].head;
		while (NEXT_PAGE(t) != VM_PAGE_NULL) {
			t = NEXT_PAGE(t);
		}
		NEXT_PAGE(t) = list;
	}
	__atomic_fetch_add(&ct_refills, 1, __ATOMIC_RELAXED);
	return true;
}

/* 席を空け、止めていた同期を流し、使い残しを返す (出口はここだけ) */
static void
ct_end(int slot)
{
	extern void ydk_pmap_sync(pmap_t pmap, vm_map_offset_t start, vm_map_offset_t end);
	pmap_t dp = ct_slot[slot].dpmap;
	uint64_t lo = ct_slot[slot].lo, hi = ct_slot[slot].hi;
	ct_slot[slot].dpmap = PMAP_NULL;
	__atomic_fetch_sub(&ydk_page_grab_active, 1, __ATOMIC_ACQ_REL);
	vm_page_t m = ct_slot[slot].head;
	ct_slot[slot].head = VM_PAGE_NULL;
	__atomic_store_n(&ct_slot[slot].th, THREAD_NULL, __ATOMIC_RELEASE);
	if (dp != PMAP_NULL && hi > lo) {
		ydk_pmap_sync(dp, lo, hi); /* 止めていた間に置いたページ (16 枚続きならホストはビュー 1 つで置く) */
	}
	while (m != VM_PAGE_NULL) {
		vm_page_t next = NEXT_PAGE(m);
		NEXT_PAGE(m) = VM_PAGE_NULL;
		VM_PAGE_FREE(m);
		__atomic_fetch_add(&ct_left, 1, __ATOMIC_RELAXED);
		m = next;
	}
}

/* このスレッドの持つ席を全部終える (トラップの道が戻らなかった、スレッドが消えた) */
static void
ct_release_thread(thread_t th, const char *why)
{
	if (__atomic_load_n(&ydk_page_grab_active, __ATOMIC_RELAXED) == 0) {
		return;
	}
	for (int i = 0; i < CT_SLOTS; i++) {
		if (ct_slot[i].th == th) {
			static int logged;
			if (logged++ < 8) {
				kprintf("ydk_contig: 残っていた席 %d を終える (%s)\n", i, why);
			}
			__atomic_fetch_add(&ct_released, 1, __ATOMIC_RELAXED);
			ct_end(i);
		}
	}
}

/*
 * トラップの道 (user_trap の vm_fault) の前に席を取るか: 0 埋めの書き込みのフォルトが、続けて書いている途中 (前の窓の
 * すぐ次のページ) で 64KB の境に来た時。窓の頭の塊は、トラップで先に 4KB で置いたページを含んで 64KB のビューに
 * ならず、munmap の残りの多くだった (internal/design/perf-3.md の 25)。席の番号 + 1 を返す (0 は取らない)
 */
static int32_t
ct_pre_trap(struct ydk_uthread *u, vm_map_t map, uint64_t addr, uint64_t err, int cls)
{
	uint64_t pg = addr & ~(uint64_t)PAGE_MASK;
	/*
	 * ydk_fablk (12-12): 無名のメモリへの書きで、その 64KB の塊にまだ 1 ページも PTE が無い時は、続きでなくても席を取る。
	 * 書いたページより前のページをここで順に置き (席のページは取った順に渡る)、書いたページはトラップの道で次の席のページを
	 * 使い、残りは fault_around が置き、ct_end で 64KB のビュー 1 つにする。塊の先置きを 4KB ずつ置くと、書きの fault は減っても
	 * umap が増えて時間は同じだった (072237: 開く区間の umap 13.7 万 → 15.7 万回)
	 */
	if (ydk_contig > 0 && u != NULL && (err & 2) && !(err & 0x10) && cls == 0 && pg + 0x10000ull <= 0x7FF800000000ull &&
	    (ydk_fablk > 0 || (pg & 0xffffull) == 0)) {
		uint64_t blk = pg & ~0xffffull, bend = 0;
		pmap_t bp = vm_map_pmap(map);
		/* ydk_fablk=0 でも、大きい無名領域 (>=256KB) の 64KB 先頭なら chunk 0 を 64KB 連続ビューにして munmap の 4KB 断片を消す */
		uint64_t min_span = ydk_fablk > 0 ? 0x10000ull : 0x40000ull;
		if (pmap_pte(bp, blk) != NULL && fab_entry(map, blk, &bend) && bend >= blk + min_span) {
			int fresh = 1;
			for (uint64_t va = blk; va < blk + 0x10000ull && fresh; va += PAGE_SIZE) {
				pt_entry_t *pte = pmap_pte(bp, va);
				fresh = pte != NULL && !(*pte & INTEL_PTE_VALID);
			}
			if (fresh) {
				int slot = ct_begin();
				if (slot >= 0) {
					ct_slot[slot].lo = blk;
					ct_slot[slot].hi = blk + 0x10000ull;
					ct_slot[slot].dpmap = bp;
					for (uint64_t va = blk; va < pg; va += PAGE_SIZE) {
						if (vm_fault(map, va, VM_PROT_READ | VM_PROT_WRITE, FALSE, VM_KERN_MEMORY_NONE, THREAD_UNINT, NULL, 0) !=
						    KERN_SUCCESS) {
							ct_end(slot);
							return 0;
						}
						__atomic_fetch_add(&fb_pages, 1, __ATOMIC_RELAXED);
					}
					__atomic_fetch_add(&fb_slots, 1, __ATOMIC_RELAXED);
					return slot + 1;
				}
			}
		}
	}
	if (ydk_contig <= 0 || u == NULL || !(err & 2) || (err & 0x10) || cls != 0 || (pg & 0xffffull) != 0 ||
	    u->fa_last + PAGE_SIZE != pg || u->fa_seq < 1 || pg + 0x10000ull > 0x7FF800000000ull) {
		return 0;
	}
	pmap_t pmap = vm_map_pmap(map);
	if (pmap_pte(pmap, pg) == NULL) {
		return 0; /* ページの表がまだ無い (pmap_expand がページを取る) */
	}
	uintptr_t vp = 0;
	uint32_t vid = 0;
	bool shared = false;
	uint64_t start = 0, len = 0;
	if (ydk_tfrd(2, pg, 0, &vp, &vid, &shared, &start, &len) && vp != 0 &&
	    start < pg + 0x10000ull) {
		return 0; /* 塊の中にファイルの領域がある */
	}
	int slot = ct_begin();
	if (slot < 0) {
		return 0;
	}
	ct_slot[slot].lo = pg;
	ct_slot[slot].hi = pg + 0x10000ull;
	ct_slot[slot].dpmap = pmap;
	return slot + 1;
}

/* ydk_contig=2: 置いたばかりのページが 0 か (ほかのプロセスの中身が見えていないか) */
static void
ct_check_zero(uint64_t va)
{
	uint64_t w[PAGE_SIZE / 8]; /* カーネルのスタックは kernel_stack_pages=16 で 64KB */
	if (copyin(va, (void *)w, sizeof(w)) != 0) {
		return;
	}
	__atomic_fetch_add(&ct_checked, 1, __ATOMIC_RELAXED);
	for (size_t i = 0; i < PAGE_SIZE / 8; i++) {
		if (w[i] != 0) {
			if (__atomic_fetch_add(&ct_nonzero, 1, __ATOMIC_RELAXED) < 4) {
				kprintf("ydk_contig: 0 でないページ %#llx (+%#zx = %#llx)\n", (unsigned long long)va, i * 8,
				    (unsigned long long)w[i]);
			}
			return;
		}
	}
}

static uint64_t fa_c64_adj; /* 上りの塊のうち、すぐ前の塊も上りで、物理番地でもその続き (k×64KB のビューにまとめられる) */

static void
contig_note(pmap_t pmap, uint64_t lo, uint64_t hi)
{
	uint64_t prev = 0; /* すぐ前の上りの塊の頭の物理番地 (0 は無い) */
	for (uint64_t c = (lo + 0xffffull) & ~0xffffull; c + 0xf000ull <= hi; c += 0x10000ull) {
		uint64_t pa0 = 0;
		int up = 1, down = 1;
		for (int i = 0; i < 16 && (up || down); i++) {
			pt_entry_t *pte = pmap_pte(pmap, c + (uint64_t)i * PAGE_SIZE);
			if (pte == NULL || !(*pte & INTEL_PTE_VALID)) {
				up = down = 0;
				break;
			}
			uint64_t pa = pte_to_pa(*pte);
			if (i == 0) {
				pa0 = pa;
				continue;
			}
			up = up && pa == pa0 + (uint64_t)i * PAGE_SIZE;
			down = down && pa == pa0 - (uint64_t)i * PAGE_SIZE;
		}
		__atomic_fetch_add(up ? &fa_c64_up : down ? &fa_c64_down : &fa_c64_mixed, 1, __ATOMIC_RELAXED);
		if (up && prev != 0 && pa0 == prev + 0x10000ull) {
			__atomic_fetch_add(&fa_c64_adj, 1, __ATOMIC_RELAXED);
		}
		prev = up ? pa0 : 0;
	}
}

static void
faround_print(void)
{
	if (ydk_faround < 0) {
		return;
	}
	kprintf("ydk_fc: 先置き (ydk_faround=%d、ydk_famax=%d) %llu 回で %llu 枚。64KB の塊の物理番地: 上り %llu (うち前の塊の続き "
	    "%llu)、下り %llu、ばらばら %llu\n", ydk_faround, ydk_famax, (unsigned long long)fa_trips, (unsigned long long)fa_pages,
	    (unsigned long long)fa_c64_up, (unsigned long long)fa_c64_adj, (unsigned long long)fa_c64_down,
	    (unsigned long long)fa_c64_mixed);
	if (ydk_faprev > 0) {
		kprintf("ydk_fc: うち前のページが置いてあって始めた先置き (ydk_faprev=1) %llu 回で %llu 枚\n", (unsigned long long)fp_trips,
		    (unsigned long long)fp_pages);
	}
	if (ydk_fablk > 0) {
		kprintf("ydk_fc: 無名のメモリの 64KB の塊の残りの先置き (ydk_fablk=%d) 書き %llu 回で %llu 枚 (うち 16 枚続きの席 %llu 回)、読み %llu 回で %llu 枚\n",
		    ydk_fablk, (unsigned long long)fb_trips, (unsigned long long)fb_pages, (unsigned long long)fb_slots, (unsigned long long)fb_rtrips,
		    (unsigned long long)fb_rpages);
	}
	if (ydk_facow > 0) {
		kprintf("ydk_fc: ファイルの私的な写しへの書きの先置き (ydk_facow=1) %llu 回で %llu 枚\n", (unsigned long long)fw_trips,
		    (unsigned long long)fw_pages);
	}
	/* ydk_diskwho=1: 読みを process の名前ごとに (disk_ydk.c) */
	extern void ydk_diskwho_print(void);
	ydk_diskwho_print();
	/* パッチ 0039 (ydk_klcache=1): 返された大きいデータ用バッファを使い回した回数 (todo の coldlaunch) */
	extern uint64_t ydk_klc_hit, ydk_klc_put, ydk_klc_full;
	if (ydk_klc_put || ydk_klc_full) {
		kprintf("ydk_fc: 大きいデータ用バッファの使い回し (ydk_klcache=1): 使った %llu、とっておいた %llu、置き場が一杯で返した %llu\n",
		    (unsigned long long)ydk_klc_hit, (unsigned long long)ydk_klc_put, (unsigned long long)ydk_klc_full);
	}
	if (ydk_faround_exec > 0) {
		kprintf("ydk_fc: ファイルのコードの実行の先置き (ydk_faround_exec=%d) %llu 回で %llu 枚\n", ydk_faround_exec,
		    (unsigned long long)fx_trips, (unsigned long long)fx_pages);
		kprintf("ydk_fc: 実行の先置きの時間 %llu ms (1 枚 %llu ns)。置いた後の 64KB の塊: 上りで同じ保護 %llu、ばらばら %llu、穴 %llu、"
		    "項目の端 %llu\n", (unsigned long long)(fx_ns / 1000000ull),
		    (unsigned long long)(fx_pages ? fx_ns / fx_pages : 0), (unsigned long long)fx_c64_up, (unsigned long long)fx_c64_mixed,
		    (unsigned long long)fx_c64_hole, (unsigned long long)fx_c64_edge);
	}
	if (ydk_faround_shr > 0) {
		kprintf("ydk_fc: 共有領域の読みの先置き (ydk_faround_shr=%d) %llu 回で %llu 枚\n", ydk_faround_shr,
		    (unsigned long long)fs_trips, (unsigned long long)fs_pages);
	}
	if (ydk_faround_file > 0) {
		kprintf("ydk_fc: ファイルの読みの先置き (ydk_faround_file=1) %llu 回で %llu 枚\n", (unsigned long long)fr_trips,
		    (unsigned long long)fr_pages);
	}
	if (ydk_protfault > 0) {
		kprintf("ydk_fc: 保護を上げた範囲の先置き (ydk_protfault=1) %llu 回で %llu 枚、VM_PROT_COPY の後に書きで解いた %llu 枚\n",
		    (unsigned long long)pp_calls, (unsigned long long)pp_pages, (unsigned long long)pp_copy_pages);
	}
	if (ydk_mmapfault > 0) {
		kprintf("ydk_fc: 小さいファイルの mmap の先置き (ydk_mmapfault=1) %llu 回で %llu 枚\n", (unsigned long long)mf_calls,
		    (unsigned long long)mf_pages);
	}
	if (ydk_forkcow > 0) {
		kprintf("ydk_fc: fork の戻りの親の写しの先置き (ydk_forkcow=1) %llu 回で %llu 枚\n", (unsigned long long)fk_calls,
		    (unsigned long long)fk_pages);
	}
	if (ydk_stackfault > 0) {
		kprintf("ydk_fc: スタックの頭の先置き (ydk_stackfault=1) %llu 回で %llu 枚 (うち 64KB の塊を席で %llu 回)\n",
		    (unsigned long long)sf_calls, (unsigned long long)sf_pages, (unsigned long long)sf_blocks);
	}
	if (ydk_contig > 0) {
		uint64_t f = 1000; /* ns → µs */
		kprintf("ydk_fc: 続きの物理ページ (ydk_contig=%d、今持たせている席 %d、残っていた席を終えた %llu): 取った 16 枚 %llu 回 "
		    "(平均 %llu µs、最大 %llu µs、200 µs を超えて休んだ "
		    "%llu)、失敗 %llu、空きが少なく取らなかった %llu、渡した %llu 枚、返した %llu 枚、0 を確かめた %llu 枚 (0 でない %llu)\n",
		    ydk_contig, __atomic_load_n(&ydk_page_grab_active, __ATOMIC_RELAXED), (unsigned long long)ct_released,
		    (unsigned long long)ct_runs, (unsigned long long)(ct_runs ? ct_tsc / ct_runs / f : 0),
		    (unsigned long long)(ct_tsc_max / f), (unsigned long long)ct_slow, (unsigned long long)ct_fail,
		    (unsigned long long)ct_lowmem,
		    (unsigned long long)ct_handed, (unsigned long long)ct_left, (unsigned long long)ct_checked,
		    (unsigned long long)ct_nonzero);
		if (ydk_bigrun > 0) {
			kprintf("ydk_fc: 塊の並び (ydk_bigrun=1): 席を終えずに取り足した %llu 回\n", (unsigned long long)ct_refills);
		}
	}
	if (ydk_lazy_sync > 0) {
		kprintf("ydk_fc: PTE オンデマンド同期 (ydk_lazy_sync=%d): 初回一括スキップ %llu 回、先置き(rip/rsp) %llu 枚、"
		    "fault バイパス %llu 回 (%llu 枚)\n", ydk_lazy_sync, (unsigned long long)lazy_sync_skips,
		    (unsigned long long)lazy_sync_pre2, (unsigned long long)lazy_sync_hits, (unsigned long long)lazy_sync_pages);
	}
	if (ydk_win_anon > 0) {
		kprintf("ydk_fc: 吸い上げの理由 (回/ページ): fork %llu/%llu、MIG %llu/%llu (id %d %d %d %d %d %d)、OOL %llu/%llu、io_connect %llu/%llu、"
		    "mprotect %llu/%llu、MADV_ZERO %llu/%llu、XNU の入口 (パッチ 0041) %llu/%llu、ほか %llu/%llu\n",
		    wanon_mat_n[0], wanon_mat_pg[0], wanon_mat_n[1], wanon_mat_pg[1], wanon_mig_ids[0], wanon_mig_ids[1], wanon_mig_ids[2],
		    wanon_mig_ids[3], wanon_mig_ids[4], wanon_mig_ids[5], wanon_mat_n[2], wanon_mat_pg[2], wanon_mat_n[3], wanon_mat_pg[3],
		    wanon_mat_n[4], wanon_mat_pg[4], wanon_mat_n[5], wanon_mat_pg[5], wanon_mat_n[6], wanon_mat_pg[6], wanon_mat_n[7],
		    wanon_mat_pg[7]);
		{
			extern void wanon_site_print(void);
			wanon_site_print();
		}
		kprintf("ydk_fc: 無名メモリ委譲 (ydk_win_anon=%d): alloc %llu 回 (%llu MB)、cut %llu 回、copyio %llu 回、"
		    "materialize %llu 回 (%llu 枚)、送った OOL を見た %llu 回、XNU がチャンクに PTE %llu 回、共有などで断った %llu 回、object にページが居て断った %llu 回、WILLNEED を外した %llu 回、同時のフォルト %llu 回、古い印 %llu 回、退避から戻したページ %llu\n", ydk_win_anon, (unsigned long long)wanon_allocs,
		    (unsigned long long)(wanon_bytes >> 20), (unsigned long long)wanon_cuts, (unsigned long long)wanon_copyio,
		    (unsigned long long)wanon_mat_calls, (unsigned long long)wanon_mat_pages, (unsigned long long)wanon_ool,
		    (unsigned long long)wanon_sync_hits, (unsigned long long)wanon_refused, (unsigned long long)wanon_resident_skip,
		    (unsigned long long)wanon_willneed, (unsigned long long)wanon_race, (unsigned long long)wanon_stale, (unsigned long long)wanon_restored);
	}
}

/*
 * 起動の引数 ydk_protfault=1: 保護を上げる syscall (mach_vm_protect の trap、mprotect) が書けるようにして成功で戻る時、
 * その範囲 (64 ページまで、無名のメモリだけ) の、もう置いてあって書き込みだけが足りないページを vm_fault で書ける形に
 * しておく。XNU は保護を上げてもページの表をすぐには変えないので、上げた後の初めての書き込みが毎回フォルトになる。
 * dyld は自分の割り当ての場所を使う時だけ書けるようにして戻す (spawn の子 1 回で mach_vm_protect 33 回)。ファイルの
 * 領域は書かないページを汚しうるので触らない (internal/design/perf-3.md の 23)
 */
static int ydk_protfault = -1;
static uint64_t pp_calls, pp_pages, pp_copy_pages, mf_calls, mf_pages;
/*
 * 起動の引数 ydk_mmapfault=1: 小さいファイルの私的な読みの mmap (16 ページまで) が成功して戻る時に、そのページを読みで
 * 先に置く (ubench の fault_file_read の形。前は 1 ページずつトラップ)
 */
static int ydk_mmapfault = -1;

static void
syscall_prefault_init(void)
{
	if (ydk_protfault < 0) {
		int v = 0, m = 0;
		(void)PE_parse_boot_argn("ydk_protfault", &v, sizeof(v));
		(void)PE_parse_boot_argn("ydk_mmapfault", &m, sizeof(m));
		ydk_mmapfault = m > 0;
		ydk_protfault = v > 0;
	}
}

/*
 * syscall に入る時 (ydk_user_continue から): VM_PROT_COPY と書き込みのつく mach_vm_protect なら、範囲の中で PTE のある
 * ページを控える。XNU は写しを作り直してページの表を消すので、戻った後の書き込みは PTE なしのフォルトになる。dyld は
 * 自分のメモリを書けるようにする時にこれを使い、使い終わると読むだけに戻す (internal/design/perf-3.md の 23)
 */
static int ydk_forkcow = -1;
static uint64_t fk_calls, fk_pages;

static void
pp_snapshot(struct ydk_uthread *u, thread_t th)
{
	syscall_prefault_init();
	if (u->pp_dslot > 0) {
		replay_sync_end_slot(u->pp_dslot - 1);
		u->pp_dslot = 0;
	}
	if (u->fk_dslot > 0) {
		replay_sync_end_slot(u->fk_dslot - 1);
		u->fk_dslot = 0;
		u->fk_nvas = 0;
		u->fk_pmap = PMAP_NULL;
	}
	u->pp_bits = 0;
	u->pp_hi = 0;
	u->pp_pmap = PMAP_NULL;
	const uint64_t *g = u->ev.regs.gpr;
	/* 単一スレッド fork の間、親への単一ページ RO 同期を集約して戻り時の forkcow と 1 発の umap_batch にまとめる (12-14) */
	if (g[0] == 0x2000002ull) {
		if (ydk_forkcow < 0) {
			int v = 1;
			(void)PE_parse_boot_argn("ydk_forkcow", &v, sizeof(v));
			ydk_forkcow = v > 0;
		}
		if (ydk_forkcow > 0 && current_task()->thread_count == 1) {
			pmap_t pm = vm_map_pmap(th->map);
			int sl = ydk_replay_sync_begin_collect(pm, u->fk_vas, 256, &u->fk_nvas);
			if (sl >= 0) {
				u->fk_dslot = sl + 1;
				u->fk_pmap = pm;
			}
		}
		return;
	}
	if (ydk_protfault <= 0) {
		return;
	}
	if (g[0] != 0x100000eull || g[10] != 0 || (g[8] & (VM_PROT_COPY | VM_PROT_WRITE)) != (VM_PROT_COPY | VM_PROT_WRITE)) {
		return;
	}
	uint64_t lo = g[6] & ~(uint64_t)PAGE_MASK, hi = (g[6] + g[2] + PAGE_MASK) & ~(uint64_t)PAGE_MASK;
	/* 共有領域の VM_PROT_COPY (dyld の __DATA fixup など) も対象に含める (commpage の手前まで) */
	if (hi <= lo || hi - lo > 64 * PAGE_SIZE || hi > 0x7FFFFFE00000ull) {
		return;
	}
	pmap_t pmap = vm_map_pmap(th->map);
	uint64_t bits = 0;
	bool all_ro = true;
	for (uint64_t i = 0; lo + i * PAGE_SIZE < hi; i++) {
		pt_entry_t *pte = pmap_pte(pmap, lo + i * PAGE_SIZE);
		if (pte != NULL && (*pte & INTEL_PTE_VALID)) {
			bits |= 1ull << i;
			if (*pte & INTEL_PTE_WRITE) {
				all_ro = false;
			}
		}
	}
	u->pp_lo = lo;
	u->pp_hi = hi;
	u->pp_bits = bits;
	u->pp_pmap = pmap;
	if (bits != 0 && all_ro) {
		/* 全ページが RO なので unmap を一時保留し、戻り時の vm_fault 後に VirtualProtectEx 1 回で昇格させる */
		int sl = ydk_replay_sync_begin_range(pmap, lo, hi);
		if (sl >= 0) {
			u->pp_dslot = sl + 1;
		}
	}
}

/*
 * 起動の引数 ydk_forkcow=1: fork から親に戻る時、前の fork の後にこのスレッドが書いたページ (写しの書き込みのフォルト。
 * 32 ページまで) を書きで先に解き、また覚え始める。fork は親の書けるページを読むだけにするので、親は戻るたびに同じ
 * ページ (スタック、データ) に書いてフォルトしていた (ubench の fork_exit で 1 回 22 回、約 0.55 ms。perf-3.md の 22)
 */

/* フォルトの道から: 覚えている途中なら書き込みのフォルトのページを足す */
static void
forkcow_note(struct ydk_uthread *u, uint64_t va, uint64_t err)
{
	/* 共有領域の __DATA の写しもプロセスごと (書きで解いてよい)。commpage だけ外す */
	if (u == NULL || !u->fc_rec || !(err & 2) || u->fc_n >= 64 || va >= 0x7FFFFFE00000ull) {
		return;
	}
	uint64_t pg = va & ~(uint64_t)PAGE_MASK;
	for (uint32_t i = 0; i < u->fc_n; i++) {
		if (u->fc_va[i] == pg) {
			return;
		}
	}
	u->fc_va[u->fc_n++] = pg;
}

static void
forkcow_return(struct ydk_uthread *u, thread_t th, x86_saved_state64_t *ss)
{
	if (ydk_forkcow < 0) {
		int v = 1;
		(void)PE_parse_boot_argn("ydk_forkcow", &v, sizeof(v));
		ydk_forkcow = v > 0;
	}
	if (ydk_forkcow <= 0 || u->ev.regs.gpr[0] != 0x2000002ull || (ss->isf.rflags & EFL_CF) || ss->rdx != 0) {
		return; /* fork から親に戻る時だけ (子は rdx が 1) */
	}
	vm_map_t map = th->map;
	pmap_t pmap = vm_map_pmap(map);
	__atomic_fetch_add(&fk_calls, 1, __ATOMIC_RELAXED);
	/* 32 回に 1 回だけ記録を入れ直す (毎回のクリアは偶数回で効かなくなる不具合だった。12-14) */
	if (++u->fc_runs % 32 == 0) {
		u->fc_n = 0;
		u->fc_rec = 1;
		return;
	}
	int dslot = u->fc_n > 1 ? ydk_replay_sync_begin(pmap) : -1;
	uint64_t done[64];
	uint32_t ndone = 0;
	for (uint32_t i = 0; i < u->fc_n; i++) {
		pt_entry_t *pte = pmap_pte(pmap, u->fc_va[i]);
		if (pte != NULL && (*pte & INTEL_PTE_VALID) && (*pte & INTEL_PTE_WRITE)) {
			continue;
		}
		if (vm_fault(map, u->fc_va[i], VM_PROT_READ | VM_PROT_WRITE, FALSE, VM_KERN_MEMORY_NONE, THREAD_UNINT, NULL, 0) ==
		    KERN_SUCCESS) {
			__atomic_fetch_add(&fk_pages, 1, __ATOMIC_RELAXED);
			if (ndone < 64) {
				done[ndone++] = u->fc_va[i];
			}
		}
	}
	ydk_replay_sync_flush_ex(dslot, pmap, done, ndone, 1);
	u->fc_rec = 1;
}

/*
 * 起動の引数 ydk_stackfault=1: スタックの印 (VM_MEMORY_STACK) の付いた mach_vm_map の trap が成功して戻る時、取れた範囲の
 * 頭の 4 ページを書きで先に置く (頭に pthread の構造体、その下から新しいスレッドのスタック)。libpthread はスレッドごとに
 * スタックを同じ番地へ取って返すのを繰り返し、主のスレッドがスタックの頭に書く分と、新しいスレッドの初めの分で、毎回
 * 0 埋めのフォルトが 2 回起きていた (ubench の
 * pthread_create_join で 1 回 約 40 µs。internal/design/perf-3.md の 26)
 */
static int ydk_stackfault = -1;
static uint64_t sf_calls, sf_pages;

static bool
ydk_veh_for_self(void)
{
	if (ydk_host->trap_debug == 1) {
		return false;
	}
	if (ydk_host->trap_debug == 0) {
		return true;
	}
	/* YDK_TRAP=hybrid (trap_debug==2): VEH 許可リストのプロセスだけに 64KB クッションを適用し、通常プロセスを遅くしない */
	static const char *const allow[] = {
		"xpcproxy", "xpcproxy_sim", "busybox", "Python", "sh", "zsh", "bash", "dash", "csh", "tcsh", "ubench", "true", "false",
		"echo", "test", "printf", "ls", "cat", "cp", "mv", "rm", "mkdir", "rmdir", "ln", "chmod", "chown",
		"touch", "sed", "awk", "grep", "egrep", "fgrep", "find", "xargs", "tr", "cut", "sort", "uniq", "wc",
		"head", "tail", "diff", "patch", "env", "dirname", "basename", "realpath", "readlink", "tar", "gzip",
		"gunzip", "bzip2", "xz", "zip", "unzip", "ditto", "rsync", "curl", "git", "make", "gmake", "cmake",
		"ninja", "pkg-config", "clang", "cc", "c++", "ld", "lld", "swift", "swiftc", "swift-frontend", "xcrun",
		"xcodebuild", "codesign", "dsymutil", "libtool", "lipo", "install_name_tool", "strip", "otool", "nm",
		"ar", "ranlib", "mig", "plutil", "PlistBuddy", "defaults", "python", "ruby", "perl", "node", "npm",
		"sw_vers", "uname", "sysctl", "launchctl", "scutil", "diskutil", "pkgutil", "osascript", "open",
		"pbcopy", "pbpaste",
	};
	char nm[17] = "";
	proc_selfname(nm, sizeof(nm));
	for (size_t i = 0; i < sizeof(allow) / sizeof(allow[0]); i++) {
		size_t l = strlen(allow[i]);
		if (strcmp(nm, allow[i]) == 0 ||
		    (strncmp(nm, allow[i], l) == 0 && (nm[l] == '-' || nm[l] == '_' || (nm[l] >= '0' && nm[l] <= '9')))) {
			return true;
		}
	}
	return false;
}

static inline bool
upmap_is_veh(pmap_t pmap)
{
	if (ydk_host->trap_debug == 1) {
		return false;
	}
	if (ydk_host->trap_debug == 0) {
		return true;
	}
	int idx = upmap_slot_fast(pmap);
	if (idx >= 0 && upmap[idx].upid > 0) {
		return upmap[idx].is_veh != 0;
	}
	return ydk_veh_for_self();
}

/*
 * 自己学習型の無名メモリ先置き (alloc_prof。12-14):
 * プロセス名 + VM tag + 確保ページ数 + ASLR 不変呼出元 ID ごとに、確保後 50ms 以内に実際にフォルトしたページ相対位置を覚え、
 * 次回の同じ確保でピンポイント先置きする (guard page を踏まず、tag 60 一時バッファの過剰先置きも防ぐ)
 */
#define AP_TAB 128
#define AP_OFFS 16
#define AP_MAX_OFF_PG 65536u /* 確保先頭から 256MB 以内の初期ページのみ学習 */
static LCK_SPIN_DECLARE(ydk_ap_lck, &ydk_user_lck_grp);
static struct {
	uint64_t name_h;
	uint32_t tag;
	uint32_t npg;
	uint32_t cs_id;
	uint32_t n;
	uint32_t off[AP_OFFS];
	uint64_t used;
} ap_tab[AP_TAB];
static uint64_t ap_clock, ap_win_abs;

static uint64_t
ap_name_hash(void)
{
	char nm[17] = "";
	proc_selfname(nm, sizeof(nm));
	uint64_t h = 0xcbf29ce484222325ull;
	for (int i = 0; i < 16 && nm[i]; i++) {
		h = (h ^ (uint8_t)nm[i]) * 0x100000001b3ull;
	}
	return h | 1ull;
}

/* 戻り番地と 1〜2 段上のフレーム戻り番地の下位 12 ビット (ページ内オフセット) は ASLR に依らず同一呼出元を区別できる */
static uint32_t
ap_callsite(const uint64_t *g)
{
	uint64_t r0 = 0;
	if (g[4] >= YDK_USER_HOST_MIN && g[4] < YDK_USER_MAX - 8 && (g[4] & 7) == 0) {
		(void)copyin(g[4], &r0, sizeof(r0));
	}
	uint32_t h = (uint32_t)(r0 & 0xfffull) * 0x9e3779b1u;
	uint64_t rbp = g[5];
	for (int d = 0; d < 2; d++) {
		if (rbp < YDK_USER_HOST_MIN || rbp >= YDK_USER_MAX - 16 || (rbp & 7) != 0) {
			break;
		}
		uint64_t fr[2] = {0, 0};
		if (copyin(rbp, fr, sizeof(fr)) != 0) {
			break;
		}
		h = (h ^ (uint32_t)(fr[1] & 0xfffull)) * 0x85ebca77u;
		if (fr[0] <= rbp || fr[0] - rbp >= 0x100000ull) {
			break;
		}
		rbp = fr[0];
	}
	return h;
}

static void
ap_note(struct ydk_uthread *u, pmap_t pmap, uint64_t va, int fcls)
{
	if (u == NULL || u->ap_n == 0 || fcls != 0 || ydk_stackfault <= 0) {
		return;
	}
	uint64_t pg = va & ~(uint64_t)PAGE_MASK;
	uint64_t now = mach_absolute_time();
	for (uint8_t step = 0; step < u->ap_n; step++) {
		uint8_t idx = (uint8_t)((u->ap_cur + YDK_AP_RING - 1 - step) % YDK_AP_RING);
		if (u->ap_rec[idx].pmap != pmap || pg < u->ap_rec[idx].base || pg >= u->ap_rec[idx].end) {
			continue;
		}
		if (ap_win_abs != 0 && now - u->ap_rec[idx].t0 > ap_win_abs) {
			return;
		}
		uint64_t off_pg = (pg - u->ap_rec[idx].base) >> PAGE_SHIFT;
		if (off_pg >= AP_MAX_OFF_PG) {
			return;
		}
		uint64_t nh = ap_name_hash();
		uint32_t tag = u->ap_rec[idx].tag, npg = u->ap_rec[idx].npg, csid = u->ap_rec[idx].cs_id;
		/* dyld 一時バッファ (tag 60) は直後に deallocate されるため最大 8 枚までに抑える */
		uint32_t max_o = (tag == 60) ? 8u : AP_OFFS;
		lck_spin_lock(&ydk_ap_lck);
		int hit = -1, lru = 0;
		for (int i = 0; i < AP_TAB; i++) {
			if (ap_tab[i].name_h == nh && ap_tab[i].tag == tag && ap_tab[i].npg == npg && ap_tab[i].cs_id == csid) {
				hit = i;
				break;
			}
			if (ap_tab[i].used < ap_tab[lru].used) {
				lru = i;
			}
		}
		if (hit < 0) {
			hit = lru;
			ap_tab[hit].name_h = nh;
			ap_tab[hit].tag = tag;
			ap_tab[hit].npg = npg;
			ap_tab[hit].cs_id = csid;
			ap_tab[hit].n = 0;
		}
		ap_tab[hit].used = ++ap_clock;
		uint32_t k = 0;
		while (k < ap_tab[hit].n && ap_tab[hit].off[k] != (uint32_t)off_pg) {
			k++;
		}
		if (k == ap_tab[hit].n && ap_tab[hit].n < max_o) {
			ap_tab[hit].off[ap_tab[hit].n++] = (uint32_t)off_pg;
		}
		lck_spin_unlock(&ydk_ap_lck);
		return;
	}
}

/* 起動の引数 ydk_apblk (下の stack_prefault の中と、mach_vm_map の整列) */
static int
apblk_mode(void)
{
	static int m = -1;
	if (m < 0) {
		int v = 0;
		(void)PE_parse_boot_argn("ydk_apblk", &v, sizeof(v));
		m = v > 0 ? v : 0;
	}
	return m;
}

static void
stack_prefault(struct ydk_uthread *u, thread_t th, x86_saved_state64_t *ss)
{
	const uint64_t *g = u->ev.regs.gpr;
	uint64_t sc = g[0];
	if (sc != 0x100000full && sc != 0x100000aull && sc != 0x20000c5ull) {
		return;
	}
	if (ydk_stackfault < 0) {
		int v = 0;
		(void)PE_parse_boot_argn("ydk_stackfault", &v, sizeof(v));
		/* 12-13: 2〜8 は置くページの数 (1 は前のとおり 4 枚、VEH の口で大きいスタックなら 8 枚) */
		ydk_stackfault = v > 0 ? v : 0;
	}
	if (ydk_stackfault <= 0) {
		return;
	}
	if (__improbable(ap_win_abs == 0)) {
		nanoseconds_to_absolutetime(50ull * NSEC_PER_MSEC, &ap_win_abs);
	}
	uint32_t tag = 0;
	uint64_t addr = 0, size = 0;
	bool anywhere = false;
	if (sc == 0x100000full) {
		/* _kernelrpc_mach_vm_map_trap(target, *address, size, mask, flags, cur_protection): rdi rsi rdx r10 r8 r9 */
		if (ss->rax != 0 || !(g[9] & VM_PROT_WRITE)) {
			return;
		}
		tag = (uint32_t)((g[8] >> 24) & 0xff);
		anywhere = (g[8] & 1) != 0;
		size = g[2];
		if (size < PAGE_SIZE || copyin(g[6], &addr, sizeof(addr)) != 0) {
			return;
		}
	} else if (sc == 0x100000aull) {
		/* _kernelrpc_mach_vm_allocate_trap(target, *address, size, flags): rdi rsi rdx r10 */
		if (ss->rax != 0) {
			return;
		}
		tag = (uint32_t)((g[10] >> 24) & 0xff);
		anywhere = (g[10] & 1) != 0;
		size = g[2];
		if (size < PAGE_SIZE || copyin(g[6], &addr, sizeof(addr)) != 0) {
			return;
		}
	} else {
		/* mmap(addr, len, prot, flags, fd, offset): MAP_ANON + PROT_WRITE で明示 VM タグ付きのみ (tag=0 / fd=-1 は対象外) */
		if ((ss->isf.rflags & EFL_CF) || !(g[10] & 0x1000) || !(g[2] & VM_PROT_WRITE)) {
			return;
		}
		int32_t fd = (int32_t)g[8];
		if (fd <= 0) {
			return;
		}
		tag = (uint32_t)(((uint32_t)fd >> 24) & 0xff);
		anywhere = true;
		addr = ss->rax;
		size = g[6];
	}
	if (addr < YDK_USER_HOST_MIN || size < PAGE_SIZE || addr + size <= addr || addr + size > 0x7FF800000000ull) {
		return;
	}
	vm_map_t map = th->map;
	pmap_t pmap = vm_map_pmap(map);
	bool is_stack = (tag == VM_MEMORY_STACK && size >= 4 * PAGE_SIZE);
	if (is_stack) {
		uint64_t npg = (upmap_is_veh(pmap) && ydk_host->trap_debug == 0 && size >= 8 * PAGE_SIZE) ? 8 : 4;
		if (ydk_stackfault >= 2 && ydk_stackfault <= 8 && (uint64_t)ydk_stackfault * PAGE_SIZE <= size) {
			npg = (uint64_t)ydk_stackfault;
		}
		uint64_t lo = (addr + size - npg * PAGE_SIZE) & ~(uint64_t)PAGE_MASK;
		if (sc != 0x20000c5ull &&
		    !vm_map_check_protection(map, lo, lo + npg * PAGE_SIZE, VM_PROT_READ | VM_PROT_WRITE, VM_SANITIZE_CALLER_USERACC)) {
			return;
		}
		__atomic_fetch_add(&sf_calls, 1, __ATOMIC_RELAXED);
		int dslot = npg > 1 ? ydk_replay_sync_begin(pmap) : -1;
		uint64_t done[8];
		uint32_t ndone = 0;
		/*
		 * ydk_subview=1: 末尾 2 ページ (pthread_t 8KB) が同一 64KB 塊内なら連続物理ページで 1 つの 8KB ビューにする。
		 * 先頭のスタック側ページ (npg >= 3 の i < npg - 2) は先に通常確保し、bsdthread_terminate の unmap が 8KB ビューを
		 * 割らないように分離する (かつ pmap_expand を先に済ませて連続ページを奪われないようにする)
		 */
		uint64_t pair_start = (subview_mode() > 0 && ydk_contig > 0 && npg >= 2 &&
		    (((lo + (npg - 2) * PAGE_SIZE) & ~0xffffull) == ((lo + (npg - 1) * PAGE_SIZE) & ~0xffffull)))
		    ? (npg - 2) : npg;
		int cslot = -1;
		for (uint64_t i = 0; i < npg; i++) {
			uint64_t va = lo + i * PAGE_SIZE;
			if (i == pair_start && cslot < 0 && pmap_pte(pmap, va) != NULL) {
				cslot = ct_begin_small(2);
			}
			if (vm_fault(map, va, VM_PROT_READ | VM_PROT_WRITE, FALSE, VM_KERN_MEMORY_NONE, THREAD_UNINT, NULL, 0) ==
			    KERN_SUCCESS) {
				__atomic_fetch_add(&sf_pages, 1, __ATOMIC_RELAXED);
				if (ndone < 8) {
					done[ndone++] = va;
				}
			}
		}
		if (cslot >= 0) {
			ct_end(cslot);
		}
		ydk_replay_sync_flush_ex(dslot, pmap, done, ndone, 0);
		return;
	}

	/* 非スタックの無名確保: alloc_prof で学習・再生する対象か判定 */
	bool track = false;
	if (tag == 11) {
		track = true; /* MALLOC_NANO (FIXED 確保も対象) */
	} else if (tag == 0) {
		track = anywhere && ((sc == 0x100000aull && size <= 64 * PAGE_SIZE) ||
				     (sc == 0x100000full && size <= 256 * PAGE_SIZE));
	} else if (anywhere && size <= 8192 * PAGE_SIZE) {
		track = true; /* tag 1/2/7 (libmalloc), 60 (dyld), 73 (os_alloc_once) など */
	}
	if (!track) {
		return;
	}
	uint64_t base_pg = addr & ~(uint64_t)PAGE_MASK;
	uint64_t avail = ((addr + size) - base_pg) >> PAGE_SHIFT;
	if (avail == 0) {
		return;
	}
	uint32_t npg_key = avail > 0xffffffffull ? 0xffffffffu : (uint32_t)avail;
	uint32_t csid = ap_callsite(g);
	/* 直近確保リングへ登録 (この後 50ms 以内の未先置きフォルトを学習する) */
	uint8_t ridx = u->ap_cur;
	u->ap_rec[ridx].pmap = pmap;
	u->ap_rec[ridx].base = base_pg;
	u->ap_rec[ridx].end = base_pg + (avail << PAGE_SHIFT);
	u->ap_rec[ridx].t0 = mach_absolute_time();
	u->ap_rec[ridx].tag = tag;
	u->ap_rec[ridx].npg = npg_key;
	u->ap_rec[ridx].cs_id = csid;
	u->ap_cur = (uint8_t)((ridx + 1) % YDK_AP_RING);
	if (u->ap_n < YDK_AP_RING) {
		u->ap_n++;
	}

	/* 初回から効く安全な規定ページ + 学習済みオフセットの和集合を先置き */
	uint32_t max_o = (tag == 60) ? 8u : AP_OFFS;
	uint32_t offs[AP_OFFS];
	uint32_t noffs = 0;
	uint32_t fb = 0;
	if (tag == 73 && size <= 16 * PAGE_SIZE) {
		fb = 1;
	} else if (tag == 11) {
		fb = 1;
	} else if (tag == 60 && size <= 512 * PAGE_SIZE) {
		fb = (avail >= 4) ? 3u : 1u;
	} else if (tag == 0 && sc == 0x100000aull && size <= 16 * PAGE_SIZE) {
		fb = 1;
	}
	for (uint32_t i = 0; i < fb && noffs < max_o; i++) {
		offs[noffs++] = i;
	}
	uint64_t nh = ap_name_hash();
	lck_spin_lock(&ydk_ap_lck);
	for (int i = 0; i < AP_TAB; i++) {
		if (ap_tab[i].name_h == nh && ap_tab[i].tag == tag && ap_tab[i].npg == npg_key && ap_tab[i].cs_id == csid) {
			ap_tab[i].used = ++ap_clock;
			for (uint32_t j = 0; j < ap_tab[i].n && noffs < max_o; j++) {
				uint32_t o = ap_tab[i].off[j];
				if ((uint64_t)o >= avail) {
					continue;
				}
				bool dup = false;
				for (uint32_t k = 0; k < noffs; k++) {
					if (offs[k] == o) {
						dup = true;
						break;
					}
				}
				if (!dup) {
					offs[noffs++] = o;
				}
			}
			break;
		}
	}
	lck_spin_unlock(&ydk_ap_lck);
	if (noffs == 0) {
		return;
	}
	/* オフセットを昇順に並べ、同一 64KB 塊内の連続オフセットは連続物理ページで subview にまとめる */
	for (uint32_t i = 1; i < noffs; i++) {
		uint32_t o = offs[i];
		uint32_t j = i;
		while (j > 0 && offs[j - 1] > o) {
			offs[j] = offs[j - 1];
			j--;
		}
		offs[j] = o;
	}
	/* 範囲全体の RW 確認を 1 回で済ませ、個別 vm_map ロック往復を省く */
	bool whole_rw = (sc == 0x20000c5ull) ||
	    vm_map_check_protection(map, base_pg, base_pg + (avail << PAGE_SHIFT), VM_PROT_READ | VM_PROT_WRITE,
	        VM_SANITIZE_CALLER_USERACC);
	__atomic_fetch_add(&sf_calls, 1, __ATOMIC_RELAXED);
	/*
	 * ydk_apblk=N (既定 0 で切る。12-16): 64KB の境から始まる確保で、頭の塊の 16 枚のうち N 枚以上を先に置くなら、続きの物理ページで
	 * 塊をまるごと置き、ビュー 1 つにする。dyld は exec のたびに 128KB の作業領域を 7 回取っては返し、毎回 4KB のビューを
	 * 8 枚置いて 8 枚外していた (posix_spawn 1 回で vm_map と deallocate に約 440 µs)
	 */
	int apblk = apblk_mode();
	if (ydk_tl_active()) {
		tl_note('g', base_pg, (avail << 32) | ((uint64_t)tag << 16) | noffs); /* 調べの時系列: 取った番地、枚数、tag、先に置く枚数 */
	}
	if (apblk > 0 && ydk_contig > 0 && whole_rw && (base_pg & 0xffffull) == 0 && avail >= 16 && pmap_pte(pmap, base_pg) != NULL) {
		uint32_t c0 = 0;
		while (c0 < noffs && offs[c0] < 16) {
			c0++;
		}
		int fresh = c0 >= (uint32_t)apblk;
		for (uint64_t va = base_pg; fresh && va < base_pg + 0x10000ull; va += PAGE_SIZE) {
			pt_entry_t *pte = pmap_pte(pmap, va);
			fresh = pte != NULL && !(*pte & INTEL_PTE_VALID);
		}
		int cs = fresh ? ct_begin() : -1;
		if (cs >= 0) {
			ct_slot[cs].lo = base_pg;
			ct_slot[cs].hi = base_pg + 0x10000ull;
			ct_slot[cs].dpmap = pmap;
			for (uint64_t va = base_pg; va < base_pg + 0x10000ull; va += PAGE_SIZE) {
				if (vm_fault(map, va, VM_PROT_READ | VM_PROT_WRITE, FALSE, VM_KERN_MEMORY_NONE, THREAD_UNINT, NULL, 0) !=
				    KERN_SUCCESS) {
					break;
				}
				__atomic_fetch_add(&sf_pages, 1, __ATOMIC_RELAXED);
			}
			ct_end(cs);
			__atomic_fetch_add(&sf_blocks, 1, __ATOMIC_RELAXED);
		}
	}
	int dslot = noffs > 1 ? ydk_replay_sync_begin(pmap) : -1;
	uint64_t done[AP_OFFS];
	uint32_t ndone = 0;
	for (uint32_t i = 0; i < noffs; i++) {
		uint64_t va = base_pg + ((uint64_t)offs[i] << PAGE_SHIFT);
		pt_entry_t *pte = pmap_pte(pmap, va);
		if (pte != NULL && (*pte & INTEL_PTE_VALID) && (*pte & INTEL_PTE_WRITE)) {
			continue;
		}
		if (!whole_rw &&
		    !vm_map_check_protection(map, va, va + PAGE_SIZE, VM_PROT_READ | VM_PROT_WRITE, VM_SANITIZE_CALLER_USERACC)) {
			continue;
		}
		if (vm_fault(map, va, VM_PROT_READ | VM_PROT_WRITE, FALSE, VM_KERN_MEMORY_NONE, THREAD_UNINT, NULL, 0) ==
		    KERN_SUCCESS) {
			__atomic_fetch_add(&sf_pages, 1, __ATOMIC_RELAXED);
			if (ndone < AP_OFFS) {
				done[ndone++] = va;
			}
		}
	}
	ydk_replay_sync_flush_ex(dslot, pmap, done, ndone, (tag == 11 && ndone >= 4) ? 1 : 0);
}

static void
prot_prefault(struct ydk_uthread *u, thread_t th, x86_saved_state64_t *ss)
{
	if (u != NULL && u->fk_dslot > 0) {
		int dslot = u->fk_dslot - 1;
		pmap_t pmap = u->fk_pmap;
		u->fk_dslot = 0;
		u->fk_pmap = PMAP_NULL;
		if (ydk_forkcow > 0 && u->ev.kind == YDK_UEV_SYSCALL && u->ev.regs.gpr[0] == 0x2000002ull &&
		    !(ss->isf.rflags & EFL_CF) && ss->rdx == 0 && pmap == vm_map_pmap(th->map)) {
			vm_map_t map = th->map;
			__atomic_fetch_add(&fk_calls, 1, __ATOMIC_RELAXED);
			if (++u->fc_runs % 32 == 0) {
				u->fc_n = 0;
				u->fc_rec = 1;
			} else {
				for (uint32_t i = 0; i < u->fc_n; i++) {
					pt_entry_t *pte = pmap_pte(pmap, u->fc_va[i]);
					if (pte != NULL && (*pte & INTEL_PTE_VALID) && (*pte & INTEL_PTE_WRITE)) {
						continue;
					}
					if (vm_fault(map, u->fc_va[i], VM_PROT_READ | VM_PROT_WRITE, FALSE, VM_KERN_MEMORY_NONE,
					    THREAD_UNINT, NULL, 0) == KERN_SUCCESS) {
						__atomic_fetch_add(&fk_pages, 1, __ATOMIC_RELAXED);
					}
				}
				u->fc_rec = 1;
			}
		}
		uint32_t nv = u->fk_nvas;
		u->fk_nvas = 0;
		replay_sync_flush_impl(dslot, pmap, u->fk_vas, nv, 0, 1);
		return;
	}
	if (u != NULL && u->pp_dslot > 0) {
		int dslot = u->pp_dslot - 1;
		uint64_t bits = u->pp_bits, lo = u->pp_lo, hi = u->pp_hi;
		pmap_t pmap = u->pp_pmap;
		u->pp_dslot = 0;
		u->pp_bits = 0;
		u->pp_hi = 0;
		u->pp_pmap = PMAP_NULL;
		if (u->ev.kind == YDK_UEV_SYSCALL && ss->rax == 0 && bits != 0 && pmap == vm_map_pmap(th->map)) {
			vm_map_t map = th->map;
			for (uint64_t i = 0; i < 64; i++) {
				if (!(bits & (1ull << i))) {
					continue;
				}
				uint64_t va = lo + i * PAGE_SIZE;
				pt_entry_t *pte = pmap_pte(pmap, va);
				if (pte != NULL && (*pte & INTEL_PTE_VALID) && (*pte & INTEL_PTE_WRITE)) {
					continue;
				}
				if (vm_fault(map, va, VM_PROT_READ | VM_PROT_WRITE, FALSE, VM_KERN_MEMORY_NONE, THREAD_UNINT, NULL, 0) ==
				    KERN_SUCCESS) {
					__atomic_fetch_add(&pp_copy_pages, 1, __ATOMIC_RELAXED);
				}
			}
		}
		replay_sync_end_slot(dslot);
		if (pmap != PMAP_NULL && hi > lo) {
			int idx = upmap_slot_fast(pmap);
			if (idx >= 0 && upmap[idx].upid > 0 && !upmap[idx].dying) {
				ydk_pmap_sync_lock(pmap);
				(void)user_sync_range(pmap, upmap[idx].upid, lo, hi, 0);
				ydk_pmap_sync_unlock(pmap);
			}
		}
		return;
	}
	if (u != NULL && u->ev.kind == YDK_UEV_SYSCALL && ydk_align64k > 0) {
		const uint64_t *ag = u->ev.regs.gpr;
		if (ag[0] == 0x2000049ull && !(ss->isf.rflags & EFL_CF) && ag[6] >= 0x10000ull &&
		    (ag[7] & 0xffffull) == 0 && ag[7] >= 0x100000000ull && ag[7] < 0x7FF800000000ull) {
			/* munmap(addr, len) で 64KB 整列領域が空いた: 次回の mmap ヒントに記憶して走査を省く */
			int sl = upmap_slot_fast(vm_map_pmap(th->map));
			if (sl >= 0) {
				upmap[sl].mmap_hint = ag[7];
			}
		} else if (ag[0] == 0x20000c5ull && !(ss->isf.rflags & EFL_CF) && ag[7] == 0 && (ag[10] & 0x1000u) &&
		    !(ag[10] & 0x10u) && ag[6] >= 0x10000ull) {
			int sl = upmap_slot_fast(vm_map_pmap(th->map));
			if (sl >= 0) {
				if ((ss->rax & 0xffffull) == 0 && ss->rax >= 0x100000000ull) {
					uint64_t nxt = ss->rax + ((ag[6] + 0xffffull) & ~0xffffull);
					upmap[sl].mmap_hint = (nxt > ss->rax && nxt < 0x7FF800000000ull) ? nxt : 0;
				} else {
					upmap[sl].mmap_hint = 0; /* ヒントが外れたので次回探索し直す */
				}
			}
		}
	}
	if (u != NULL && u->ev.kind == YDK_UEV_SYSCALL && ydk_forkcow != 0) {
		forkcow_return(u, th, ss);
	}
	if (u != NULL && u->ev.kind == YDK_UEV_SYSCALL && ydk_stackfault != 0) {
		stack_prefault(u, th, ss);
	}
	if (ydk_protfault == 0 && ydk_mmapfault == 0) {
		return;
	}
	if (u == NULL || u->ev.kind != YDK_UEV_SYSCALL) {
		return;
	}
	syscall_prefault_init();
	const uint64_t *g = u->ev.regs.gpr; /* syscall に入った時のレジスタ (rax、rcx、rdx、rbx、rsp、rbp、rsi、rdi、r8〜r15) */
	vm_map_t map = th->map;
	if (u->pp_bits != 0) {
		/* VM_PROT_COPY の後: 入る前に PTE のあったページを、書けなくなっていれば書きで解く (私的な写しなので汚さない) */
		uint64_t bits = u->pp_bits, lo = u->pp_lo;
		u->pp_bits = 0;
		if (ss->rax == 0) {
			pmap_t pmap = vm_map_pmap(map);
			int dslot = ydk_replay_sync_begin(pmap);
			uint64_t done[64];
			uint32_t ndone = 0;
			for (uint64_t i = 0; i < 64; i++) {
				if (!(bits & (1ull << i))) {
					continue;
				}
				uint64_t va = lo + i * PAGE_SIZE;
				pt_entry_t *pte = pmap_pte(pmap, va);
				if (pte != NULL && (*pte & INTEL_PTE_VALID) && (*pte & INTEL_PTE_WRITE)) {
					continue;
				}
				if (vm_fault(map, va, VM_PROT_READ | VM_PROT_WRITE, FALSE, VM_KERN_MEMORY_NONE, THREAD_UNINT, NULL, 0) ==
				    KERN_SUCCESS) {
					__atomic_fetch_add(&pp_copy_pages, 1, __ATOMIC_RELAXED);
					if (ndone < 64) {
						done[ndone++] = va;
					}
				}
			}
			ydk_replay_sync_flush(dslot, pmap, done, ndone);
		}
		return;
	}
	if (ydk_mmapfault > 0 && g[0] == 0x20000c5ull && !(ss->isf.rflags & EFL_CF)) {
		/* mmap(addr, len, prot, flags, fd, offset): rdi rsi rdx r10 r8 r9。ファイルの私的な読みで 16 ページまで */
		uint64_t a = ss->rax, len = g[6], prot = g[2], flags = g[10];
		int32_t fd = (int32_t)g[8];
		if (fd >= 0 && !(flags & 0x1000) && (flags & 0x2) && (prot & 1) && len > 0 && len <= 16 * PAGE_SIZE &&
		    a + len <= 0x7FF800000000ull) {
			pmap_t pmap = vm_map_pmap(map);
			__atomic_fetch_add(&mf_calls, 1, __ATOMIC_RELAXED);
			int dslot = len > PAGE_SIZE ? ydk_replay_sync_begin(pmap) : -1;
			uint64_t done[16];
			uint32_t ndone = 0;
			for (uint64_t va = a & ~(uint64_t)PAGE_MASK; va < a + len; va += PAGE_SIZE) {
				if (vm_fault(map, va, VM_PROT_READ, FALSE, VM_KERN_MEMORY_NONE, THREAD_UNINT, NULL, 0) != KERN_SUCCESS) {
					break;
				}
				__atomic_fetch_add(&mf_pages, 1, __ATOMIC_RELAXED);
				if (ndone < 16) {
					done[ndone++] = va;
				}
			}
			ydk_replay_sync_flush(dslot, pmap, done, ndone);
		}
		return;
	}
	if (ydk_protfault <= 0) {
		return;
	}
	uint64_t addr, size, prot;
	if (g[0] == 0x100000eull) {
		/* _kernelrpc_mach_vm_protect_trap(target, address, size, set_maximum, new_protection): rdi rsi rdx r10 r8 */
		if (ss->rax != 0 || g[10] != 0) {
			return;
		}
		addr = g[6];
		size = g[2];
		prot = g[8];
	} else if (g[0] == 0x200004aull) {
		/* mprotect(addr, len, prot) */
		if (ss->isf.rflags & EFL_CF) {
			return;
		}
		addr = g[7];
		size = g[6];
		prot = g[2];
	} else {
		return;
	}
	uint64_t lo = addr & ~(uint64_t)PAGE_MASK, hi = (addr + size + PAGE_MASK) & ~(uint64_t)PAGE_MASK;
	if (ydk_tl > 0 && hi > lo && hi - lo <= 64 * PAGE_SIZE) {
		/* 調べ: 保護の値と、範囲の PTE の状態 (無い / 読むだけ / 書ける) の数 */
		uint32_t none = 0, ro = 0, rw = 0;
		for (uint64_t va = lo; va < hi; va += PAGE_SIZE) {
			pt_entry_t *pte = pmap_pte(vm_map_pmap(th->map), va);
			if (pte == NULL || !(*pte & INTEL_PTE_VALID)) {
				none++;
			} else if (*pte & INTEL_PTE_WRITE) {
				rw++;
			} else {
				ro++;
			}
		}
		tl_note('p', addr, prot | ((uint64_t)none << 8) | ((uint64_t)ro << 24) | ((uint64_t)rw << 40));
	}
	if (!(prot & VM_PROT_WRITE)) {
		return;
	}
	if (hi <= lo || hi - lo > 64 * PAGE_SIZE || hi > 0x7FF800000000ull) {
		return;
	}
	pmap_t pmap = vm_map_pmap(map);
	/* ydk_tfrd (task/vm_map ロック) の前に、書き不足の valid RO PTE が 1 枚でも存在するかロック無しで先確認する (12-14) */
	uint64_t ro[64];
	uint32_t nro = 0;
	for (uint64_t va = lo; va < hi; va += PAGE_SIZE) {
		pt_entry_t *pte = pmap_pte(pmap, va);
		if (pte != NULL && (*pte & INTEL_PTE_VALID) && !(*pte & INTEL_PTE_WRITE)) {
			ro[nro++] = va;
		}
	}
	if (nro == 0) {
		return;
	}
	uintptr_t vp = 0;
	uint32_t vid = 0;
	bool shared = false;
	uint64_t start = 0, len = 0;
	if (ydk_tfrd(3, lo, 0, &vp, &vid, &shared, &start, &len) && vp != 0 && start < hi) {
		return; /* 範囲にファイルの領域がある */
	}
	__atomic_fetch_add(&pp_calls, 1, __ATOMIC_RELAXED);
	int dslot = nro > 1 ? ydk_replay_sync_begin(pmap) : -1;
	uint64_t done[64];
	uint32_t ndone = 0;
	for (uint32_t i = 0; i < nro; i++) {
		if (vm_fault(map, ro[i], VM_PROT_READ | VM_PROT_WRITE, FALSE, VM_KERN_MEMORY_NONE, THREAD_UNINT, NULL, 0) ==
		    KERN_SUCCESS) {
			__atomic_fetch_add(&pp_pages, 1, __ATOMIC_RELAXED);
			done[ndone++] = ro[i];
		}
	}
	ydk_replay_sync_flush(dslot, pmap, done, ndone);
}

/*
 * ファイルのコードの実行のフォルトの先置き (起動の引数 ydk_faround_exec=枚数、2 の冪、既定 0 で切る。todo の safarislow)。
 * 共有キャッシュの外の大きな dylib (Safari の更新で Cryptex の StagedFrameworks から読む WebCore、JavaScriptCore など) は、
 * 影がまとめて写せないので、プロセスごとにコードのページを 4KB ずつ実行のフォルトで写す (WebContent 1 つで 4,000 回余り)。
 * 実行のフォルトの時に、そのページを含む「枚数」ページの塊の残りも vm_fault で置く。同じファイルのページはほかのプロセスが
 * もう読み込んでいることが多く、置くだけで済む。共有領域は影が受けるので掛けない
 */
/*
 * 共有領域の読みのフォルトの先置き (起動の引数 ydk_faround_shr=枚数、2 の冪、既定 0 で切る。todo の safarislow)。
 * Safari の更新で入った WebKit (Cryptex の StagedFrameworks) は共有キャッシュの中の WebKit を上書きするので、dyld が共有
 * キャッシュの __DATA_CONST の表 (GOT) を新しい WebKit に向け直す (キャッシュの patch)。そのために区画を書ける形に替えるので
 * 影がその区画で切られ、プロセスごとに 1 ページずつ読みのフォルトで写す (WebKit の 7 つのプロセスで __DATA_CONST に 3 万回余り)。
 * 影の外の読みのフォルトの時に、そのページを含む「枚数」ページの塊の残りも vm_fault で置く。影の上のページは
 * ydk_shadow_take がホストに置かない (中身が影と同じなら)
 */
/*
 * ファイルの私的な写しへの書きの先置き (起動の引数 ydk_facow=1。既定 0 で前の形。利用者「フォルトを減らしまくって」12-06)。
 * 新しいプロセスの立ち上げで一番多いフォルトは、ライブラリの __DATA などへの書き (WebContent 1 つで 4 万回)。dyld は fixup の
 * ためにページを読み (ファイルのページを読むだけで置く)、次に書く (COW。PTE があって書けない、fault_classify の 2)。
 * 前の先置きは無名のメモリの、まだ置いていないページへの書き (0) だけを見ていた。ここでは、続けて書いているファイルの私的な
 * 写し (MAP_PRIVATE。地図の項目が needs_copy か、object が内側のもの) なら、先のまだ置いていないページを書きで先に置く
 * (COW の写しを作る)。共有の写し (MAP_SHARED) は先に書くとファイルへの書き戻しが増えるので除く。地図の項目の終わりで止める
 */
static bool
fa_cow_private(vm_map_t map, uint64_t va, uint64_t *entry_end)
{
	vm_map_entry_t e = VM_MAP_ENTRY_NULL;
	bool ok = false;
	/* vm_map_lock_read は arch 層から呼べない (無い記号)。shadow_ydk.c の collect_bad と同じ錠と引き方 */
	vm_map_ilk_lock_shared(map);
	if (vm_map_lookup_or_next(map, (vm_map_address_t)va, &e) && !e->is_sub_map && (e->protection & VM_PROT_WRITE)) {
		vm_object_t o = VME_OBJECT(e);
		ok = e->needs_copy || (o != VM_OBJECT_NULL && o->internal);
		*entry_end = e->vme_end;
	}
	vm_map_ilk_unlock_shared(map);
	return ok;
}

static void
cow_write_around(struct ydk_uthread *u, vm_map_t map, uint64_t pg, int win, uint64_t entry_end)
{
	pmap_t pmap = vm_map_pmap(map);
	if (ydk_contig > 0) {
		uint64_t end = ((pg + (uint64_t)win * PAGE_SIZE) | 0xffffull) & ~(uint64_t)PAGE_MASK;
		if (end >= entry_end) {
			end = entry_end >= PAGE_SIZE ? entry_end - PAGE_SIZE : pg;
		}
		if (end > pg) {
			win = (int)((end - pg) / PAGE_SIZE);
		}
	}
	uint64_t wend = pg + (uint64_t)win * PAGE_SIZE;
	uint64_t last = pg;
	int slot = -1;
	for (int i = 1; i <= win; i++) {
		uint64_t va = pg + (uint64_t)i * PAGE_SIZE;
		if (va >= entry_end || va >= 0x7FF800000000ull) {
			break;
		}
		/* cowview (12-14): 未マップの 64KB 塊なら ct_begin で連続物理ページ 16 枚を 1 ビューにまとめる (1 ページ消費を毎回検査) */
		if (ydk_contig > 0 && slot < 0 && (va & 0xffffull) == 0 && va + 0x10000ull <= entry_end &&
		    va + 0xf000ull <= wend && va + 0x10000ull <= 0x7FF800000000ull && pmap_pte(pmap, va) != NULL) {
			int fresh = 1;
			for (uint64_t a = va; a < va + 0x10000ull && fresh; a += PAGE_SIZE) {
				pt_entry_t *p0 = pmap_pte(pmap, a);
				fresh = p0 != NULL && !(*p0 & INTEL_PTE_VALID);
			}
			if (fresh) {
				slot = ct_begin();
				if (slot >= 0) {
					ct_slot[slot].lo = va;
					ct_slot[slot].hi = va + 0x10000ull;
					ct_slot[slot].dpmap = pmap;
				}
			}
		}
		pt_entry_t *pte = pmap_pte(pmap, va);
		if (pte != NULL && (*pte & INTEL_PTE_VALID)) {
			break; /* もう置いてある (その先は触らない) */
		}
		vm_page_t expect_next = (slot >= 0 && ct_slot[slot].head != VM_PAGE_NULL) ? NEXT_PAGE(ct_slot[slot].head) : VM_PAGE_NULL;
		if (vm_fault(map, va, VM_PROT_READ | VM_PROT_WRITE, FALSE, VM_KERN_MEMORY_NONE, THREAD_UNINT, NULL, 0) != KERN_SUCCESS) {
			break;
		}
		last = va;
		__atomic_fetch_add(&fw_pages, 1, __ATOMIC_RELAXED);
		if (slot >= 0 && ct_slot[slot].head != expect_next) {
			/* vnode page-in 等が ct_slot から余分にページを取った場合は即終了して 4KB 同期に戻す */
			ct_end(slot);
			slot = -1;
		} else if (slot >= 0 && (va & 0xffffull) == 0xf000ull) {
			ct_end(slot);
			slot = -1;
		}
	}
	if (slot >= 0) {
		ct_end(slot);
	}
	__atomic_fetch_add(&fw_trips, 1, __ATOMIC_RELAXED);
	if (u != NULL) {
		u->fa_last = last;
	}
}
static void
shared_read_around(vm_map_t map, uint64_t pg)
{
	uint64_t span = (uint64_t)ydk_faround_shr * PAGE_SIZE;
	uint64_t lo = pg & ~(span - 1);
	pmap_t pmap = vm_map_pmap(map);
	int dslot = faramp_mode() > 0 ? ydk_replay_sync_begin(pmap) : -1;
	uint64_t done[64];
	uint32_t ndone = 0;
	for (uint64_t va = lo; va < lo + span; va += PAGE_SIZE) {
		if (va == pg) {
			continue;
		}
		pt_entry_t *pte = pmap_pte(pmap, va);
		if (pte != NULL && (*pte & INTEL_PTE_VALID)) {
			continue;
		}
		if (vm_fault(map, va, VM_PROT_READ, FALSE, VM_KERN_MEMORY_NONE, THREAD_UNINT, NULL, 0) != KERN_SUCCESS) {
			break;
		}
		__atomic_fetch_add(&fs_pages, 1, __ATOMIC_RELAXED);
		if (dslot >= 0) {
			done[ndone++] = va;
			if (ndone == 64) {
				ydk_replay_sync_flush_ex(dslot, pmap, done, ndone, 1);
				ndone = 0;
				dslot = ydk_replay_sync_begin(pmap);
			}
		}
	}
	if (dslot >= 0) {
		ydk_replay_sync_flush_ex(dslot, pmap, done, ndone, 1);
	}
	__atomic_fetch_add(&fs_trips, 1, __ATOMIC_RELAXED);
}
static void
file_exec_around(vm_map_t map, uint64_t pg)
{
	if (pg >= 0x7FF800000000ull) {
		return;
	}
	uintptr_t vp = 0;
	uint32_t vid = 0;
	bool shared = false;
	uint64_t start = 0, len = 0;
	if (!ydk_tfrd(1, pg, 1, &vp, &vid, &shared, &start, &len) || vp == 0) {
		return; /* 無名のメモリ (JIT など) */
	}
	uint64_t end = start + len;
	uint64_t span = (uint64_t)ydk_faround_exec * PAGE_SIZE;
	uint64_t lo = pg & ~(span - 1);
	pmap_t pmap = vm_map_pmap(map);
	uint64_t t0 = mach_absolute_time(), n = 0;
	for (uint64_t va = lo; va < lo + span; va += PAGE_SIZE) {
		if (va == pg || va < start || va >= end) {
			continue;
		}
		pt_entry_t *pte = pmap_pte(pmap, va);
		if (pte != NULL && (*pte & INTEL_PTE_VALID)) {
			continue;
		}
		if (vm_fault(map, va, VM_PROT_READ | VM_PROT_EXECUTE, FALSE, VM_KERN_MEMORY_NONE, THREAD_UNINT, NULL, 0) != KERN_SUCCESS) {
			break;
		}
		n++;
		__atomic_fetch_add(&fx_pages, 1, __ATOMIC_RELAXED);
	}
	if (n > 0) {
		__atomic_fetch_add(&fx_ns, mach_absolute_time() - t0, __ATOMIC_RELAXED);
	}
	__atomic_fetch_add(&fx_trips, 1, __ATOMIC_RELAXED);
	/*
	 * 調べ (12-12): 先置きの後の 64KB の塊の 16 枚が、物理番地の上りに続いて同じ保護か (= 今の 1 枚ずつの umap の代わりに
	 * ビュー 1 つで置けたか)。ページキャッシュのページは続いている保証が無いので、64KB のビューにまとめる前に数える
	 */
	if (span == 0x10000ull && lo >= start && lo + span <= end) {
		int hole = 0;
		for (int i = 0; i < 16; i++) {
			pt_entry_t *pte = pmap_pte(pmap, lo + (uint64_t)i * PAGE_SIZE);
			if (pte == NULL || !(*pte & INTEL_PTE_VALID)) {
				hole = 1;
				break;
			}
		}
		__atomic_fetch_add(hole ? &fx_c64_hole : run64_pa(pmap, lo) != 0 ? &fx_c64_up : &fx_c64_mixed, 1, __ATOMIC_RELAXED);
	} else {
		__atomic_fetch_add(&fx_c64_edge, 1, __ATOMIC_RELAXED);
	}
}
static void
fault_around(struct ydk_uthread *u, vm_map_t map, uint64_t addr, uint64_t err, int cls)
{
	if (ydk_faround_exec < 0) {
		int x = 0;
		(void)PE_parse_boot_argn("ydk_faround_exec", &x, sizeof(x));
		ydk_faround_exec = (x >= 2 && x <= 256 && !(x & (x - 1))) ? x : 0;
		int cw = 0;
		(void)PE_parse_boot_argn("ydk_facow", &cw, sizeof(cw));
		ydk_facow = cw > 0;
		int y = 0;
		(void)PE_parse_boot_argn("ydk_faround_shr", &y, sizeof(y));
		ydk_faround_shr = (y >= 2 && y <= 256 && !(y & (y - 1))) ? y : 0;
	}
	if (ydk_faround_file < 0) {
		int f = 0;
		(void)PE_parse_boot_argn("ydk_faround_file", &f, sizeof(f));
		ydk_faround_file = f > 0;
		int c = 0;
		(void)PE_parse_boot_argn("ydk_contig", &c, sizeof(c));
		ydk_contig = c > 0 ? c : 0;
		int br = 0;
		(void)PE_parse_boot_argn("ydk_bigrun", &br, sizeof(br));
		ydk_bigrun = br > 0 && ydk_contig > 0;
	}
	if (ydk_faround < 0) {
		int v = 8;
		(void)PE_parse_boot_argn("ydk_faround", &v, sizeof(v));
		int m = 64;
		(void)PE_parse_boot_argn("ydk_famax", &m, sizeof(m));
		v = v < 0 ? 0 : (v > 64 ? 64 : v);
		ydk_famax = m < v ? v : (m > 512 ? 512 : m);
		int fp = 0;
		(void)PE_parse_boot_argn("ydk_faprev", &fp, sizeof(fp));
		ydk_faprev = fp > 0;
		int fb = 0;
		(void)PE_parse_boot_argn("ydk_fablk", &fb, sizeof(fb));
		ydk_fablk = fb > 0 ? fb : 0;
		ydk_faround = v;
	}
	if (u == NULL) {
		return;
	}
	if (ydk_faround_file > 0 && !(err & 2) && !(err & 0x10) && cls == 0) {
		file_read_around(u, map, addr & ~(uint64_t)PAGE_MASK);
	}
	if (ydk_faround_exec > 0 && (err & 0x10) && cls == 0) {
		file_exec_around(map, addr & ~(uint64_t)PAGE_MASK);
	}
	if (ydk_faround_shr > 0 && !(err & 2) && !(err & 0x10) && cls == 0 && addr >= 0x7FF800000000ull && addr < 0x7FFFFFE00000ull) {
		shared_read_around(map, addr & ~(uint64_t)PAGE_MASK);
	}
	if (ydk_faround == 0) {
		return;
	}
	uint64_t pg = addr & ~(uint64_t)PAGE_MASK;
	if (ydk_fablk >= 2 && !(err & 2) && !(err & 0x10) && cls == 0 && pg < 0x7FF800000000ull && (pg & 0xffffull) != 0xf000ull) {
		/*
		 * ydk_fablk=2: 無名のメモリの PTE の無いページへの読みでも、64KB の塊の残りを読みで先に置く (malloc の large の読みは
		 * Safari 2 回で 1.8 万回、塊あたり 11.8 回。ydk_pftag=Safari)。内側の object のページは読みでも作られ、書ける項目なら書ける形で入る
		 */
		uint64_t bend = 0;
		if (fab_entry(map, pg, &bend)) {
			pmap_t bp = vm_map_pmap(map);
			uint64_t be = (pg | 0xffffull) + 1;
			for (uint64_t va = pg + PAGE_SIZE; va < be && va < bend; va += PAGE_SIZE) {
				pt_entry_t *pte = pmap_pte(bp, va);
				if (pte != NULL && (*pte & INTEL_PTE_VALID)) {
					break;
				}
				if (vm_fault(map, va, VM_PROT_READ, FALSE, VM_KERN_MEMORY_NONE, THREAD_UNINT, NULL, 0) != KERN_SUCCESS) {
					break;
				}
				__atomic_fetch_add(&fb_rpages, 1, __ATOMIC_RELAXED);
			}
			__atomic_fetch_add(&fb_rtrips, 1, __ATOMIC_RELAXED);
		}
	}
	if (!(err & 2) || (err & 0x10) || (cls != 0 && !(ydk_facow > 0 && cls == 2))) {
		u->fa_seq = 0;
		return;
	}
	u->fa_seq = (u->fa_last + PAGE_SIZE == pg) ? u->fa_seq + 1 : 0;
	u->fa_last = pg;
	if (ydk_pfkind_self()) {
		/* 調べ (起動の引数 ydk_pfkind=<名前>): 書きのフォルトの並び方 (replay_ydk.c の ydk_pfkind_seq) */
		pmap_t dp = vm_map_pmap(map);
		pt_entry_t *pp = pg >= PAGE_SIZE ? pmap_pte(dp, pg - PAGE_SIZE) : NULL;
		pt_entry_t *pn = pmap_pte(dp, pg + PAGE_SIZE);
		ydk_pfkind_seq(u->fa_seq, pp != NULL && (*pp & INTEL_PTE_VALID) != 0, pn != NULL && (*pn & INTEL_PTE_VALID) != 0);
	}
	int byprev = 0;
	if (u->fa_seq < 2 && ydk_faprev > 0 && pg >= PAGE_SIZE) {
		pt_entry_t *pp = pmap_pte(vm_map_pmap(map), pg - PAGE_SIZE);
		byprev = pp != NULL && (*pp & INTEL_PTE_VALID) != 0 && (*pp & INTEL_PTE_WRITE) != 0;
	}
	/* ydk_fablk=1: 続きでない無名のメモリへの書き (PTE なし) でも、64KB の塊の残りを先に置く (上の fab_entry) */
	uint64_t bend = 0;
	int blk = 0;
	if (u->fa_seq < 2 && !byprev && u->ct_pre > 0 && cls == 0) {
		/* ct_pre_trap が大きい無名領域の chunk 0 で席を取った場合も 16 枚まとめて 64KB ビューにする */
		bend = ct_slot[u->ct_pre - 1].hi;
		blk = 1;
	} else if (u->fa_seq < 2 && !byprev && ydk_fablk > 0 && cls == 0 && pg < 0x7FF800000000ull && (pg & 0xffffull) != 0xf000ull &&
	    fab_entry(map, pg, &bend)) {
		blk = 1;
	}
	if (u->fa_seq < 2 && !byprev && !blk) {
		return;
	}
	if (blk) {
		pmap_t bp = vm_map_pmap(map);
		uint64_t be = (pg | 0xffffull) + 1;
		if (be > bend) {
			be = bend;
		}
		/* ct_pre_trap が塊の席を取っていれば、残りもその席のページで置き、ct_end で 64KB のビュー 1 つにする */
		int bslot = u->ct_pre > 0 ? u->ct_pre - 1 : -1;
		u->ct_pre = 0;
		uint64_t last = pg;
		for (uint64_t va = pg + PAGE_SIZE; va < be; va += PAGE_SIZE) {
			pt_entry_t *pte = pmap_pte(bp, va);
			if (pte != NULL && (*pte & INTEL_PTE_VALID)) {
				break; /* もう置いてある (その先は触らない) */
			}
			if (vm_fault(map, va, VM_PROT_READ | VM_PROT_WRITE, FALSE, VM_KERN_MEMORY_NONE, THREAD_UNINT, NULL, 0) != KERN_SUCCESS) {
				break;
			}
			last = va;
			__atomic_fetch_add(&fb_pages, 1, __ATOMIC_RELAXED);
		}
		__atomic_fetch_add(&fb_trips, 1, __ATOMIC_RELAXED);
		if (bslot >= 0) {
			ct_end(bslot);
		}
		u->fa_last = last;
		if (last > pg && u->fa_seq < 1) {
			u->fa_seq = 1;
		}
		return;
	}
	if (cls != 0 || !fa_anonymous(pg)) {
		/* ydk_facow=1: ファイルの私的な写し (と、書けないページへの書きが続く無名のメモリ) は別の窓で (cow_write_around) */
		uint64_t eend = 0;
		if (ydk_facow > 0 && pg < 0x7FF800000000ull && fa_cow_private(map, pg, &eend)) {
			int w = ydk_faround;
			for (uint32_t s = 2; s < u->fa_seq && w < ydk_famax; s++) {
				w *= 2;
			}
			cow_write_around(u, map, pg, w > ydk_famax ? ydk_famax : w, eend);
		}
		return;
	}
	pmap_t pmap = vm_map_pmap(map);
	uint64_t last = pg;
	int win = ydk_faround;
	for (uint32_t s = 2; s < u->fa_seq && win < ydk_famax; s++) {
		win *= 2;
	}
	if (win > ydk_famax) {
		win = ydk_famax;
	}
	int slot = -1; /* ydk_contig: 続きのページを持たせている席 */
	if (u->ct_pre > 0) {
		/* トラップの道の前に取った席 (pg から 64KB): 残りの 15 枚もこの窓で置く */
		slot = u->ct_pre - 1;
		u->ct_pre = 0;
		if (win < 15) {
			win = 15;
		}
	}
	if (ydk_contig > 0) {
		if (faramp_mode() > 0 && u->fa_seq >= 2) {
			/*
			 * ydk_faramp=1: 連続書きの窓の終端を 256KB → 1MB → 2MB 境界に揃えて大きく伸ばす。
			 * 4MB 無名領域を 11 ビュー → 5 ビューに集約し、UnmapViewOfFile2 回数とフォルト回数を半減する
			 */
			uint64_t bnd = u->fa_seq == 2 ? 0x40000ull : u->fa_seq == 3 ? 0x100000ull : 0x200000ull;
			uint64_t max_bytes = (uint64_t)ydk_famax * PAGE_SIZE;
			uint64_t aligned_end = (pg + bnd) & ~(bnd - 1);
			if (aligned_end <= pg) {
				aligned_end = pg + 0x10000ull;
			}
			if (aligned_end - pg > max_bytes) {
				aligned_end = pg + max_bytes;
			}
			uint64_t end = ((aligned_end - PAGE_SIZE) | 0xffffull) & ~(uint64_t)PAGE_MASK;
			if (end > pg) {
				win = (int)((end - pg) / PAGE_SIZE);
			}
		} else {
			/*
			 * 窓の終わりを塊 (64KB) の終わりまで伸ばす: 次のトラップのページが塊の頭に来て、トラップの前に席を取れる
			 * (ct_pre_trap)。窓が塊の途中で終わると、次のトラップのページを含む塊が 4KB のビューで残る
			 */
			uint64_t end = ((pg + (uint64_t)win * PAGE_SIZE) | 0xffffull) & ~(uint64_t)PAGE_MASK;
			win = (int)((end - pg) / PAGE_SIZE);
		}
	}
	uint64_t wend = pg + (uint64_t)win * PAGE_SIZE; /* 窓の最後のページ */
	uint64_t fstop = 0;                              /* ydk_contig: 窓の中の最初のファイルの領域の頭 (0 は無い) */
	if (ydk_contig > 0) {
		/*
		 * ページごとに fa_anonymous (task_find_region_details。タスクと地図の錠) を呼ばず、窓の先のファイルの領域を 1 回で
		 * 引く (オプション 0: pg の次から後ろの、ファイルを写した最初の領域)。そこから先は置かない (fa_anonymous と同じ)
		 */
		uintptr_t vp = 0;
		uint32_t vid = 0;
		bool shared = false;
		uint64_t start = 0, len = 0;
		if (ydk_tfrd(4, pg + PAGE_SIZE, 0, &vp, &vid, &shared, &start, &len) && vp != 0 &&
		    start <= wend) {
			fstop = start > pg + PAGE_SIZE ? start : pg + PAGE_SIZE;
		}
	}
	for (int i = 1; i <= win; i++) {
		uint64_t va = pg + (uint64_t)i * PAGE_SIZE;
		/*
		 * ページの表 (この 2MB の PT) がもうある塊だけ: 無いと vm_fault の pmap_expand が表のためにページを取り、持たせた
		 * 並びを使ってずれる。新しい 2MB の最初の塊はふつうに置かれ、その時に表ができる
		 */
		if (ydk_contig > 0 && slot < 0 && (va & 0xffffull) == 0 && va + 0xf000ull <= wend && pmap_pte(pmap, va) != NULL) {
			slot = ct_begin();
			if (slot >= 0) {
				ct_slot[slot].lo = va;
				ct_slot[slot].hi = va + 0x10000ull;
				ct_slot[slot].dpmap = pmap;
			}
		}
		pt_entry_t *pte = pmap_pte(pmap, va);
		if (pte != NULL && (*pte & INTEL_PTE_VALID)) {
			break; /* もう置いてある (その先は触らない) */
		}
		if (ydk_contig > 0 ? (fstop != 0 && va >= fstop) || va >= 0x7FF800000000ull : !fa_anonymous(va)) {
			break;
		}
		if (ydk_win_anon > 0 && ydk_win_anon_overlaps(pmap, va, va + PAGE_SIZE)) {
			break;
		}
		if (vm_fault(map, va, VM_PROT_READ | VM_PROT_WRITE, FALSE, VM_KERN_MEMORY_NONE, THREAD_UNINT, NULL, 0) !=
		    KERN_SUCCESS) {
			break;
		}
		if (slot >= 0 && ydk_contig >= 2) {
			ct_check_zero(va);
		}
		last = va;
		__atomic_fetch_add(&fa_pages, 1, __ATOMIC_RELAXED);
		if (byprev) {
			__atomic_fetch_add(&fp_pages, 1, __ATOMIC_RELAXED);
		}
		if (slot >= 0 && (va & 0xffffull) == 0xf000ull) {
			/*
			 * 塊を置き終えた。ydk_bigrun: 次の塊がまるごと窓に入り (ファイルの領域の手前、ページの表もある)、止めている
			 * 範囲がその手前で切れていれば、席を終えずに 16 枚を取り足し、範囲を伸ばす (同期は ct_end でまとめて)
			 */
			uint64_t nv = va + PAGE_SIZE;
			if (ydk_bigrun > 0 && nv + 0xf000ull <= wend && (fstop == 0 || fstop >= nv + 0x10000ull) &&
			    nv + 0x10000ull <= 0x7FF800000000ull && ct_slot[slot].hi == nv && ct_slot[slot].dpmap == pmap &&
			    nv - ct_slot[slot].lo < 0x200000ull && pmap_pte(pmap, nv) != NULL && ct_refill(slot)) {
				ct_slot[slot].hi = nv + 0x10000ull;
			} else {
				ct_end(slot);
				slot = -1;
			}
		}
	}
	if (slot >= 0) {
		ct_end(slot); /* 途中で抜けた: 使い残しを返す (出口はここだけ) */
	}
	__atomic_fetch_add(&fa_trips, 1, __ATOMIC_RELAXED);
	if (byprev) {
		__atomic_fetch_add(&fp_trips, 1, __ATOMIC_RELAXED);
	}
	if (last > pg) {
		contig_note(pmap, pg, last);
	}
	/* 次のフォルトは置いた先の隣なので、続きとして数える */
	u->fa_last = last;
}

static int
fault_classify(vm_map_t map, uint64_t addr, uint64_t err)
{
	int w = (err & 2) ? 1 : 0;
	int cls = 0;
	pt_entry_t *pte = pmap_pte(vm_map_pmap(map), addr & ~(uint64_t)PAGE_MASK);
	if (pte != NULL && (*pte & INTEL_PTE_VALID)) {
		pt_entry_t v = *pte;
		bool lack = (w && !(v & INTEL_PTE_WRITE)) || ((err & 0x10) && (v & INTEL_PTE_NX));
		cls = lack ? 2 : 1;
	}
	__atomic_fetch_add(&fc_all[cls][w], 1, __ATOMIC_RELAXED);
	if (!w && cls == 0 && addr >= 0x7FF800000000ull && addr < 0x7FFFFFE00000ull) {
		uint32_t n = __atomic_load_n(&fc_nsr, __ATOMIC_ACQUIRE), k = 4;
		for (uint32_t i = 0; i < n; i++) {
			if (addr >= fc_srmaps[i].lo && addr < fc_srmaps[i].hi) {
				k = fc_srmaps[i].kind;
				break;
			}
		}
		__atomic_fetch_add(&fc_sr_read[k], 1, __ATOMIC_RELAXED);
	}
	char name[17] = "";
	proc_selfname(name, sizeof(name));
	uint32_t h = 2166136261u;
	for (int i = 0; name[i]; i++) {
		h = (h ^ (uint8_t)name[i]) * 16777619u;
	}
	for (int j = 0; j < 8; j++) { /* 開いた番地で 8 つまで探す */
		int i = (int)((h + (uint32_t)j) % FC_NAMES);
		if (fc_name[i].name[0] == 0) {
			strlcpy(fc_name[i].name, name, sizeof(fc_name[i].name));
		}
		if (strncmp(fc_name[i].name, name, sizeof(fc_name[i].name)) == 0) {
			__atomic_fetch_add(&fc_name[i].n[cls][w], 1, __ATOMIC_RELAXED);
			break;
		}
	}
	uint64_t now = mach_absolute_time(), last = fc_last_print;
	if (now - last > 30ull * NSEC_PER_SEC &&
	    __atomic_compare_exchange_n(&fc_last_print, &last, now, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
		fault_classify_print();
		ydk_replay_dump();
	}
	return cls;
}

/* ユーザーの番地から n バイト読み、表示できる文字が 4 文字以上続く所だけを「|」で区切って出す */
static void
uexc_ascii(const char *label, uint64_t addr, size_t n)
{
	uint8_t b[160];
	if (n > sizeof(b)) {
		n = sizeof(b);
	}
	if (addr == 0 || (addr & 1) || copyin((user_addr_t)addr, b, n) != 0) {
		return;
	}
	char out[200];
	int o = 0;
	size_t i = 0;
	while (i < n && o < (int)sizeof(out) - 8) {
		size_t j = i;
		while (j < n && b[j] >= 0x20 && b[j] < 0x7f) {
			j++;
		}
		if (j - i >= 4) {
			if (o) {
				out[o++] = '|';
			}
			for (size_t k = i; k < j && o < (int)sizeof(out) - 2; k++) {
				out[o++] = (char)b[k];
			}
		}
		i = j + 1;
	}
	out[o] = 0;
	kprintf("uexc:     %s %#llx: %s\n", label, (unsigned long long)addr, out);
}

/*
 * ydk_uexc=3: C++ の例外の巻き戻しの途中で落ちた時、投げた物を出す。ObjC の例外 (objc_exception_throw は __cxa_throw で
 * 投げる) なら、_Unwind_Exception (ue) の直後が struct objc_exception { id obj; objc_typeinfo { vtable, name, cls } }。
 * NSException の ivar は isa の後に name、reason、userInfo。文字列は中に持つ形と +0x10 の先に持つ形の両方を見る
 * (どのデーモンが何の例外で落ちているかを見るため。install-stage3.md の 7.5)
 */
static void
uexc_objc_exc(uint64_t ue)
{
	uint64_t t[4];
	if (copyin((user_addr_t)(ue + 0x20), t, sizeof(t)) != 0) {
		return;
	}
	kprintf("uexc:   thrown %#llx: obj %#llx typeinfo vtable %#llx name %#llx cls %#llx\n", (unsigned long long)(ue + 0x20),
	    (unsigned long long)t[0], (unsigned long long)t[1], (unsigned long long)t[2], (unsigned long long)t[3]);
	uexc_ascii("type", t[2], 64);
	uint64_t o[4];
	if (t[0] == 0 || (t[0] & 1) || copyin((user_addr_t)t[0], o, sizeof(o)) != 0) {
		return;
	}
	kprintf("uexc:   obj isa %#llx name %#llx reason %#llx userInfo %#llx\n", (unsigned long long)o[0],
	    (unsigned long long)o[1], (unsigned long long)o[2], (unsigned long long)o[3]);
	for (int k = 1; k <= 2; k++) {
		const char *lb = k == 1 ? "name" : "reason";
		uint64_t s[3];
		if (o[k] == 0 || (o[k] & 1)) {
			continue;
		}
		uexc_ascii(lb, o[k], 128);
		if (copyin((user_addr_t)o[k], s, sizeof(s)) == 0) {
			uexc_ascii(lb, s[2], 160);
		}
	}
}

/*
 * ページフォルトが番地の無い所か、権限の足りない所か (SIGSEGV / SIGBUS になりそうなものだけを出すため。目安)。
 * bsd/vm/vm_unix.c の useracc (vm_map_check_protection。地図の錠は自分で取る) を使う。引数の user_addr_ut などは
 * 64 ビットの値 1 つを包んだものなので、呼ぶ約束は uint64_t と同じ
 */
extern int useracc(uint64_t addr, uint64_t len, int prot);

static int
uexc_fault_bad(uint64_t addr, uint64_t err)
{
	/* B_READ (1) は読めるか、B_WRITE (0) は書けるか (sys/buf.h) */
	return !useracc(addr & ~(uint64_t)PAGE_MASK, PAGE_SIZE, (err & T_PF_WRITE) ? 0 : 1);
}

/*
 * 起動の引数 ydk_strace_name=名前: その名前のプロセス (p_comm) だけ出す (全部を出すと遅すぎて落ちる所まで行かない)。
 * 「,」で区切って複数 (仕事を別のデーモンに頼むものを、頼む側と頼まれる側の両方で見るため)
 */
static char ydk_strace_name[96];
static int ydk_strace_name_set = -1;

static int
strace_name_match(const char *name)
{
	const char *p = ydk_strace_name;
	while (*p) {
		const char *e = strchr(p, ',');
		size_t n = e ? (size_t)(e - p) : strlen(p);
		/* 末尾の * は前方一致 (起動の引数は空白で切れるので、"RecoveryOS Agent" は ydk_strace_name=RecoveryOS* で) */
		if (n > 0 && (p[n - 1] == '*' ? strncmp(name, p, n - 1) == 0 : strlen(name) == n && strncmp(name, p, n) == 0)) {
			return 1;
		}
		if (!e) {
			break;
		}
		p = e + 1;
	}
	return 0;
}

/*
 * 起動の引数 ydk_strace_err=1: ydk_strace / ydk_strace_name で選んだプロセスの syscall のうち、誤り (CF) で戻ったものだけを、
 * パス (240 バイトまで) と一緒に出す。全部を出すと重すぎる長い仕事 (インストールの update brain など) の中で、何が
 * 無くて失敗したかを探すため
 */
static int ydk_strace_err = -1;

static int
strace_err_mode(void)
{
	if (ydk_strace_err < 0) {
		int v = 0;
		ydk_strace_err = PE_parse_boot_argn("ydk_strace_err", &v, sizeof(v)) && v > 0 ? v : 0;
	}
	return ydk_strace_err;
}

static int
strace_on(void)
{
	if (ydk_strace < 0) {
		int v = 0;
		ydk_strace = PE_parse_boot_argn("ydk_strace", &v, sizeof(v)) && v > 0 ? v : 0;
	}
	if (ydk_strace_name_set < 0) {
		ydk_strace_name_set = PE_parse_boot_argn("ydk_strace_name", ydk_strace_name, sizeof(ydk_strace_name)) &&
		    ydk_strace_name[0];
	}
	if (ydk_strace_name_set) {
		char name[32] = "";
		proc_selfname(name, sizeof(name));
		if (strace_name_match(name)) {
			return 1;
		}
	}
	return ydk_strace == 1 || (ydk_strace > 1 && strace_pid() >= ydk_strace);
}

/*
 * ユーザーのスレッドの帳簿 (すべてのプロセスの合計)。入れた macOS の設定アシスタントのセッションで 1024 を超えた (g4c。
 * 本物の Mac でもログインの頃には数千のスレッドがある)。引くのはトラップのたびなので、使った所の上端
 * (uthread_hi) までだけ見る。
 * 12-09: 4096 → 16384。iPad のシミュレーターや Xcode を使った後のシステム終了で毎回「too many user threads」の panic
 * (todo の simquit)。panic の鎖は新しいスレッドの初めの戻り (pthread_bootstrap_return) で、終わったスレッドの帳簿は
 * machine_thread_destroy (スレッドの最後の参照が落ちた時) まで外れないので、一斉に死ぬ時は片付けより先に新しいスレッドが
 * 帳簿を取る見込み [仮説]。帳簿の数は 30 秒おきに ydk_ut の行で出す。ut_hint は uint16_t なので 65535 未満にする
 */
#define MAX_UTHREAD 16384
#define UT_HASH_SIZE 32768
static struct ydk_uthread uthread[MAX_UTHREAD];
/* 12-14: uthread[i] は 640B あるため、th だけを詰めた 8B 配列 + 直接マップキャッシュで O(1) 引きにする */
static thread_t ut_th[MAX_UTHREAD];
static struct ydk_uthread *ut_hash[UT_HASH_SIZE];
static int ut_free_hint;
static int uthread_hi; /* uthread[uthread_hi] から先は一度も使っていない。増えるだけ */

static inline uint32_t
ut_hidx(thread_t th)
{
	return (uint32_t)((((uintptr_t)th >> 6) * 0x9E3779B97F4A7C15ull) >> 49) & (UT_HASH_SIZE - 1);
}
static int uthread_peak; /* 使用中の帳簿の数の一番多かった時 (ydk_ut の行で数えた時だけ) */
static uint64_t ut_last_print;

/* 帳簿の数 (錠なしの覗き見。th の先は読まない: 消えた後のスレッドかもしれない) */
static void
ut_count_print(const char *why)
{
	int hi = __atomic_load_n(&uthread_hi, __ATOMIC_ACQUIRE), live = 0, withutid = 0;
	for (int i = 0; i < hi; i++) {
		if (__atomic_load_n(&uthread[i].th, __ATOMIC_RELAXED) != NULL) {
			live++;
			if (__atomic_load_n(&uthread[i].utid, __ATOMIC_RELAXED) > 0) {
				withutid++;
			}
		}
	}
	if (live > uthread_peak) {
		uthread_peak = live;
	}
	kprintf("ydk_ut: %s 帳簿 使用中 %d (ホストのスレッドあり %d)、上端 %d、一番多かった時 %d、上限 %d\n", why, live, withutid, hi,
	    uthread_peak, MAX_UTHREAD);
}

static void
uthread_hi_raise(int n)
{
	int cur = __atomic_load_n(&uthread_hi, __ATOMIC_RELAXED);
	while (cur < n && !__atomic_compare_exchange_n(&uthread_hi, &cur, n, false, __ATOMIC_RELEASE, __ATOMIC_RELAXED)) {
	}
}

/*
 * 最後に引いたもの (syscall の往復では同じスレッドを何度も引く)。CPU ごとに持つ (前は全部の CPU で 1 つで、CPU が 8 個だと
 * ほとんど当たらず、毎回 uthread_hi (スレッド 3,000 本なら 3,000) まで線形に探していた。プロファイルで忙しい時間の 1.5%)。
 * 割り込みを許したまま読んでも、引いた後で th を比べるので、別の CPU の欄を読んでも誤らない
 */
static struct ydk_uthread *ut_last[MAX_CPUS];

static struct ydk_uthread *
ut_get(thread_t th, boolean_t create)
{
	int cpu = cpu_number();
	struct ydk_uthread *last = cpu < MAX_CPUS ? ut_last[cpu] : NULL;
	if (last != NULL && last->th == th) {
		return last;
	}
	uint32_t h = ut_hidx(th);
	struct ydk_uthread *hc = __atomic_load_n(&ut_hash[h], __ATOMIC_RELAXED);
	if (hc != NULL && __atomic_load_n(&hc->th, __ATOMIC_ACQUIRE) == th) {
		if (cpu < MAX_CPUS) {
			ut_last[cpu] = hc;
		}
		return hc;
	}
	struct ydk_uthread *free = NULL;
	int hi = __atomic_load_n(&uthread_hi, __ATOMIC_ACQUIRE);
	int fhint = __atomic_load_n(&ut_free_hint, __ATOMIC_RELAXED);
	if (fhint >= 0 && fhint < MAX_UTHREAD && __atomic_load_n(&ut_th[fhint], __ATOMIC_RELAXED) == NULL) {
		free = &uthread[fhint];
	}
	for (int i = 0; i < MAX_UTHREAD; i++) {
		if (i >= hi && free) {
			break; /* 上端より先は空き。空きを 1 つ見つけたら探し終える */
		}
		thread_t cur = __atomic_load_n(&ut_th[i], __ATOMIC_RELAXED);
		if (cur == th && __atomic_load_n(&uthread[i].th, __ATOMIC_ACQUIRE) == th) {
			__atomic_store_n(&ut_hash[h], &uthread[i], __ATOMIC_RELAXED);
			if (cpu < MAX_CPUS) {
				ut_last[cpu] = &uthread[i];
			}
			return &uthread[i];
		}
		if (!free && cur == NULL) {
			free = &uthread[i];
		}
	}
	if (!create) {
		return NULL;
	}
	for (;;) {
		if (!free) {
			ut_count_print("尽きた:");
			panic("ydk: too many user threads");
		}
		thread_t expected = NULL;
		if (__atomic_compare_exchange_n(&free->th, &expected, th, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
			int idx = (int)(free - uthread);
			__atomic_store_n(&ut_th[idx], th, __ATOMIC_RELEASE);
			__atomic_store_n(&ut_hash[h], free, __ATOMIC_RELAXED);
			if (cpu < MAX_CPUS) {
				ut_last[cpu] = free;
			}
			free->upid = 0;
			free->utid = 0;
			free->pending = 0;
			free->ev.kind = 0;
			free->strace_no = free->strace_stat = 0;
			free->sd_path = free->sd_buf = 0;
			free->sd_have = 0;
			free->rs_from = free->rs_to = 0;
			free->fa_last = 0;
			free->fa_seq = 0;
			free->fr_last = 0;
			free->fr_seq = 0;
			free->pp_bits = 0;
			free->pp_hi = 0;
			free->pp_pmap = PMAP_NULL;
			free->pp_dslot = 0;
			free->fc_n = 0;
			free->fc_runs = 0;
			free->fc_rec = 0;
			free->fk_dslot = 0;
			free->fk_nvas = 0;
			free->fk_pmap = PMAP_NULL;
			free->ap_cur = 0;
			free->ap_n = 0;
			free->ct_pre = 0;
			/* ydk_kslot と ydk_kspin_adapt の覚え (前のスレッドの ydkproc の枠を指したまま使わないように) */
			free->ks_state = NULL;
			free->ks_upid = free->ks_utid = 0;
			free->ks_t_run = free->ks_gap = 0;
			free->ks_probe = 0;
			/* upid と utid を書く (呼び手が返った後で書く) より前に上端を上げる: ut_find が見落とさない */
			uthread_hi_raise((int)(free - uthread) + 1);
			uint64_t now = mach_absolute_time(), lastp = __atomic_load_n(&ut_last_print, __ATOMIC_RELAXED);
			if (now - lastp > 30ull * NSEC_PER_SEC &&
			    __atomic_compare_exchange_n(&ut_last_print, &lastp, now, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
				ut_count_print("30 秒おき:");
			}
			return free;
		}
		free = NULL;
		for (int i = 0; i < MAX_UTHREAD; i++) {
			if (uthread[i].th == NULL) {
				free = &uthread[i];
				break;
			}
		}
	}
}

/*
 * (upid, utid) → uthread[] の番号 + 1 の控え (トラップを届けるたびに引くので、線形に探すのを省く)。控えは当たりの見込み
 * だけで、引いた後で th、upid、utid を比べる (古ければ線形に探して書き直す)。upid はホストの MAX_UPROC (1024) 未満、
 * utid は枠 (YDK_USLOTS = 256) 未満
 */
#define UT_HINT_N (1024 * 256)
static uint16_t ut_hint[UT_HINT_N];

static struct ydk_uthread *
ut_find(int32_t upid, int32_t utid)
{
	uint32_t key = (((uint32_t)upid << 8) | ((uint32_t)utid & 0xff)) % UT_HINT_N;
	uint32_t h = __atomic_load_n(&ut_hint[key], __ATOMIC_RELAXED);
	if (h != 0) {
		struct ydk_uthread *c = &uthread[h - 1];
		if (c->th && c->upid == upid && c->utid == utid) {
			return c;
		}
	}
	int hi = __atomic_load_n(&uthread_hi, __ATOMIC_ACQUIRE);
	for (int i = 0; i < hi; i++) {
		if (uthread[i].th && uthread[i].upid == upid && uthread[i].utid == utid) {
			__atomic_store_n(&ut_hint[key], (uint16_t)(i + 1), __ATOMIC_RELAXED);
			return &uthread[i];
		}
	}
	return NULL;
}

/*
 * 帳簿のホストのスレッドを捨てる。utid を先に 0 にしてから uthread_exit を呼ぶ: ホストは uthread_exit の中で枠を
 * 返し (使い回し)、ほかの CPU の新しいスレッドがすぐ同じ枠を取りうる。その最初のトラップを upoll で受け取った時に、
 * ut_find がまだ utid の残ったこの古い帳簿に一致すると、トラップは誰も待たない帳簿に入って消え、新しいスレッドは
 * 二度と動かない (internal/design/stalls.md の A)
 */
static void
ut_drop_host(struct ydk_uthread *u)
{
	int32_t upid = u->upid, utid = u->utid;
	if (u->pp_dslot > 0) {
		replay_sync_end_slot(u->pp_dslot - 1);
		u->pp_dslot = 0;
		u->pp_bits = 0;
		u->pp_pmap = PMAP_NULL;
	}
	if (u->fk_dslot > 0) {
		replay_sync_end_slot(u->fk_dslot - 1);
		u->fk_dslot = 0;
		u->fk_nvas = 0;
		u->fk_pmap = PMAP_NULL;
	}
	fs_leave(u);
	__atomic_store_n(&u->utid, 0, __ATOMIC_SEQ_CST);
	if (upid && utid) {
		tl_note('D', (uint64_t)upid, (uint64_t)utid); /* 調べの時系列: ホストのスレッドを捨てる前と後 */
		ydk_host->uthread_exit(upid, utid);
		tl_note('d', (uint64_t)upid, (uint64_t)utid);
	}
}

/*
 * レジスタを後で取る (host.h の YDK_UEV_LAZY、パッチ 0023、internal/design/perf-3.md の 10)。デバッガーの口のページフォルトを
 * ホストが rip だけで渡した時、PCB (x86_saved_state64) には rip だけを書き、ほかのレジスタは前のままにして、XNU が
 * 使っていない欄 isf._pad に印を付ける。XNU の USER_STATE() (パッチ 0023) は印を見ると ydk_user_state_fill を呼ぶので、
 * PCB を読み書きする所 (シグナル、例外の知らせ、thread_get_state / set_state、backtrace など。ほかのスレッドからも) は、
 * その前にホストから本物のレジスタを取って埋める。誰も触らずに戻る時は ydk_thread_exception_return が印を外し、
 * ホストに「そのまま続ける」(YDK_UREGS_ASIS) と頼む (GetThreadContext も SetThreadContext も無し)。
 * 印: YDK_PCB_LAZY (まだ取っていない)、YDK_PCB_FILLING (取っている途中。ほかは 0 になるまで待つ)。arch 層の速い道は
 * USER_STATE() を通さずに th->machine.iss を読む (raw_ss)
 */
#define YDK_PCB_LAZY 0x594c5a31u
#define YDK_PCB_FILLING 0x594c5a32u
static uint64_t lazy_faults, lazy_fills, lazy_asis, lazy_fill_fail;
static uint64_t ast_remote_wakes; /* パッチ 0026 の口で起こした回数 */
/* 取りに来た所 (呼んだ所の戻り番地) の上位。どこが印に触るかを見る */
#define LAZY_CALLERS 16
static struct {
	uint64_t pc, n;
} lazy_caller[LAZY_CALLERS];

static x86_saved_state64_t *
raw_ss(thread_t th)
{
	return saved_state64(th->machine.iss);
}

void ydk_user_state_fill(thread_t th);
void
ydk_user_state_fill(thread_t th)
{
	x86_saved_state64_t *ss = raw_ss(th);
	for (;;) {
		uint32_t v = __atomic_load_n(&ss->isf._pad, __ATOMIC_ACQUIRE);
		if (v == YDK_PCB_LAZY) {
			if (__atomic_compare_exchange_n(&ss->isf._pad, &v, YDK_PCB_FILLING, false, __ATOMIC_ACQ_REL,
			    __ATOMIC_ACQUIRE)) {
				break;
			}
			continue;
		}
		if (v == YDK_PCB_FILLING) {
			__builtin_ia32_pause();
			continue;
		}
		return;
	}
	uint64_t pc = (uint64_t)__builtin_return_address(0);
	for (int i = 0; i < LAZY_CALLERS; i++) {
		if (lazy_caller[i].pc == pc || lazy_caller[i].pc == 0) {
			lazy_caller[i].pc = pc;
			lazy_caller[i].n++;
			break;
		}
	}
	struct ydk_uthread *u = ut_get(th, FALSE);
	struct ydk_uregs r;
	if (u != NULL && u->upid > 0 && u->utid > 0 && ydk_host->ugetregs(u->upid, u->utid, &r) == 0) {
		/* rip は PCB のまま (止めた所。取る前に変えた者はいない: 変えるにも USER_STATE() を通る) */
		ss->rax = r.gpr[0];
		ss->rcx = r.gpr[1];
		ss->rdx = r.gpr[2];
		ss->rbx = r.gpr[3];
		ss->isf.rsp = r.gpr[4];
		ss->rbp = r.gpr[5];
		ss->rsi = r.gpr[6];
		ss->rdi = r.gpr[7];
		ss->r8 = r.gpr[8];
		ss->r9 = r.gpr[9];
		ss->r10 = r.gpr[10];
		ss->r11 = r.gpr[11];
		ss->r12 = r.gpr[12];
		ss->r13 = r.gpr[13];
		ss->r14 = r.gpr[14];
		ss->r15 = r.gpr[15];
		ss->isf.rflags = r.rflags;
		__atomic_fetch_add(&lazy_fills, 1, __ATOMIC_RELAXED);
	} else {
		__atomic_fetch_add(&lazy_fill_fail, 1, __ATOMIC_RELAXED);
		kprintf("ydk: lazy user registers: cannot fetch (thread %p upid %d utid %d)\n", th, u ? u->upid : -1,
		    u ? u->utid : -1);
	}
	__atomic_store_n(&ss->isf._pad, 0, __ATOMIC_RELEASE);
}

static void
lazy_print(void)
{
	if (lazy_faults == 0) {
		return;
	}
	kprintf("ydk_lazy: レジスタを後で取ったフォルト %llu、取りに来た %llu (取れない %llu)、そのまま続けた %llu、"
	    "AST_APC で起こした %llu\n",
	    (unsigned long long)lazy_faults, (unsigned long long)lazy_fills, (unsigned long long)lazy_fill_fail,
	    (unsigned long long)lazy_asis, (unsigned long long)ast_remote_wakes);
	for (int i = 0; i < LAZY_CALLERS && lazy_caller[i].pc; i++) {
		char sym[160] = "?";
		if (!ydk_host->addr2sym(ydk_host_addr(lazy_caller[i].pc), sym, sizeof(sym))) {
			snprintf(sym, sizeof(sym), "%#llx", (unsigned long long)lazy_caller[i].pc);
		}
		kprintf("ydk_lazy:   %llu 回 %s\n", (unsigned long long)lazy_caller[i].n, sym);
	}
}

/*
 * VEH の口 (ホストの trap_debug が 0): Windows は例外の記録 (CONTEXT、XSTATE、配る関数と VEH の枠) をゲストの rsp の
 * 下に積む。そこが置かれていないか書けないと、ydkproc はその場で消される (例外を受け取れない)。戻る前に rsp の下
 * YDK_VEH_CUSHION を書ける形で置いておく。ゲストは戻った後で rsp を下げうる (___chkstk_darwin でページを 1 枚ずつ
 * 確かめてから大きく下げる) ので、rsp より下のスタックのフォルトの番地の下も同じだけ置く (stack_hint)。
 * デバッガーの口では Windows はゲストのスタックに何も積まないので、見ない
 */
#define YDK_VEH_CUSHION_DEFAULT 65536
static uint64_t ydk_veh_cushion; /* 起動の引数 ydk_veh_cushion=KB で変えられる (調べるため) */
#define YDK_VEH_CUSHION veh_cushion()

static uint64_t
veh_cushion(void)
{
	if (ydk_veh_cushion == 0) {
		/*
		 * hybrid (trap_debug == 2) も VEH の口と同じ 64 KB (12-15)。984237b で pthread_create のために 16 KB に縮めたが、
		 * macOS 全体の起動でスタックを 29 KB 下げた主スレッドの例外を Windows が積めず、ydkproc が 0xc0000005 で消えて全体が
		 * 止まった (decisions-2026-12-15.md の「hybrid の VEH の余白」)。16 KB は起動の引数 ydk_veh_cushion=16 で
		 */
		uint32_t kb = YDK_VEH_CUSHION_DEFAULT / 1024;
		(void)PE_parse_boot_argn("ydk_veh_cushion", &kb, sizeof(kb));
		ydk_veh_cushion = (uint64_t)(kb ? kb : 4) * 1024;
	}
	return ydk_veh_cushion;
}
static boolean_t
page_writable(vm_map_t map, uint64_t va)
{
	pmap_t pm = vm_map_pmap(map);
	pt_entry_t *pte = pmap_pte(pm, va);
	if (pte != NULL && (*pte & INTEL_PTE_VALID) && (*pte & INTEL_PTE_WRITE)) {
		return TRUE;
	}
	if (ydk_win_anon > 0 && ydk_win_anon_overlaps(pm, va, va + PAGE_SIZE)) {
		return TRUE;
	}
	return FALSE;
}

/*
 * rsp より上 (戻る先の枠) も見る: XNU の PTE はあるが書けないページ (fork の後の COW)。戻った後で関数から戻って上の
 * ページに入り、そこで call などで書くと、そのフォルトの例外の記録は rsp の下 = 書けないページに積むことになり、Windows は
 * ydkproc を消す。g9g の VEH の口の止まり (fsck が子を待つ wait4 から戻った後、730 回目の例外の次) がこれだった
 * (perf-3.md の 10。デバッガーの口の g9u で、その次の例外が rsp のページ (ホストで読むだけ) への書きだったのを見た)。
 * 上の端は PTE の無い所 (スタックの上の端) で止める。読むだけの本物の領域なら vm_fault が断るだけ
 */
#define YDK_VEH_ABOVE (64 * 1024)

static boolean_t
pte_cow(vm_map_t map, uint64_t va, boolean_t *end)
{
	pt_entry_t *pte = pmap_pte(vm_map_pmap(map), va);
	if (pte == NULL || !(*pte & INTEL_PTE_VALID)) {
		*end = TRUE;
		return FALSE;
	}
	return !(*pte & INTEL_PTE_WRITE);
}

static boolean_t
stack_ready(vm_map_t map, uint64_t rsp)
{
	if (rsp < 0x20000 || rsp >= YDK_USER_MAX) {
		return TRUE;
	}
	for (uint64_t va = trunc_page(rsp - YDK_VEH_CUSHION); va <= trunc_page(rsp); va += PAGE_SIZE) {
		if (!page_writable(map, va)) {
			return FALSE;
		}
	}
	boolean_t end = FALSE;
	for (uint64_t va = trunc_page(rsp) + PAGE_SIZE; !end && va < rsp + YDK_VEH_ABOVE && va < YDK_USER_MAX; va += PAGE_SIZE) {
		if (pte_cow(map, va, &end)) {
			return FALSE;
		}
	}
	return TRUE;
}

static void
prefault_stack(vm_map_t map, uint64_t rsp)
{
	if (rsp < 0x20000 || rsp >= YDK_USER_MAX) {
		return;
	}
	for (uint64_t va = trunc_page(rsp - YDK_VEH_CUSHION); va <= trunc_page(rsp); va += PAGE_SIZE) {
		if (page_writable(map, va)) {
			continue;
		}
		(void)vm_fault(map, va, VM_PROT_READ | VM_PROT_WRITE, FALSE, VM_KERN_MEMORY_NONE, THREAD_UNINT, NULL, 0);
	}
	boolean_t end = FALSE;
	for (uint64_t va = trunc_page(rsp) + PAGE_SIZE; !end && va < rsp + YDK_VEH_ABOVE && va < YDK_USER_MAX; va += PAGE_SIZE) {
		if (pte_cow(map, va, &end)) {
			(void)vm_fault(map, va, VM_PROT_READ | VM_PROT_WRITE, FALSE, VM_KERN_MEMORY_NONE, THREAD_UNINT, NULL, 0);
		}
	}
	/* ydk_lazy_sync=1/2 + VEH/Hybrid: XNU の PTE は書けるが ydkproc へ未同期のスタックページを確実に同期する */
	if (ydk_lazy_sync > 0) {
		pmap_t pm = vm_map_pmap(map);
		int sl = upmap_slot_of(pm);
		if (sl >= 0 && upmap[sl].lazy_synced && upmap[sl].upid > 0 && !upmap[sl].dying) {
			uint64_t slo = trunc_page(rsp - YDK_VEH_CUSHION);
			uint64_t shi = trunc_page(rsp) + PAGE_SIZE;
			if (slo < YDK_USER_HOST_MIN) {
				slo = YDK_USER_HOST_MIN;
			}
			ydk_pmap_sync_lock(pm);
			(void)user_sync_range(pm, upmap[sl].upid, slo, shi, 1);
			ydk_pmap_sync_unlock(pm);
		}
	}
}

static void ydk_user_continue(void *param, wait_result_t wr) __attribute__((noreturn));
static int32_t mailbox_seen;
/*
 * utake で受け取った後、まだ upoll を呼んでいない。ホストの idle_wait は「最後の upoll の時の数」と比べて眠るので、
 * そのままでは数が違って見え、すぐ戻り続ける (CPU 役のスレッドが空回りする)。眠る前に一度 upoll させる
 * (ydk_user_before_halt)
 */
static bool took_since_poll, force_poll;
int ydk_user_pending(void);
extern void ydk_timer_check(void);
extern uint64_t ydk_timer_deadline[MAX_CPUS];

/*
 * ユーザーのスレッドを走らせた直後、CPU を手放す前に、トラップ (多くはそのスレッドの次の syscall) を少しの間、空回りで
 * 待つ (起動の引数 ydk_kspin=µs。既定 YDK_KSPIN_US、0 で切る)。届けば ydk_timer_check が受け取って起こすので、
 * 続く thread_block は待たずに同じスレッドの continuation を呼ぶ (sched_prim.c の thread_invoke の「same thread but
 * with continuation」)。アイドルのスレッドへの切り替えと、ホストの idle_wait を飛ばす。ほかに走れるスレッドがあれば
 * 待たない。空回りの間は mailbox の kernel_spinning を立てる (ydkproc はイベントを鳴らさない。ushared.h の
 * YDK_SPIN_US と同じ取り決め: 立てる → 数を見る → 下ろす → 数を見直す)
 */
#define YDK_KSPIN_US 50
static uint64_t ydk_kspin_ticks = UINT64_MAX; /* rdtsc の数。UINT64_MAX はまだ決めていない */
static uint64_t ydk_tsc_per_us;

/*
 * 空回り (ydk_user_spin_take) の数え: CPU ごとに、回って届いた (hit)、回って時間切れ (miss)、長いと見て回らなかった (skip、
 * ydk_kspin_adapt=1 の時だけ)、回った時間 (rdtsc)。CPU 0 が 60 秒ごとに合わせて出す (ydk: kspin の行)
 */
static struct {
	uint64_t hit, miss, skip, ticks;
	char pad[32];
} ks_stat[MAX_CPUS] __attribute__((aligned(64)));
static uint64_t ks_last_report;

static void
ks_stat_report(void)
{
	if (cpu_number() != 0) {
		return;
	}
	uint64_t now = mach_absolute_time();
	if (ks_last_report == 0) {
		ks_last_report = now;
		return;
	}
	if (now - ks_last_report < 60ull * NSEC_PER_SEC) {
		return;
	}
	ks_last_report = now;
	uint64_t h = 0, m = 0, s = 0, t = 0;
	for (int i = 0; i < MAX_CPUS; i++) {
		h += ks_stat[i].hit;
		m += ks_stat[i].miss;
		s += ks_stat[i].skip;
		t += ks_stat[i].ticks;
	}
	kprintf("ydk: kspin: 届いた %llu、時間切れ %llu、回らなかった %llu、回った時間 %llu ms (起動から)\n", h, m, s,
	    ydk_tsc_per_us ? t / ydk_tsc_per_us / 1000 : 0);
}

static int ydk_user_spin_take_wait(struct ydk_uthread *u, volatile int32_t *mb, bool smp, uint64_t limit);

/*
 * 起動の引数 ydk_unoreport=1 (12-14、todo の simcpu): ユーザーのコードを走らせている間の待ち (urun の後の assert_wait) を
 * THREAD_WAIT_NOREPORT_USER にする。知らせる待ちのままだと、workqueue のスレッドはユーザーで走っている間ずっと sched_call で
 * 「止まった」と数えられ (workq_sched_callback の SCHED_CALL_BLOCK で thactive が減る)、constrained の頼みの上限 (vCPU の数。
 * workq_constrained_allowance) が効かずに 1 プロセス 64 本まで足される。本物の Mac ではユーザーで走るスレッドは「動いている」
 * ので、その形にそろえる。syscall の中で本当に眠る待ちは今までどおり知らせる
 */
static wait_interrupt_t
ydk_user_wait_flags(wait_interrupt_t w)
{
	static int ydk_unoreport = -1;
	if (ydk_unoreport < 0) {
		int v = 0;
		(void)PE_parse_boot_argn("ydk_unoreport", &v, sizeof(v));
		ydk_unoreport = v;
	}
	return ydk_unoreport > 0 ? (w | THREAD_WAIT_NOREPORT_USER) : w;
}

static inline uint64_t
ydk_rdtsc(void)
{
	uint32_t lo, hi;
	__asm__ volatile ("rdtsc" : "=a"(lo), "=d"(hi));
	return ((uint64_t)hi << 32) | lo;
}

/*
 * 起動の引数 ydk_ktime=N: カーネルの中の syscall の往復の内訳を rdtsc で測り、N 回ごとに出す (調べるため)。
 * 0 continuation の入口 → syscall の処理に入る、1 syscall の処理 (unix_syscall64 など)、2 戻る準備 (AST、スタック、
 * assert_wait)、3 urun、4 空回り (ユーザーで走る時間と ydkproc の往復を含む)、5 受け取り (ydk_timer_check)、
 * 6 thread_block から continuation まで
 */
#define KT_N 7
static uint32_t ydk_ktime = UINT32_MAX;
static uint64_t kt_sum[KT_N], kt_n, kt_last;
static uint64_t kt_mark;


static void
kt_step(int i)
{
	if (ydk_ktime == UINT32_MAX) {
		uint32_t v = 0;
		(void)PE_parse_boot_argn("ydk_ktime", &v, sizeof(v));
		ydk_ktime = v;
	}
	if (ydk_ktime == 0) {
		return;
	}
	uint64_t t = ydk_rdtsc();
	if (i >= 0 && kt_mark) {
		kt_sum[i] += t - kt_mark;
	}
	kt_mark = t;
	if (i == 6 && ++kt_n % ydk_ktime == 0) {
		kprintf("ydk ktime (%llu, rdtsc/回): 入口 %llu、syscall %llu、戻る準備 %llu、urun %llu、空回り %llu、受け取り %llu、"
		    "block→continuation %llu\n", (unsigned long long)kt_n, kt_sum[0] / ydk_ktime, kt_sum[1] / ydk_ktime,
		    kt_sum[2] / ydk_ktime, kt_sum[3] / ydk_ktime, kt_sum[4] / ydk_ktime, kt_sum[5] / ydk_ktime,
		    kt_sum[6] / ydk_ktime);
		for (int k = 0; k < KT_N; k++) {
			kt_sum[k] = 0;
		}
	}
}

/*
 * 空回りでそのスレッド (u) のトラップを受け取れたら 1 (u->ev に入れる)。CPU は手放さない。割り込みを許さずに呼ぶ
 * (ほかに受け取る所が無いので、assert_wait は受け取れなかった時だけでよい)
 */
static int
ydk_user_spin_take(struct ydk_uthread *u)
{
	if (ydk_kspin_ticks == UINT64_MAX) {
		uint32_t us = YDK_KSPIN_US;
		(void)PE_parse_boot_argn("ydk_kspin", &us, sizeof(us));
		/* rdtsc の速さ: 1 ms の mach_absolute_time (ナノ秒) で測る */
		uint64_t t0 = mach_absolute_time(), c0 = ydk_rdtsc(), t1;
		do {
			t1 = mach_absolute_time();
		} while (t1 - t0 < 1000000);
		ydk_tsc_per_us = (ydk_rdtsc() - c0) * 1000 / (t1 - t0);
		ydk_kspin_ticks = ydk_tsc_per_us * us;
	}
	volatile int32_t *mb = ydk_host->umailbox;
	/*
	 * CPU が複数のとき: mailbox_seen は全部の CPU で 1 つなので、そのまま書き換えない。空回りは入った時の数 (base) と
	 * 比べ、数が変われば自分の枠だけを utake で取ってみる (ほかのスレッドのトラップなら取れず、ydk_timer_check が
	 * upoll で配る)。取れたら下で mailbox_seen を cmpxchg で進める (進められなければ、次に割り込みを許した所で upoll
	 * が一度走ってそろう)
	 */
	bool smp = ydk_host->ncpus > 1;
	if (ydk_kspin_ticks == 0 || mb == NULL || (!smp && *mb != mailbox_seen)) {
		return 0;
	}
	processor_t pr = current_processor();
	if (!SCHED(processor_queue_empty)(pr) || rt_runq_count(pr->processor_set) != 0 ||
	    current_cpu_datap()->cpu_pending_ast != 0) {
		return 0;
	}
	/* 次のタイマーの時刻までしか待たない */
	uint64_t limit = ydk_kspin_ticks, dl = ydk_timer_deadline[cpu_number()];
	if (dl != 0) {
		uint64_t now = mach_absolute_time();
		if (now >= dl) {
			return 0;
		}
		if ((dl - now) / 1000 * ydk_tsc_per_us < limit) {
			limit = (dl - now) / 1000 * ydk_tsc_per_us;
		}
	}
	/*
	 * 起動の引数 ydk_kspin_adapt=1 (12-13、todo の simcpu): 空回りを、そのスレッドが早く戻ってきそうな時だけにする。空回りは
	 * 「urun したスレッドはすぐ次の syscall を出す」と決めつけて vCPU を最大 ydk_kspin µs 持ち続ける。詰まったループ (busybox の
	 * cpuload) では当たるが、iOS シミュレーターの起動では vCPU 12 個で働いた時間の 38% がこの空回りだった (6 個では 5.5%。CPU の
	 * 待ち行列が空の時だけ回るので、vCPU が多いほど回る。YDK_PROFILE=mark の 223411 と 223806)。urun から次のトラップまでの
	 * 間隔をスレッドごとにならして覚え (ks_gap。ydk_user_continue で取る)、上限の半分より長ければ回らずに CPU を手放す
	 * (16 回に 1 回は回って覚え直す)。短ければ、その 2 倍 + 2 µs だけ回る
	 */
	static int ydk_kspin_adapt = -1;
	if (ydk_kspin_adapt < 0) {
		int v = 0;
		(void)PE_parse_boot_argn("ydk_kspin_adapt", &v, sizeof(v));
		ydk_kspin_adapt = v;
	}
	int kc = cpu_number();
	if (ydk_kspin_adapt > 0) {
		u->ks_t_run = ydk_rdtsc();
		uint64_t g = u->ks_gap;
		if (g > limit / 2 && (++u->ks_probe & 15) != 0) {
			ks_stat[kc].skip++;
			ks_stat_report();
			return 0;
		}
		if (g != 0 && g <= limit / 2) {
			limit = 2 * g + 2 * ydk_tsc_per_us;
		}
	}
	uint64_t ks0 = ydk_rdtsc();
	int ks_r = ydk_user_spin_take_wait(u, mb, smp, limit);
	ks_stat[kc].ticks += ydk_rdtsc() - ks0;
	if (ks_r) {
		ks_stat[kc].hit++;
	} else {
		ks_stat[kc].miss++;
	}
	ks_stat_report();
	return ks_r;
}

/* ydk_user_spin_take の空回りそのもの (limit は rdtsc の数) */
static int
ydk_user_spin_take_wait(struct ydk_uthread *u, volatile int32_t *mb, bool smp, uint64_t limit)
{
	/*
	 * 起動の引数 ydk_kslot=1 (12-13、todo の simcpu): 全部の CPU と ydkproc に共通の mailbox の数 (1 本のキャッシュライン) では
	 * なく、走らせたスレッドの枠の state だけを見る。共通の数を見ると、ほかのプロセスの syscall のたびに全部の CPU の読みが
	 * 外れ、書く側 (ydkproc の lock の付いた足し算) と取り合って、プロセスを 8 つ並べると 1 回の往復が 0.5 → 5 µs になった
	 * (vCPU を 12 にしても全体の速さは 1 個の時の 1.7 倍)。見張っている間は枠の kernel_watching を 1 にし、ydkproc は共通の
	 * mailbox に触らない。下ろした後に state を読み直す (ydkproc は state を書いてから kernel_watching を読む)
	 */
	static int ydk_kslot = -1;
	if (ydk_kslot < 0) {
		int v = 0;
		(void)PE_parse_boot_argn("ydk_kslot", &v, sizeof(v));
		ydk_kslot = v;
	}
	if (ydk_kslot > 0 && ydk_host->uslot != NULL) {
		if (u->ks_state == NULL || u->ks_upid != u->upid || u->ks_utid != u->utid) {
			u->ks_state = ydk_host->uslot(u->upid, u->utid);
			u->ks_upid = u->upid;
			u->ks_utid = u->utid;
		}
		volatile int32_t *st = u->ks_state;
		if (st != NULL) {
			volatile int32_t *watch = (volatile int32_t *)((volatile char *)st + 20); /* ushared.h の kernel_watching */
			const int32_t us_pending = 2;                                             /* ushared.h の US_PENDING */
			__atomic_exchange_n(watch, 1, __ATOMIC_SEQ_CST);
			uint64_t k0 = ydk_rdtsc();
			while (__atomic_load_n(st, __ATOMIC_RELAXED) != us_pending && ydk_rdtsc() - k0 < limit) {
				__builtin_ia32_pause();
			}
			__atomic_exchange_n(watch, 0, __ATOMIC_SEQ_CST);
			kt_step(4);
			/* 時間切れ: ここで下ろした後の読み直しで PENDING なら受け取る (ydkproc が見張りを見て共通の数を増やさなかった分) */
			if (__atomic_load_n(st, __ATOMIC_SEQ_CST) != us_pending || !ydk_host->utake(u->upid, u->utid, &u->ev)) {
				return 0;
			}
			u->pending = 1;
			kt_step(5);
			return 1;
		}
	}
	/* 空回りしている CPU の数 (ホストの idle_wait の空回りと同じく足して引く。0 か 1 を書くと数が崩れる) */
	__atomic_fetch_add(mb + 1, 1, __ATOMIC_SEQ_CST);
	__atomic_fetch_add(mb + 2, 1, __ATOMIC_SEQ_CST); /* ushared.h の kernel_taking */
	int32_t base = smp ? *mb : mailbox_seen;
	uint64_t c0 = ydk_rdtsc();
	while (*mb == base && ydk_rdtsc() - c0 < limit) {
		__builtin_ia32_pause();
	}
	__atomic_fetch_sub(mb + 2, 1, __ATOMIC_SEQ_CST);
	__atomic_fetch_sub(mb + 1, 1, __ATOMIC_SEQ_CST);
	kt_step(4);
	int32_t c = *mb;
	if (c == base || !ydk_host->utake(u->upid, u->utid, &u->ev)) {
		return 0; /* 時間切れか、ほかのスレッドのトラップ (ydk_timer_check が配る) */
	}
	/*
	 * 届いたのが 1 つだけなら、それがこのスレッドのもの (ydkproc は state を変えてから数を増やすので、ほかのスレッドの
	 * ものだった時は、このスレッドの分の数がこの後で増えて ydk_user_pending が気づく)
	 */
	if (!smp) {
		if (c == mailbox_seen + 1) {
			mailbox_seen = c;
		}
	} else if (c == base + 1) {
		/*
		 * CPU が複数: 空回りの初めに mailbox_seen が base のまま (ほかの CPU が upoll していない) なら、cmpxchg で
		 * 1 つ進める (ほかの CPU が間に upoll していれば失敗し、そのまま)。ほかのスレッドの分だった時の扱いは上と同じ
		 */
		int32_t e = base;
		(void)__atomic_compare_exchange_n(&mailbox_seen, &e, c, false, __ATOMIC_SEQ_CST, __ATOMIC_RELAXED);
	}
	if (!smp) {
		took_since_poll = true; /* CPU が複数なら、ホストの utake が比べる数を進める */
	}
	u->pending = 1;
	kt_step(5);
	return 1;
}

/*
 * syscall の速い経路 (src/ydkd-xnu/hostfs.c の sys_tramp) のやり直し。hostfs は「mov %rcx,%r10; syscall」などを
 * jmp rel32 (サイトの終わりで終わる) にし、トランポリン「元の命令; lea サイトの終わり(%rip),%rcx;
 * jmp *%gs:0x1660」へ飛ばす。カーネルに見える rip は本物と同じ「syscall の次」なので、syscall のやり直し
 * (pal_syscall_restart の rip -= 2。シグナルの枠に入って sigreturn で戻ることもある) の rip は jmp の 3 バイト目に
 * なる。そこが「e9 rel32」の 3 バイト目で、行き先がその場所を指すトランポリンなら、lea の番地 (元の命令の後ろ。
 * syscall だけを実行し直す) を返す。違えば 0
 */
static uint64_t
sys_restart_target(uint64_t rip)
{
	uint8_t b[5], t[20];
	if (rip < 3 || copyin(rip - 3, b, sizeof(b)) != 0 || b[0] != 0xe9) {
		return 0;
	}
	int32_t rel;
	memcpy(&rel, b + 1, 4);
	uint64_t tr = rip + 2 + (uint64_t)(int64_t)rel;
	if (copyin(tr, t, 18) != 0) {
		return 0;
	}
	int l;
	if (t[0] == 0x49 && t[1] == 0x89 && t[2] == 0xca) {
		l = 3;
	} else if (t[0] == 0xb8 && copyin(tr + 18, t + 18, 2) == 0) {
		l = 5;
	} else {
		return 0;
	}
	static const uint8_t jgs[8] = {0x65, 0xff, 0x24, 0x25, 0x60, 0x16, 0x00, 0x00};
	int32_t r2;
	memcpy(&r2, t + l + 3, 4);
	if (t[l] != 0x48 || t[l + 1] != 0x8d || t[l + 2] != 0x0d || tr + l + 7 + (uint64_t)(int64_t)r2 != rip + 2 ||
	    memcmp(t + l + 7, jgs, sizeof(jgs)) != 0) {
		return 0;
	}
	return tr + l;
}

/*
 * 起動の引数 ydk_scstat=1: syscall の番号ごとの回数と時間 (入ってからユーザーへ戻るまで。眠った時間を含む)。pid 1 が
 * exit する時に、時間の多い順に出す (ubench の run-guest.ps1 は最後に pid 1 を exit 3 で終わらせる)。
 * 表の番号: UNIX 0〜599、Mach の trap 600 + 番号、machdep 900 + 番号、fcntl (92、406) は cmd ごとに 1024 + cmd
 */
#define SC_N (1024 + 128)
static int ydk_scstat = -1;
static struct {
	uint64_t n, ns, max, quick; /* quick: 入ってから戻るまで 20 µs 未満 (眠らなかった見込み) */
} sc_tab[SC_N];

/*
 * ydk_scstat: ulock_wait (515)、ulock_wake (516)、ulock_wait2 (544) を operation (rdi。opcode と ULF_* の印) ごとに数える
 * (12-14、todo の simcpu。ydkproc の中で済ませられる形がどれだけあるかを見るため)。印 key: 上 4 ビットが種類 (1 = 515、
 * 2 = 516、3 = 544)、ビット 27 が待ちの時間切れあり (r10 が 0 でない)、残りが operation。0 は空き
 */
#define UL_N 64
static struct {
	uint32_t key;
	uint64_t n, ns, quick;
} ul_tab[UL_N];

/*
 * ydk_scstat=3 (12-15、todo の simcpu): いくつかの syscall を引数ごとにも数える (iPad の diagnosticd が何に反応して回っているかを見るため)。
 * 鍵: 上 10 ビットが syscall の番号、下 22 ビットが引数から作った値。read / write (3、4、396、397): fd。proc_info (336): callnum << 16 | pid。
 * madvise (75): behavior。workq_kernreturn (368): options。kevent_id (375): 戻りの数 (誤りは 0xfff) << 8 | nchanges
 */
#define SA_N 256
static struct {
	uint32_t key;
	uint64_t n;
} sa_tab[SA_N];

static void
sa_count(uint32_t key)
{
	uint32_t h = (key * 2654435761u) >> 24;
	for (uint32_t k = 0; k < SA_N; k++) {
		uint32_t i = (h + k) & (SA_N - 1), e = 0;
		uint32_t cur = __atomic_load_n(&sa_tab[i].key, __ATOMIC_ACQUIRE);
		if (cur == key || (cur == 0 && (__atomic_compare_exchange_n(&sa_tab[i].key, &e, key, false, __ATOMIC_ACQ_REL,
		    __ATOMIC_ACQUIRE) || e == key))) {
			__atomic_fetch_add(&sa_tab[i].n, 1, __ATOMIC_RELAXED);
			return;
		}
	}
}

static uint32_t
sa_key(uint32_t no, x86_saved_state64_t *ss)
{
	uint32_t v;
	switch (no) {
	case 3: case 4: case 396: case 397:
		v = (uint32_t)ss->rdi & 0xffff;
		break;
	case 336:
		v = ((uint32_t)ss->rdi & 0x3f) << 16 | ((uint32_t)ss->rsi & 0xffff);
		break;
	case 75:
		v = (uint32_t)ss->rdx & 0xff;
		break;
	case 368:
		v = (uint32_t)ss->rdi & 0xffff;
		break;
	case 375:
		v = (uint32_t)ss->rdx & 0xff; /* 戻る時に戻りの数を足す */
		break;
	default:
		return 0;
	}
	return no << 22 | v;
}

static uint32_t
ul_slot(uint32_t no, x86_saved_state64_t *ss)
{
	uint32_t key = (no == 515 ? 1u : no == 516 ? 2u : 3u) << 28 | ((uint32_t)ss->rdi & 0x07ffffffu);
	if (no != 516 && ss->r10 != 0) {
		key |= 1u << 27;
	}
	uint32_t h = (key ^ (key >> 16) ^ (key >> 28)) & (UL_N - 1);
	for (uint32_t k = 0; k < UL_N; k++) {
		uint32_t i = (h + k) & (UL_N - 1), e = 0;
		uint32_t cur = __atomic_load_n(&ul_tab[i].key, __ATOMIC_ACQUIRE);
		if (cur == key) {
			return i + 1;
		}
		if (cur == 0 && (__atomic_compare_exchange_n(&ul_tab[i].key, &e, key, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE) ||
		    e == key)) {
			return i + 1;
		}
	}
	return 0; /* 表が一杯 */
}

static void
sc_enter(struct ydk_uthread *u, x86_saved_state64_t *ss, uint32_t cls)
{
	if (ydk_scstat < 0) {
		int v = 0;
		(void)PE_parse_boot_argn("ydk_scstat", &v, sizeof(v));
		ydk_scstat = v;
	}
	if (!ydk_scstat || u == NULL) {
		return;
	}
	/* ydk_scstat=2: 主スレッド (ホストの枠 1。namedelta.py の main と同じ) だけ */
	if (ydk_scstat == 2 && u->utid != 1) {
		return;
	}
	/* 起動の引数 ydk_scstat_name=<名前>: その名前の process の syscall だけ数える (12-09。Safari の 2 回目の起動の syscall の種類) */
	static char sc_name[32];
	static int sc_name_set = -1;
	if (sc_name_set < 0) {
		sc_name_set = PE_parse_boot_argn("ydk_scstat_name", sc_name, sizeof(sc_name)) && sc_name[0];
	}
	if (sc_name_set > 0) {
		char nm[32] = "";
		proc_selfname(nm, sizeof(nm));
		if (strncmp(nm, sc_name, sizeof(sc_name)) != 0) {
			return;
		}
	}
	uint32_t no = (uint32_t)ss->rax & 0xffffff, idx;
	if (cls == SYSCALL_CLASS_UNIX && (no == 92 || no == 406)) {
		idx = 1024 + (ss->rsi < 127 ? (uint32_t)ss->rsi : 127);
	} else if (cls == SYSCALL_CLASS_UNIX) {
		idx = no < 600 ? no : SC_N - 1;
	} else if (cls == SYSCALL_CLASS_MACH) {
		idx = no < 300 ? 600 + no : SC_N - 1;
	} else {
		idx = no < 100 ? 900 + no : SC_N - 1;
	}
	u->sc_idx = idx + 1;
	u->sc_ul = cls == SYSCALL_CLASS_UNIX && (no == 515 || no == 516 || no == 544) ? ul_slot(no, ss) : 0;
	u->sc_akey = ydk_scstat == 3 && cls == SYSCALL_CLASS_UNIX ? sa_key(no, ss) : 0;
	u->sc_t0 = mach_absolute_time();
}

static void
sc_leave(struct ydk_uthread *u)
{
	if (u == NULL || u->sc_idx == 0) {
		return;
	}
	uint64_t ns = 0;
	absolutetime_to_nanoseconds(mach_absolute_time() - u->sc_t0, &ns);
	uint32_t i = u->sc_idx - 1;
	u->sc_idx = 0;
	__atomic_fetch_add(&sc_tab[i].n, 1, __ATOMIC_RELAXED);
	__atomic_fetch_add(&sc_tab[i].ns, ns, __ATOMIC_RELAXED);
	if (ns < 20000) {
		__atomic_fetch_add(&sc_tab[i].quick, 1, __ATOMIC_RELAXED);
	}
	if (ns > sc_tab[i].max) {
		sc_tab[i].max = ns;
	}
	if (u->sc_ul != 0) {
		uint32_t k = u->sc_ul - 1;
		u->sc_ul = 0;
		__atomic_fetch_add(&ul_tab[k].n, 1, __ATOMIC_RELAXED);
		__atomic_fetch_add(&ul_tab[k].ns, ns, __ATOMIC_RELAXED);
		if (ns < 20000) {
			__atomic_fetch_add(&ul_tab[k].quick, 1, __ATOMIC_RELAXED);
		}
	}
	if (u->sc_akey != 0) {
		uint32_t key = u->sc_akey;
		u->sc_akey = 0;
		if (key >> 22 == 375) {
			/* kevent_id: 戻りの数 (rax。誤りは CF が立つ) を足す。ユーザーのメモリには触らない */
			x86_saved_state64_t *rs = raw_ss(current_thread());
			uint64_t r = rs->rax;
			uint32_t rv = (rs->isf.rflags & EFL_CF) ? 0xfff : (r > 0xffe ? 0xffe : (uint32_t)r);
			key |= rv << 8;
		}
		sa_count(key);
	}
}

/*
 * 起動の引数 ydk_simdev=1 (12-15、todo の simcpu。既定 0 = 何もしない): iOS シミュレーターの dyld_sim は、macOS 側の
 * /usr/lib/system/libsystem_{kernel,platform,pthread}.dylib を、キャッシュに記録した inode と更新時刻だけでなく device も
 * dyld_sim のもの ($DYLD_ROOT_PATH/usr/lib/dyld_sim の st_dev) と比べ、runtime の volume と食い違うので「キャッシュの上書き」と
 * 見る (dylib-from-disk-to-override-cache)。すると全部のライブラリが JustInTimeLoader になり、キャッシュのパッチも当てる
 * (xpcproxy_sim 1 回 約 640 ms のほとんど。decisions-2026-12-15)。このモードでは、dyld_sim を stat したスレッドが続けてこの 3 つを
 * stat した時だけ、結果の st_dev (stat / stat64 とも先頭の 4 バイト) を dyld_sim の st_dev に書き換えて返す。中身はキャッシュの
 * 記録と inode と更新時刻が合う同じファイル
 */
static int ydk_simdev = -1;
static uint64_t sd_sim_n, sd_rw_n, sd_fail_n;

static void
sd_enter(struct ydk_uthread *u, x86_saved_state64_t *ss, uint32_t cls)
{
	if (ydk_simdev < 0) {
		int v = 0;
		(void)PE_parse_boot_argn("ydk_simdev", &v, sizeof(v));
		ydk_simdev = v;
	}
	if (ydk_simdev <= 0 || u == NULL || cls != SYSCALL_CLASS_UNIX) {
		return;
	}
	uint32_t no = (uint32_t)ss->rax & 0xffffff;
	if (no == 188 || no == 338) { /* stat、stat64 (path, buf) */
		u->sd_path = ss->rdi;
		u->sd_buf = ss->rsi;
	} else if (no == 469 || no == 470) { /* fstatat、fstatat64 (fd, path, buf, flag) */
		u->sd_path = ss->rsi;
		u->sd_buf = ss->rdx;
	}
}

static void
sd_leave(struct ydk_uthread *u, x86_saved_state64_t *ss)
{
	if (u == NULL || u->sd_path == 0) {
		return;
	}
	uint64_t path = u->sd_path, buf = u->sd_buf;
	u->sd_path = u->sd_buf = 0;
	if (ss->isf.rflags & EFL_CF) {
		return;
	}
	char p[192];
	size_t n = 0;
	if (copyinstr(path, p, sizeof(p), &n) != 0 || n < 2) {
		return;
	}
	size_t len = n - 1;
	static const char sim[] = "/usr/lib/dyld_sim";
	if (len > sizeof(sim) - 1 && strcmp(p + len - (sizeof(sim) - 1), sim) == 0) {
		int32_t dev;
		if (copyin(buf, &dev, sizeof(dev)) == 0) {
			u->sd_dev = dev;
			u->sd_have = 1;
			__atomic_fetch_add(&sd_sim_n, 1, __ATOMIC_RELAXED);
		}
		return;
	}
	if (!u->sd_have || strncmp(p, "/usr/lib/system/libsystem_", 26) != 0 ||
	    (strcmp(p + 26, "kernel.dylib") != 0 && strcmp(p + 26, "platform.dylib") != 0 && strcmp(p + 26, "pthread.dylib") != 0)) {
		return;
	}
	if (copyout(&u->sd_dev, buf, sizeof(u->sd_dev)) == 0) {
		__atomic_fetch_add(&sd_rw_n, 1, __ATOMIC_RELAXED);
	} else {
		__atomic_fetch_add(&sd_fail_n, 1, __ATOMIC_RELAXED);
	}
}

static void
sc_dump(void)
{
	if (ydk_scstat <= 0) {
		return;
	}
	uint64_t tot = 0, totn = 0;
	for (int i = 0; i < SC_N; i++) {
		tot += sc_tab[i].ns;
		totn += sc_tab[i].n;
	}
	kprintf("ydk_scstat: syscall %llu 回、合わせて %llu ms (番号 回数 合計ms 平均µs 最大µs 20µs未満の回数。U=UNIX、M=Mach の trap、D=machdep、F=fcntl の cmd)\n",
	    (unsigned long long)totn, (unsigned long long)(tot / 1000000));
	static uint8_t done[SC_N];
	for (int k = 0; k < 40; k++) {
		int best = -1;
		for (int i = 0; i < SC_N; i++) {
			if (!done[i] && sc_tab[i].n && (best < 0 || sc_tab[i].ns > sc_tab[best].ns)) {
				best = i;
			}
		}
		if (best < 0) {
			break;
		}
		done[best] = 1;
		char kind = best < 600 ? 'U' : best < 900 ? 'M' : best < 1024 ? 'D' : 'F';
		int no = best < 600 ? best : best < 900 ? best - 600 : best < 1024 ? best - 900 : best - 1024;
		kprintf("ydk_scstat:   %c%-4d %8llu %8llu.%01llu %8llu.%01llu %8llu %8llu\n", kind, no, (unsigned long long)sc_tab[best].n,
		    (unsigned long long)(sc_tab[best].ns / 1000000), (unsigned long long)(sc_tab[best].ns / 100000 % 10),
		    (unsigned long long)(sc_tab[best].ns / sc_tab[best].n / 1000),
		    (unsigned long long)(sc_tab[best].ns / sc_tab[best].n / 100 % 10), (unsigned long long)(sc_tab[best].max / 1000),
		    (unsigned long long)sc_tab[best].quick);
	}
	kprintf("ydk_scstat: ulock (種類 operation 回数 合計ms 20µs未満の回数。operation の下 8 ビットが opcode: 1 COMPARE_AND_WAIT、2 UNFAIR_LOCK、"
	    "3 CAW_SHARED、5 CAW64。+T は時間切れあり)\n");
	for (int i = 0; i < UL_N; i++) {
		uint32_t key = ul_tab[i].key;
		if (key == 0 || ul_tab[i].n == 0) {
			continue;
		}
		uint32_t w = key >> 28;
		kprintf("ydk_scstat:   ul %s %#010x%s %8llu %8llu %8llu\n", w == 1 ? "U515" : w == 2 ? "U516" : "U544", key & 0x07ffffffu,
		    (key & (1u << 27)) ? " +T" : "   ", (unsigned long long)ul_tab[i].n, (unsigned long long)(ul_tab[i].ns / 1000000),
		    (unsigned long long)ul_tab[i].quick);
	}
	if (ydk_scstat == 3) {
		kprintf("ydk_scstat: 引数ごと (番号 値 回数。fd / callnum<<16|pid / behavior / options / kevent_id は 戻りの数<<8|nchanges)\n");
		static uint8_t sdone[SA_N];
		for (int k = 0; k < 60; k++) {
			int best = -1;
			for (int i = 0; i < SA_N; i++) {
				if (!sdone[i] && sa_tab[i].n && (best < 0 || sa_tab[i].n > sa_tab[best].n)) {
					best = i;
				}
			}
			if (best < 0) {
				break;
			}
			sdone[best] = 1;
			kprintf("ydk_scstat:   sa U%-4u %#8x %8llu\n", sa_tab[best].key >> 22, sa_tab[best].key & 0x3fffff,
			    (unsigned long long)sa_tab[best].n);
		}
	}
}

/*
 * 電源を切る / 再起動の直前 (machine_routines.c の ydk_halt_restart。panic の時は呼ばない): ふつうのシステム終了では launchd は
 * exit しないので、pid 1 の exit で出す表 (ydk_scstat) と帳簿の数をここで出す (12-09)
 */
void ydk_user_halt_report(void);
void
ydk_user_halt_report(void)
{
	sc_dump();
	if (ydk_simdev > 0) {
		kprintf("ydk_simdev: dyld_sim の stat %llu 回、3 つの st_dev を書き換えた %llu 回、書けなかった %llu 回\n",
		    (unsigned long long)sd_sim_n, (unsigned long long)sd_rw_n, (unsigned long long)sd_fail_n);
	}
	if (tl_name[0]) {
		tl_dump();
	}
	ut_count_print("電源を切る前:");
}

void ydk_thread_exception_return(void) __attribute__((noreturn));
void
ydk_thread_exception_return(void)
{
	kt_step(1);
	thread_t th = current_thread();
	x86_saved_state64_t *ss = raw_ss(th); /* USER_STATE() を通さない (後で取る印は下で見る) */
	struct ydk_uthread *u = ut_get(th, TRUE);
	fs_leave(u); /* user_trap が戻らずにここへ来た時 (例外を配った時など) */
	sc_leave(u);
	sd_leave(u, ss); /* ydk_simdev */
	if (u->ct_pre > 0 || __atomic_load_n(&ydk_page_grab_active, __ATOMIC_RELAXED) != 0) {
		/* トラップの道が戻らずにここへ来た時: 取ったままの続きのページの席を終える (同期を流してから戻る) */
		u->ct_pre = 0;
		ct_release_thread(th, "ユーザーに戻る前");
	}
	{
		extern void ydk_pmap_protect_clear(void);
		ydk_pmap_protect_clear();
	}
	prot_prefault(u, th, ss);
	if (u->strace_no && u->strace_err) {
		if (ss->isf.rflags & EFL_CF) {
			char buf[248] = "";
			size_t n = 0;
			if (u->strace_path && copyinstr(u->strace_path, buf, 240, &n) != 0) {
				buf[0] = 0;
			}
			char nm[128] = "";
			if (u->strace_name && copyinstr(u->strace_name, nm, sizeof(nm), &n) != 0) {
				nm[0] = 0;
			}
			kprintf("strace: %d %#llx = errno %llu \"%s\" mib %d.%d.%d.%d%s%s\n", strace_pid(), (unsigned long long)u->strace_no,
			    (unsigned long long)ss->rax, buf, u->strace_mib[0], u->strace_mib[1], u->strace_mib[2], u->strace_mib[3],
			    nm[0] ? " xattr " : "", nm);
		}
		u->strace_no = 0;
		u->strace_err = 0;
		u->strace_path = 0;
		u->strace_name = 0;
		u->strace_stat = 0;
	}
	if (u->strace_no) {
		kprintf("strace: %d %#llx = %#llx %#llx%s\n", strace_pid(), (unsigned long long)u->strace_no,
		    (unsigned long long)ss->rax, (unsigned long long)ss->rdx, (ss->isf.rflags & EFL_CF) ? " (CF)" : "");
		u->strace_no = 0;
		if (u->strace_stat && !(ss->isf.rflags & EFL_CF)) {
			uint8_t st[144];
			if (copyin(u->strace_stat, st, sizeof st) == 0) {
				kprintf("strace: %d   stat mode %#o size %llu\n", strace_pid(), *(uint16_t *)(st + 4),
				    (unsigned long long)*(uint64_t *)(st + 96));
			}
		}
		u->strace_stat = 0;
	}

	/*
	 * return_from_trap と同じく、AST が無くなるまで処理する (ast_taken_user は割り込みを許し、戻らないこともある)。
	 * 最初のプロセスでは、ここで bsdinit_task が init を exec して map が替わるので、ydkproc はその後で作る。
	 * スタックの下を置くと (vm_fault) また AST が来うるので、置いたらもう一度見る
	 */
	int urun_tries = 0;
urun_retry:;
	boolean_t stack_tried = FALSE, stack_synced = FALSE;
	int32_t upid = 0;
	for (;;) {
		(void)ml_set_interrupts_enabled(FALSE);
		while (current_cpu_datap()->cpu_pending_ast) {
			ast_taken_user();
			(void)ml_set_interrupts_enabled(FALSE);
		}
		if (upmap_is_veh(vm_map_pmap(th->map)) && ss->isf._pad != YDK_PCB_LAZY) {
			/*
			 * VEH の口: rsp の下と、rsp の下のスタックのフォルトの番地の下を置く (置けない所、例えばスタックの終わりの
			 * ガードもあるので、1 回の戻りで 1 度だけ試す)
			 */
			uint64_t hint = (u->ev.kind == YDK_UEV_FAULT && u->ev.addr < ss->isf.rsp &&
			    ss->isf.rsp - u->ev.addr < (8ull << 20)) ? u->ev.addr : 0;
			if (!stack_tried && (!stack_ready(th->map, ss->isf.rsp) || (hint && !stack_ready(th->map, hint)))) {
				stack_tried = TRUE;
				(void)ml_set_interrupts_enabled(TRUE);
				prefault_stack(th->map, ss->isf.rsp);
				if (hint) {
					prefault_stack(th->map, hint);
				}
				continue;
			}
			/* ydk_lazy_sync=1/2 + VEH/Hybrid: XNU に PTE があるだけで ydkproc に未同期な新規スレッドのスタックを確実に同期 */
			if (!stack_synced && ydk_lazy_sync > 0 && ss->isf.rsp >= YDK_VEH_CUSHION + YDK_USER_HOST_MIN && ss->isf.rsp < YDK_USER_MAX) {
				uint64_t base_va = (hint && hint >= YDK_VEH_CUSHION + YDK_USER_HOST_MIN) ? hint : ss->isf.rsp;
				uint64_t slo = trunc_page(base_va - YDK_VEH_CUSHION);
				uint64_t shi = trunc_page(ss->isf.rsp) + PAGE_SIZE;
				if (slo < u->veh_stack_lo || shi > u->veh_stack_hi) {
					pmap_t spm = vm_map_pmap(th->map);
					int ssl = upmap_slot_of(spm);
					if (ssl >= 0 && upmap[ssl].lazy_synced && upmap[ssl].upid > 0 && !upmap[ssl].dying) {
						stack_synced = TRUE;
						(void)ml_set_interrupts_enabled(TRUE);
						ydk_pmap_sync_lock(spm);
						(void)user_sync_range(spm, upmap[ssl].upid, slo, shi, 1);
						ydk_pmap_sync_unlock(spm);
						u->veh_stack_lo = slo;
						u->veh_stack_hi = shi;
						continue;
					}
				}
			}
		}
		upid = upid_of(vm_map_pmap(th->map));
		if (upid <= 0) {
			/* ydkproc を作り、Windows の範囲をゲストの地図で先に取る (vm_map_enter は割り込みを許して呼ぶ) */
			(void)ml_set_interrupts_enabled(TRUE);
			pmap_t pm = vm_map_pmap(th->map);
			int32_t new_upid = upid_get(pm);
			if (new_upid > 0) {
				if (ydk_lazy_sync > 0) {
					/* fork/exec の初回戻り: rip と rsp 周辺の既存 PTE だけ先に写して最初の fault を省く (VEH/Hybrid ではクッション幅も同期) */
					uint64_t rip_pg = ss->isf.rip & ~(uint64_t)PAGE_MASK;
					bool use_veh = upmap_is_veh(pm);
					uint64_t rsp_lo = (use_veh && ss->isf.rsp >= YDK_VEH_CUSHION) ?
					    trunc_page(ss->isf.rsp - YDK_VEH_CUSHION) :
					    (ss->isf.rsp >= PAGE_SIZE ? trunc_page(ss->isf.rsp - PAGE_SIZE) : 0);
					uint64_t rsp_hi = use_veh ?
					    (trunc_page(ss->isf.rsp) + YDK_VEH_ABOVE) :
					    (trunc_page(ss->isf.rsp) + PAGE_SIZE);
					if (rsp_lo < YDK_USER_HOST_MIN) {
						rsp_lo = YDK_USER_HOST_MIN;
					}
					if (rsp_hi > YDK_USER_MAX) {
						rsp_hi = YDK_USER_MAX;
					}
					ydk_pmap_sync_lock(pm);
					uint64_t n = 0;
					if (rip_pg >= YDK_USER_HOST_MIN && rip_pg < YDK_USER_MAX) {
						pt_entry_t *pte = pmap_pte(pm, rip_pg);
						if (pte != NULL && (*pte & INTEL_PTE_VALID)) {
							n += user_sync_range(pm, new_upid, rip_pg, rip_pg + PAGE_SIZE, 1);
						}
					}
					if (rsp_hi > rsp_lo) {
						n += user_sync_range(pm, new_upid, rsp_lo, rsp_hi, 1);
					}
					ydk_pmap_sync_unlock(pm);
					if (n) {
						__atomic_fetch_add(&lazy_sync_pre2, n, __ATOMIC_RELAXED);
					}
				}
				tl_note('X', 0, 0);
				if (ydk_execstack < 0) {
					int es = 0;
					(void)PE_parse_boot_argn("ydk_execstack", &es, sizeof(es));
					ydk_execstack = (es > 0) ? (es > 16 ? 16 : es) : 0;
				}
				if (ydk_execstack > 0 && ydk_proc_did_exec(get_bsdtask_info(current_task()))) {
					uint64_t top = trunc_page(ss->isf.rsp);
					uint64_t npg = (uint64_t)ydk_execstack;
					uint64_t lo = top >= npg * PAGE_SIZE ? top - npg * PAGE_SIZE : 0;
					if (lo >= YDK_USER_HOST_MIN && top <= 0x7FF800000000ull && top > lo &&
					    vm_map_check_protection(th->map, lo, top, VM_PROT_READ | VM_PROT_WRITE,
					        VM_SANITIZE_CALLER_USERACC)) {
						int dslot = ydk_replay_sync_begin(pm);
						int cslot = -1;
						if (subview_mode() > 0 && ydk_contig > 0 && npg >= 2 && npg <= 15 && pmap_pte(pm, lo) != NULL) {
							cslot = ct_begin_small((int)npg);
						}
						uint64_t done[16];
						uint32_t ndone = 0;
						for (uint64_t va = lo; va < top; va += PAGE_SIZE) {
							pt_entry_t *pte = pmap_pte(pm, va);
							if (pte != NULL && (*pte & INTEL_PTE_VALID) && (*pte & INTEL_PTE_WRITE)) {
								continue;
							}
							if (vm_fault(th->map, va, VM_PROT_READ | VM_PROT_WRITE, FALSE, VM_KERN_MEMORY_NONE,
							        THREAD_UNINT, NULL, 0) == KERN_SUCCESS && ndone < 16) {
								done[ndone++] = va;
							}
						}
						if (cslot >= 0) {
							ct_end(cslot);
						}
						ydk_replay_sync_flush_ex(dslot, pm, done, ndone, 0);
					}
				}
				/* exec の後の初めての走りなら、前の同じプログラムのファイルのページを先に解く (replay_ydk.c。ydk_srreplay_file=1) */
				ydk_replay_exec(current_task());
				keepro_done(vm_map_pmap(th->map), upid_of(vm_map_pmap(th->map)));
				tl_note('x', 0, 0);
			}
			continue;
		}
		if (u->ev.kind == YDK_UEV_SYSCALL && ss->isf.rip != u->ev.regs.rip && ss->isf.rip != u->rs_from) {
			/*
			 * syscall の後で rip が変わった (やり直し、sigreturn、シグナル、exec など): 速い経路の syscall のやり直し
			 * なら向け直す (sys_restart_target。copyin は割り込みを許して)。ふつうの syscall の戻りは調べない
			 */
			(void)ml_set_interrupts_enabled(TRUE);
			u->rs_from = ss->isf.rip;
			u->rs_to = sys_restart_target(ss->isf.rip);
			continue;
		}
		break;
	}

	/* タスクの pmap の ydkproc (exec の後は新しい pmap なので、前のホストのスレッドは捨てる) */
	if (upid <= 0) {
		upid = upid_get(vm_map_pmap(th->map));
		keepro_done(vm_map_pmap(th->map), upid);
	}
	if (u->upid != upid) {
		ut_drop_host(u);
		u->upid = upid;
	}

	/*
	 * レジスタを後で取ったフォルト (lazy_*) で、誰も PCB に触らなかった (印が残っている) なら、取らずにそのまま続ける
	 * (止めた所のレジスタのまま。rip も同じ)。ほかの CPU が取っている途中なら、終わるのを待ってから全部で続ける
	 */
	int asis = 0;
	if (__atomic_load_n(&ss->isf._pad, __ATOMIC_ACQUIRE) != 0) {
		uint32_t v = YDK_PCB_LAZY;
		if (ss->isf.rip == u->lazy_rip && u->utid > 0 &&
		    __atomic_compare_exchange_n(&ss->isf._pad, &v, 0, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
			asis = 1;
			__atomic_fetch_add(&lazy_asis, 1, __ATOMIC_RELAXED);
		} else {
			ydk_user_state_fill(th);
		}
	}

	struct ydk_uregs r;
	r.gpr[0] = ss->rax;
	r.gpr[1] = ss->rcx;
	r.gpr[2] = ss->rdx;
	r.gpr[3] = ss->rbx;
	r.gpr[4] = ss->isf.rsp;
	r.gpr[5] = ss->rbp;
	r.gpr[6] = ss->rsi;
	r.gpr[7] = ss->rdi;
	r.gpr[8] = ss->r8;
	r.gpr[9] = ss->r9;
	r.gpr[10] = ss->r10;
	r.gpr[11] = ss->r11;
	r.gpr[12] = ss->r12;
	r.gpr[13] = ss->r13;
	r.gpr[14] = ss->r14;
	r.gpr[15] = ss->r15;
	r.rip = ss->isf.rip;
	if (u->rs_to && ss->isf.rip == u->rs_from && u->ev.kind == YDK_UEV_SYSCALL) {
		r.rip = u->rs_to; /* 速い経路の syscall のやり直し: トランポリンの lea へ (PCB の rip は本物の形のまま) */
	}
	r.rflags = ss->isf.rflags | (asis ? YDK_UREGS_ASIS : 0);
	r.gsbase = THREAD_TO_PCB(th)->cthread_self;

	/* 待ちに入ってから走らせる (トラップは割り込みを許すまで受け取らないので、起こし損ねない) */
	/*
	 * 走らせてから待ちに入る。割り込みを許すまでトラップは受け取らない (ydk_user_poll は割り込みとして動く) ので、
	 * 起こし損ねない。すぐ次のトラップが来れば (ydk_user_spin_take)、待たずに同じスレッドで続ける
	 * (call_continuation はスタックを初めに戻すので、深くならない)
	 */
	kt_step(2);
	tl_note('R', r.rip, 0);
	if (ydk_host->urun(u->upid, &u->utid, &r) != 0) {
		/*
		 * 走らせられない (多くは ydkproc のスレッドの枠 255 個が尽きた。g10m のシステム終了の途中で opendirectoryd)。
		 * 前は panic で OS ごと止まった。ほかのスレッドが終われば枠は空くので、10 ms ずつ 5 秒まで待ち直す。それでも
		 * 駄目なら、このスレッドだけを終わらせる (AST で thread_terminate_self に入る)
		 */
		(void)ml_set_interrupts_enabled(TRUE);
		if (asis) {
			/* 取らずに続ける印は使い切った: 待ち直す前に本物のレジスタを PCB に取る (次の urun は全部で書く) */
			ss->isf._pad = YDK_PCB_LAZY;
			ydk_user_state_fill(th);
		}
		if (++urun_tries <= 500) {
			if (urun_tries == 1) {
				kprintf("ydk: cannot run user thread (upid %d utid %d rip %#llx); waiting for a free host slot\n",
				    u->upid, u->utid, r.rip);
			}
			delay_for_interval(10, NSEC_PER_MSEC);
			goto urun_retry;
		}
		kprintf("ydk: cannot run user thread (upid %d rip %#llx) for 5 s; terminating the thread\n", u->upid, r.rip);
		urun_tries = 0;
		(void)thread_terminate(th);
		goto urun_retry;
	}
	if (urun_tries > 0) {
		kprintf("ydk: user thread (upid %d utid %d) ran after %d retries\n", u->upid, u->utid, urun_tries);
	}
	kt_step(3);
	if (ydk_user_spin_take(u)) {
		/*
		 * syscall なら割り込みを許さずに入る (ydk_syscall がすぐ許す。許すたびに ydk_timer_check が走るので 1 回に
		 * する)。フォルトなどは thread_block の後と同じく許して入る
		 */
		call_continuation(ydk_user_continue, NULL, THREAD_AWAKENED, u->ev.kind != YDK_UEV_SYSCALL);
	}
	assert_wait((event_t)u, ydk_user_wait_flags(THREAD_ABORTSAFE));
	/*
	 * CPU が複数なら、urun から assert_wait までの間に、ほかの CPU の ydk_user_poll がこのスレッドのトラップを受け取り、
	 * pending を立てて thread_wakeup したかもしれない (まだ待っていないので、その起こしは無駄になる)。待ちに入った後で
	 * pending を見て、もう届いていれば待ちを取り消す (thread_block は待たずに continuation を呼ぶ)
	 */
	if (__atomic_load_n(&u->pending, __ATOMIC_ACQUIRE)) {
		clear_wait(current_thread(), THREAD_AWAKENED);
	} else if (thread_ast_peek(th, AST_APC)) {
		/*
		 * 空回りの間に suspend / terminate の AST が置かれた (パッチ 0026 の口は、待っていないので起こせなかった):
		 * 待たずに ydk_user_continue へ行き、ホストのスレッドを止めて AST を受ける。スレッドの AST を CPU の pending に
		 * 移す (切り替えを通らないので。移さないと ast_taken_user が受けず、止めて走らせるのを繰り返す。割り込みは切ってある)
		 */
		ast_propagate(th);
		clear_wait(current_thread(), THREAD_AWAKENED);
	}
	ydk_timer_check(); /* 空回りの間に届いたトラップ (と時刻の来たタイマー) を配る */
	thread_block(ydk_user_continue);
	/* NOTREACHED */
	panic("ydk: thread_block returned");
}

void ydk_thread_bootstrap_return(void) __attribute__((noreturn));
void
ydk_thread_bootstrap_return(void)
{
	ydk_thread_exception_return();
}

/*
 * --- 無名メモリの Windows ネイティブ委譲 (ydk_win_anon=1、host ops 版 38) ---
 *
 * 純粋な MAP_PRIVATE | MAP_ANON 領域を ydkproc の VirtualAllocEx(MEM_RESERVE|MEM_COMMIT) に委譲し、
 * 以降のページフォルトを XNU/ydkd へ飛ばさず Windows カーネル内で完結させる。
 * VME_OBJECT(e) == VM_OBJECT_NULL のままでは XNU の vm_map_delete が pmap_remove_options を呼ばないため、
 * 128KB 以上の初回フォルト時は端の 1 ページだけをアンカーとして XNU vm_fault で生成し、残りの 64KB 整列範囲を委譲する。
 */
#define YDK_WANON_CHUNK (4ULL << 20) /* 1 チャンク最大 4MB (巨大予約でのコミット浪費を防ぐ) */

/* 呼び出し元が ydk_pmap_sync_lock(pm) を保持していること。0: 非重なり、1: 完全包含のみ、2: 部分重なりあり */
static int
wanon_tab_classify(int sl, uint64_t lo, uint64_t hi)
{
	struct ydk_wa_tab *wt = upmap[sl].wa;
	if (wt == NULL || wt->n == 0) {
		return 0;
	}
	int hit = 0;
	for (uint32_t i = 0; i < wt->n; i++) {
		if (wt->c[i].hi <= lo || wt->c[i].lo >= hi) {
			continue;
		}
		if (wt->c[i].lo < lo || wt->c[i].hi > hi) {
			return 2;
		}
		hit = 1;
	}
	return hit;
}

static void
wanon_tab_add(int sl, uint64_t lo, uint64_t hi)
{
	struct ydk_wa_tab *wt = upmap[sl].wa;
	if (wt == NULL || wt->n >= YDK_WANON_MAX_CHUNKS) {
		return;
	}
	wt->c[wt->n].lo = lo;
	wt->c[wt->n].hi = hi;
	wt->n++;
	__atomic_store_n(&upmap[sl].has_wanon, 1, __ATOMIC_RELEASE);
}

static void
wanon_tab_drop(int sl, uint64_t lo, uint64_t hi)
{
	struct ydk_wa_tab *wt = upmap[sl].wa;
	if (wt == NULL || wt->n == 0) {
		return;
	}
	int all = (lo == 0 && hi == 0);
	for (uint32_t i = 0; i < wt->n; ) {
		if (all || (wt->c[i].hi > lo && wt->c[i].lo < hi)) {
			wt->c[i] = wt->c[--wt->n];
		} else {
			i++;
		}
	}
	if (wt->n == 0) {
		__atomic_store_n(&upmap[sl].has_wanon, 0, __ATOMIC_RELEASE);
	}
}

/*
 * 印の [lo, hi) (64KB の境に広げる) を外し、残りを左右に割る (12-12。ホストは 64KB の塊ごとに返すので、チャンクごと外すと
 * ホストに残った塊を arch 層が見失う)。表が一杯で右を足せない時は、右もホストで退避して外す。pmap の同期の錠を持って呼ぶ
 */
static void
wanon_tab_cut(int sl, uint64_t lo, uint64_t hi)
{
	struct ydk_wa_tab *wt = upmap[sl].wa;
	if (wt == NULL || wt->n == 0) {
		return;
	}
	uint64_t rlo = lo & ~0xffffULL, rhi = (hi + 0xffffULL) & ~0xffffULL;
	for (uint32_t i = 0; i < wt->n;) {
		uint64_t clo = wt->c[i].lo, chi = wt->c[i].hi;
		uint64_t blo = clo > rlo ? clo : rlo, bhi = chi < rhi ? chi : rhi;
		if (blo >= bhi) {
			i++;
			continue;
		}
		int left = clo < blo, right = bhi < chi;
		if (left) {
			wt->c[i].hi = blo;
			if (right) {
				if (wt->n < YDK_WANON_MAX_CHUNKS) {
					wt->c[wt->n].lo = bhi;
					wt->c[wt->n].hi = chi;
					wt->n++;
				} else {
					(void)ydk_host->win_anon(YDK_WANON_EVICT, upmap[sl].upid, bhi, chi - bhi, 0);
					__atomic_store_n(&upmap[sl].has_wspill, 1, __ATOMIC_RELEASE);
				}
			}
			i++;
		} else if (right) {
			wt->c[i].lo = bhi;
			i++;
		} else {
			wt->c[i] = wt->c[--wt->n];
		}
	}
	if (wt->n == 0) {
		__atomic_store_n(&upmap[sl].has_wanon, 0, __ATOMIC_RELEASE);
	}
}

static int
ydk_win_anon_overlaps(pmap_t pm, uint64_t lo, uint64_t hi)
{
	int sl = upmap_slot_of(pm);
	if (sl < 0 || !__atomic_load_n(&upmap[sl].has_wanon, __ATOMIC_ACQUIRE)) {
		return 0;
	}
	ydk_pmap_sync_lock(pm);
	int r = wanon_tab_classify(sl, lo, hi) != 0;
	ydk_pmap_sync_unlock(pm);
	return r;
}

/*
 * pmap の同期 (user_sync_range の頭、pmap の同期の錠の中) で、委譲の印との食い違いを直す (12-12):
 * 1. XNU が委譲したチャンクの中に PTE を置いた (vm_map_willneed、同時のフォルト、ほかのカーネルの道): ホストに任せると
 *    ホストが黙ってチャンクを退避し、arch 層の印が残って退避したページが戻らない。ここでチャンクを退避させ、印を消す
 * 2. 退避したページに PTE が置かれる: ホストに置く前に、退避した中身を XNU のページに戻す (0 を見せない)。範囲が 4MB までの時だけ
 * どの道かは呼び出しの鎖で 30 回まで出す
 */
static void
wanon_sync_note(pmap_t pmap, uint64_t start, uint64_t end)
{
	static int logged;
	int sl = upmap_slot_of(pmap);
	if (sl < 0 || upmap[sl].upid <= 0 || upmap[sl].dying) {
		return;
	}
	int hw = __atomic_load_n(&upmap[sl].has_wanon, __ATOMIC_ACQUIRE) && upmap[sl].wa != NULL;
	int hs = __atomic_load_n(&upmap[sl].has_wspill, __ATOMIC_ACQUIRE);
	if (!hw && !hs) {
		return;
	}
	int32_t upid = upmap[sl].upid;
	if (hw) {
		struct ydk_wa_tab *wt = upmap[sl].wa;
		for (uint32_t i = 0; i < wt->n;) {
			uint64_t clo = wt->c[i].lo, chi = wt->c[i].hi;
			uint64_t lo = clo > start ? clo : start, hi = chi < end ? chi : end;
			uint64_t hit = 0;
			for (uint64_t a = lo; a < hi; a += PAGE_SIZE) {
				pt_entry_t *pte = pmap_pte(pmap, a);
				if (pte != NULL && (*pte & INTEL_PTE_VALID)) {
					hit = a;
					break;
				}
			}
			if (!hit) {
				i++;
				continue;
			}
			__atomic_fetch_add(&wanon_sync_hits, 1, __ATOMIC_RELAXED);
			if (__atomic_fetch_add(&logged, 1, __ATOMIC_RELAXED) < 30) {
				char name[32] = "";
				proc_selfname(name, sizeof(name));
				char line[400];
				int n = snprintf(line, sizeof(line), "ydk_wanon: XNU が委譲の範囲に PTE を置いた %s va %#llx (チャンク %#llx-%#llx):",
				    name, (unsigned long long)hit, (unsigned long long)clo, (unsigned long long)chi);
				thread_t th = current_thread();
				vm_offset_t kstack = th != THREAD_NULL ? th->kernel_stack : 0;
				uint64_t fp = ydk_xnu_addr((uint64_t)(uintptr_t)__builtin_frame_address(0));
				for (int d = 0; d < 12 && kstack && n < (int)sizeof(line) - 40; d++) {
					if (fp < kstack || fp > kstack + kernel_stack_size - 16 || (fp & 7)) {
						break;
					}
					volatile uint64_t *f = (volatile uint64_t *)(uintptr_t)fp;
					char sb[96];
					if (!ydk_host->addr2sym(ydk_host_addr(f[1]), sb, sizeof(sb))) {
						snprintf(sb, sizeof(sb), "%#llx", (unsigned long long)f[1]);
					}
					n += snprintf(line + n, sizeof(line) - (size_t)n, " %s", sb);
					uint64_t nx = ydk_xnu_addr(f[0]);
					if (nx <= fp) {
						break;
					}
					fp = nx;
				}
				kprintf("%s\n", line);
			}
			(void)ydk_host->win_anon(YDK_WANON_EVICT, upid, clo, chi - clo, 0);
			wanon_tab_drop(sl, clo, chi); /* i の所に最後のチャンクが来る */
			__atomic_store_n(&upmap[sl].has_wspill, 1, __ATOMIC_RELEASE);
			hs = 1;
		}
	}
	if (hs && end > start && end - start <= YDK_WANON_CHUNK) {
		int c = cpu_number();
		uint8_t *buf = c < MAX_CPUS ? wanon_rbuf[c] : NULL;
		for (uint64_t a = start & ~(uint64_t)PAGE_MASK; buf != NULL && a < end; a += PAGE_SIZE) {
			pt_entry_t *pte = pmap_pte(pmap, a);
			if (pte == NULL || !(*pte & INTEL_PTE_VALID)) {
				continue;
			}
			/* 退避にあるページだけ (RAM でないページ、GPU の窓などは退避に無い。先に physmap の番地を作ると境を越えて panic した) */
			if (ydk_host->win_anon(YDK_WANON_READ, upid, a, PAGE_SIZE, ydk_host_addr((unsigned long long)(uintptr_t)buf)) != 0) {
				continue;
			}
			pmap_paddr_t pa = pte_to_pa(*pte);
			if (!pmap_valid_page((ppnum_t)i386_btop(pa))) {
				continue;
			}
			memcpy((void *)PHYSMAP_PTOV(pa), buf, PAGE_SIZE);
			(void)ydk_host->win_anon(YDK_WANON_FREE, upid, a, PAGE_SIZE, 0);
			__atomic_fetch_add(&wanon_restored, 1, __ATOMIC_RELAXED);
		}
	}
}
/*
 * 委譲の窓 [wlo, whi) (wlo は 64KB 境、4MB まで) のうち、XNU の object にページが居る 64KB の塊の印 (bit i = wlo + i * 64KB)。
 * PTE が無くても中身のあるページ (mprotect(PROT_NONE) の後、pmap から外されたページなど) を、委譲して 0 で隠さないため (12-12)
 */
static uint64_t
wanon_resident_mask(vm_object_t obj, uint64_t eoff, uint64_t estart, uint64_t wlo, uint64_t whi)
{
	uint64_t mask = 0;
	uint64_t olo = eoff + (wlo - estart), ohi = eoff + (whi - estart);
	vm_object_lock_shared(obj);
	if (obj->resident_page_count <= 2048) {
		vm_page_t m;
		vm_page_queue_iterate(&obj->memq, m, vmp_listq) {
			uint64_t off = m->vmp_offset;
			if (off >= olo && off < ohi) {
				mask |= 1ULL << ((off - olo) >> 16);
			}
		}
	} else {
		for (uint64_t off = olo; off < ohi; off += PAGE_SIZE) {
			uint64_t bit = 1ULL << ((off - olo) >> 16);
			if (!(mask & bit) && vm_page_lookup(obj, off) != VM_PAGE_NULL) {
				mask |= bit;
			}
		}
	}
	vm_object_unlock(obj);
	return mask;
}

/* 64KB ブロック [blk, blk+64KB) に XNU の valid PTE も既存 wa チャンクも無ければ 1 */
static int
wanon_blk_clean(pmap_t pm, int sl, uint64_t blk)
{
	if (wanon_tab_classify(sl, blk, blk + 0x10000ULL) != 0) {
		return 0;
	}
	pd_entry_t *l2 = pmap_pde(pm, blk);
	if (l2 == NULL || !(*l2 & INTEL_PTE_VALID)) {
		return 1;
	}
	if (*l2 & INTEL_PTE_PS) {
		return 0;
	}
	for (uint64_t a = blk; a < blk + 0x10000ULL; a += PAGE_SIZE) {
		pt_entry_t *pte = pmap_pte(pm, a);
		if (pte != NULL && (*pte & INTEL_PTE_VALID)) {
			return 0;
		}
	}
	return 1;
}

/* spill に退避されたページを、まだ私的無名領域に属するものだけ XNU へ安全に復元する (ydk_wanon_mat_mtx 保持中) */
static void
ydk_win_anon_drain_spill_locked(vm_map_t map, pmap_t pm, int sl)
{
	if (!__atomic_load_n(&upmap[sl].has_wspill, __ATOMIC_ACQUIRE) || upmap[sl].upid <= 0 || upmap[sl].dying) {
		return;
	}
	int32_t upid = upmap[sl].upid;
	uint8_t *buf = kalloc_data(PAGE_SIZE, Z_WAITOK);
	if (buf == NULL) {
		return;
	}
	uint64_t pva = 0;
	uint64_t h_pva = ydk_host_addr((unsigned long long)(uintptr_t)&pva);
	uint64_t h_buf = ydk_host_addr((unsigned long long)(uintptr_t)buf);
	while (ydk_host->win_anon(YDK_WANON_PULL, upid, h_pva, PAGE_SIZE, h_buf) == 1) {
		int safe = 0;
		vm_prot_t fprot = VM_PROT_READ;
		vm_map_entry_t e = VM_MAP_ENTRY_NULL;
		vm_map_ilk_lock_shared(map);
		/*
		 * 戻してよいのは、pva がまだ無名の entry の中にある時 (12-12 に直した: 前は is_shared や pager のある entry を「安全でない」と
		 * 見て黙って捨て、委譲の後に IOKit の wire などで共有の印が付いた WindowServer の malloc の領域が 0 になっていた)。共有に
		 * なっても object は同じ無名の object で、compressor の pager があっても vm_fault が扱う
		 */
		if (vm_map_lookup_or_next(map, (vm_map_address_t)pva, &e) && e->vme_start <= pva && pva < e->vme_end &&
		    !e->is_sub_map && (e->protection & (VM_PROT_READ | VM_PROT_WRITE))) {
			vm_object_t o = VME_OBJECT(e);
			if (o == VM_OBJECT_NULL || (o->internal && !o->phys_contiguous)) {
				safe = 1;
				fprot = (e->protection & VM_PROT_WRITE) ? (VM_PROT_READ | VM_PROT_WRITE) : VM_PROT_READ;
			}
		}
		vm_map_ilk_unlock_shared(map);
		/* 調べ (12-12): 捨てる時は訳を出す */
		int why = 0;
		uint64_t es = 0, ee = 0, eprot = 0, eflags = 0;
		vm_map_ilk_lock_shared(map);
		if (vm_map_lookup_or_next(map, (vm_map_address_t)pva, &e)) {
			es = e->vme_start;
			ee = e->vme_end;
			eprot = e->protection;
			vm_object_t o2 = e->is_sub_map ? VM_OBJECT_NULL : VME_OBJECT(e);
			eflags = (e->is_sub_map ? 1 : 0) | (e->is_shared ? 2 : 0) | (o2 == VM_OBJECT_NULL ? 4 : 0) |
			    (o2 != VM_OBJECT_NULL && !o2->internal ? 8 : 0) | (o2 != VM_OBJECT_NULL && o2->pager != MEMORY_OBJECT_NULL ? 16 : 0) |
			    (o2 != VM_OBJECT_NULL && o2->shadow != VM_OBJECT_NULL ? 32 : 0) | (e->needs_copy ? 64 : 0);
		}
		vm_map_ilk_unlock_shared(map);
		if (!safe) {
			why = 1;
		} else {
			kern_return_t kr = vm_fault(map, pva, fprot, FALSE, VM_KERN_MEMORY_NONE, THREAD_UNINT, NULL, 0);
			if (kr == KERN_SUCCESS) {
				pt_entry_t *pte = pmap_pte(pm, pva);
				if (pte != NULL && (*pte & INTEL_PTE_VALID)) {
					memcpy((void *)PHYSMAP_PTOV(pte_to_pa(*pte)), buf, PAGE_SIZE);
					__atomic_fetch_add(&wanon_mat_pages, 1, __ATOMIC_RELAXED);
				} else {
					why = 3;
				}
			} else {
				why = 2 | (kr << 8);
			}
		}
		if (why) {
			static int dlogged;
			__atomic_fetch_add(&wanon_drain_drop, 1, __ATOMIC_RELAXED);
			if (__atomic_fetch_add(&dlogged, 1, __ATOMIC_RELAXED) < 30) {
				char nm[32] = "";
				proc_selfname(nm, sizeof(nm));
				kprintf("ydk_wanon: 戻すページを捨てた upid %d (今 %s) va %#llx 訳 %#x entry %#llx-%#llx prot %llu 印 %#llx\n", upid, nm,
				    (unsigned long long)pva, why, (unsigned long long)es, (unsigned long long)ee, (unsigned long long)eprot,
				    (unsigned long long)eflags);
			}
		}
	}
	kfree_data(buf, PAGE_SIZE);
	__atomic_store_n(&upmap[sl].has_wspill, 0, __ATOMIC_RELEASE);
}

static void
ydk_win_anon_drain_spill(vm_map_t map)
{
	if (ydk_win_anon <= 0 || map == VM_MAP_NULL || !ydk_host->win_anon) {
		return;
	}
	pmap_t pm = vm_map_pmap(map);
	int sl = upmap_slot_of(pm);
	if (sl < 0 || !__atomic_load_n(&upmap[sl].has_wspill, __ATOMIC_ACQUIRE) || upmap[sl].upid <= 0 || upmap[sl].dying) {
		return;
	}
	lck_mtx_lock(&ydk_wanon_mat_mtx);
	__atomic_store_n(&upmap[sl].mat_busy, 1, __ATOMIC_RELEASE);
	ydk_win_anon_drain_spill_locked(map, pm, sl);
	__atomic_store_n(&upmap[sl].mat_busy, 0, __ATOMIC_RELEASE);
	lck_mtx_unlock(&ydk_wanon_mat_mtx);
}

/* [lo, hi) に重なるチャンクを evict し (lo==0 && hi==0 なら全チャンク)、XNU へ吸い上げる */
static void
ydk_win_anon_materialize_range(vm_map_t map, uint64_t lo, uint64_t hi)
{
	if (ydk_win_anon <= 0 || map == VM_MAP_NULL || !ydk_host->win_anon) {
		return;
	}
	pmap_t pm = vm_map_pmap(map);
	int sl = upmap_slot_of(pm);
	if (sl < 0 || upmap[sl].upid <= 0 || upmap[sl].dying) {
		return;
	}
	if (!__atomic_load_n(&upmap[sl].has_wanon, __ATOMIC_ACQUIRE) &&
	    !__atomic_load_n(&upmap[sl].has_wspill, __ATOMIC_ACQUIRE)) {
		return;
	}
	lck_mtx_lock(&ydk_wanon_mat_mtx);
	__atomic_store_n(&upmap[sl].mat_busy, 1, __ATOMIC_RELEASE);
	int32_t upid = upmap[sl].upid;
	int all = (lo == 0 && hi == 0);
	int did = 0;
	ydk_pmap_sync_lock(pm);
	if (all ? (upmap[sl].wa && upmap[sl].wa->n > 0) : (wanon_tab_classify(sl, lo, hi) != 0)) {
		(void)ydk_host->win_anon(YDK_WANON_EVICT, upid, lo, all ? 0 : (hi - lo), 0);
		if (all) {
			wanon_tab_drop(sl, 0, 0);
		} else {
			wanon_tab_cut(sl, lo, hi);
		}
		__atomic_store_n(&upmap[sl].has_wspill, 1, __ATOMIC_RELEASE);
		did = 1;
	}
	ydk_pmap_sync_unlock(pm);
	if (did) {
		__atomic_fetch_add(&wanon_mat_calls, 1, __ATOMIC_RELAXED);
	}
	ydk_win_anon_drain_spill_locked(map, pm, sl);
	__atomic_store_n(&upmap[sl].mat_busy, 0, __ATOMIC_RELEASE);
	lck_mtx_unlock(&ydk_wanon_mat_mtx);
}

/*
 * 委譲してよい VM のタグ (osfmk/mach/vm_statistics.h)。ydk_win_anon=2: malloc の仲間だけ (MALLOC 1〜4、TINY 7、LARGE_REUSABLE 8、
 * LARGE_REUSED 9、NANO 11、MEDIUM 12、TCMALLOC 53 = WebKit の malloc)。ydk_win_anon=1: ドライバーや別のプロセスと共有しうる
 * タグを外したほか全部 (12-12 に番号を直した。前は IOKIT 21 などが入っていなかった)
 */
static int
wanon_tag_ok(uint32_t tag)
{
	if (ydk_win_anon >= 2) {
		/* 起動の引数 ydk_win_anon_tags=<16 進のマスク> (bit t = タグ t (t < 31)、bit 31 = タグ 53) で絞る (切り分けのため) */
		static int64_t tmask = -1;
		if (tmask < 0) {
			uint32_t m = 0x80001b9eu; /* 1〜4、7〜9、11、12、53 */
			(void)PE_parse_boot_argn("ydk_win_anon_tags", &m, sizeof(m));
			tmask = m;
		}
		uint32_t bit = tag == 53u ? 31u : tag;
		return bit < 32u && (tag < 31u || tag == 53u) && ((uint32_t)tmask & (1u << bit)) != 0;
	}
	switch (tag) {
	case 20u: /* MACH_MSG */
	case 21u: /* IOKIT */
	case 22u: /* VM_RECLAIM */
	case 36u: /* LIBCHANNEL */
	case 54u: case 55u: case 56u: case 57u: /* COREGRAPHICS_DATA / SHARED / FRAMEBUFFERS / BACKINGSTORES */
	case 87u: /* SKYWALK */
	case 88u: /* IOSURFACE */
	case 90u: case 91u: case 92u: case 93u: case 94u: case 95u: case 96u: /* AUDIO、VIDEOBITSTREAM、CM_* */
	case 99u: /* SANITIZER */
	case 100u: /* IOACCELERATOR */
	case 101u: case 106u: case 107u: /* CM_REGWARP、CM_HLS、COMPOSITOR_SERVICES */
		return 0;
	default:
		return 1;
	}
}

static int
ydk_win_anon_fault(pmap_t pm, vm_map_t map, uint64_t va, uint64_t err)
{
	if (win_anon_mode() <= 0 || ydk_host->version < 38 || !ydk_host->win_anon) {
		return 0;
	}
	int sl = upmap_slot_of(pm);
	if (sl < 0 || upmap[sl].upid <= 0 || upmap[sl].dying) {
		return 0;
	}
	if (__atomic_load_n(&upmap[sl].mat_busy, __ATOMIC_ACQUIRE)) {
		/* 別スレッドが evict→drain 復元中: 完了を待ってゼロページ競合を防ぐ */
		lck_mtx_lock(&ydk_wanon_mat_mtx);
		lck_mtx_unlock(&ydk_wanon_mat_mtx);
	}
	if (__atomic_load_n(&upmap[sl].has_wspill, __ATOMIC_ACQUIRE)) {
		ydk_win_anon_drain_spill(map);
	}
	if ((err & T_PF_EXECUTE) || va < 0x100000000ULL || va >= 0x7ff800000000ULL) {
		return 0;
	}
	int32_t upid = upmap[sl].upid;
	uint64_t lo = 0, hi = 0;
	int need_anchor = 0;
	vm_map_entry_t e = VM_MAP_ENTRY_NULL;
	vm_map_ilk_lock_shared(map);
	if (vm_map_lookup_or_next(map, (vm_map_address_t)va, &e) &&
	    !e->is_sub_map &&
	    !e->is_shared &&
	    e->protection == (VM_PROT_READ | VM_PROT_WRITE) &&
	    (e->inheritance == VM_INHERIT_COPY || e->inheritance == VM_INHERIT_NONE) &&
	    !e->wired_count && !e->user_wired_count && !e->needs_copy) {
		uint32_t tag = (uint32_t)VME_ALIAS(e) & 0xffu;
		if (wanon_tag_ok(tag)) {
			vm_object_t o = VME_OBJECT(e);
			if (o == VM_OBJECT_NULL) {
				need_anchor = 1;
				lo = (e->vme_start + 0xffffULL) & ~0xffffULL;
				hi = e->vme_end & ~0xffffULL;
			} else if (o->internal && !o->shadowed && o->shadow == VM_OBJECT_NULL && o->pager == MEMORY_OBJECT_NULL &&
			    o->purgable == VM_PURGABLE_DENY && !o->phys_contiguous) {
				lo = (e->vme_start + 0xffffULL) & ~0xffffULL;
				hi = e->vme_end & ~0xffffULL;
			}
		}
	}
	vm_map_ilk_unlock_shared(map);
	if (hi <= lo || va < lo || va >= hi) {
		return 0;
	}
	/* 既に委譲済みチャンクへの書き込みフォルト (mprotect PROT_READ -> PROT_RW 昇格後): ホスト保護を RW に戻す */
	if (__atomic_load_n(&upmap[sl].has_wanon, __ATOMIC_ACQUIRE)) {
		int in_wa = 0;
		ydk_pmap_sync_lock(pm);
		if (wanon_tab_classify(sl, va & ~(uint64_t)PAGE_MASK, (va & ~(uint64_t)PAGE_MASK) + PAGE_SIZE) != 0) {
			int32_t pr = ydk_host->win_anon(YDK_WANON_PROTECT, upid, va & ~(uint64_t)PAGE_MASK, PAGE_SIZE,
			    YDK_PROT_READ | YDK_PROT_WRITE);
			if (pr >= 0 && (pr & 4)) {
				/* RW に戻せずに退避した: 印を割り、戻す側へ */
				wanon_tab_cut(sl, va & ~(uint64_t)PAGE_MASK, (va & ~(uint64_t)PAGE_MASK) + PAGE_SIZE);
				__atomic_store_n(&upmap[sl].has_wspill, 1, __ATOMIC_RELEASE);
			} else if (pr >= 0 && (pr & 2)) {
				/* ホストにはもうチャンクが無い (ホストが退避した): 古い印を消し、退避したページは戻す側へ */
				wanon_tab_cut(sl, va & ~(uint64_t)PAGE_MASK, (va & ~(uint64_t)PAGE_MASK) + PAGE_SIZE);
				__atomic_store_n(&upmap[sl].has_wspill, 1, __ATOMIC_RELEASE);
				__atomic_fetch_add(&wanon_stale, 1, __ATOMIC_RELAXED);
			} else {
				in_wa = 1;
			}
		}
		ydk_pmap_sync_unlock(pm);
		if (in_wa) {
			return 1;
		}
		if (__atomic_load_n(&upmap[sl].has_wspill, __ATOMIC_ACQUIRE)) {
			ydk_win_anon_drain_spill(map);
		}
	}
	/* VME_OBJECT がまだ NULL の場合: 端の 1 ページを XNU にフォルトして object を作らせ、後の munmap で確実に cut が呼ばれるようにする */
	if (need_anchor) {
		if (hi - lo < 0x20000ULL) {
			return 0;
		}
		uint64_t anchor;
		if (va < hi - 0x10000ULL) {
			anchor = hi - PAGE_SIZE;
			hi -= 0x10000ULL;
		} else {
			anchor = lo;
			lo += 0x10000ULL;
		}
		if (vm_fault(map, anchor, VM_PROT_READ | VM_PROT_WRITE, FALSE, VM_KERN_MEMORY_NONE, THREAD_UNINT, NULL, 0) !=
		    KERN_SUCCESS) {
			return 0;
		}
		int still_ok = 0;
		vm_map_ilk_lock_shared(map);
		if (vm_map_lookup_or_next(map, (vm_map_address_t)va, &e) &&
		    !e->is_sub_map && !e->is_shared && e->protection == (VM_PROT_READ | VM_PROT_WRITE) &&
		    (e->inheritance == VM_INHERIT_COPY || e->inheritance == VM_INHERIT_NONE) &&
		    !e->wired_count && !e->user_wired_count && !e->needs_copy) {
			vm_object_t o = VME_OBJECT(e);
			if (o != VM_OBJECT_NULL && o->internal && !o->shadowed && o->shadow == VM_OBJECT_NULL &&
			    o->pager == MEMORY_OBJECT_NULL && o->purgable == VM_PURGABLE_DENY && !o->phys_contiguous) {
				uint64_t nlo = (e->vme_start + 0xffffULL) & ~0xffffULL;
				uint64_t nhi = e->vme_end & ~0xffffULL;
				if (nlo > lo) {
					lo = nlo;
				}
				if (nhi < hi) {
					hi = nhi;
				}
				still_ok = (hi > lo && va >= lo && va < hi);
			}
		}
		vm_map_ilk_unlock_shared(map);
		if (!still_ok) {
			return 0;
		}
	}
	/* 初回は 256KB で小さく始め、隣接チャンクに続いてアクセスされたら最大 4MB へ拡張 (短命プロセスのコミット浪費を防ぐ) */
	uint64_t va64 = va & ~0xffffULL;
	uint64_t chunk_sz = 0x40000ULL;
	if (__atomic_load_n(&upmap[sl].has_wanon, __ATOMIC_ACQUIRE)) {
		ydk_pmap_sync_lock(pm);
		if ((va64 >= 0x10000ULL && wanon_tab_classify(sl, va64 - 0x10000ULL, va64) != 0) ||
		    wanon_tab_classify(sl, va64 + 0x10000ULL, va64 + 0x20000ULL) != 0) {
			chunk_sz = YDK_WANON_CHUNK;
		}
		ydk_pmap_sync_unlock(pm);
	}
	uint64_t wlo = va64 & ~(chunk_sz - 1);
	uint64_t whi = wlo + chunk_sz;
	if (wlo < lo) {
		wlo = lo;
	}
	if (whi > hi) {
		whi = hi;
	}
	if (whi <= wlo || va < wlo || va >= whi) {
		return 0;
	}
	/*
	 * XNU の object にページが居る 64KB の塊は委譲しない (PTE が無くても中身がある: mprotect(PROT_NONE) の後など。前は 0 で隠して
	 * いた)。object の参照が 1 つ (memory entry や remap で共有していない) ことも確かめる (12-12)
	 */
	uint64_t resmask = 0;
	{
		/* object は map の錠を持ったまま調べる (参照を取ると、同時に来たほかのスレッドが ref_count 2 を見て断る) */
		int okobj = 0;
		vm_map_ilk_lock_shared(map);
		if (vm_map_lookup_or_next(map, (vm_map_address_t)va, &e) && !e->is_sub_map && !e->is_shared && !e->needs_copy &&
		    e->vme_start <= wlo && e->vme_end >= whi) {
			vm_object_t o = VME_OBJECT(e);
			if (o != VM_OBJECT_NULL && o->internal && o->shadow == VM_OBJECT_NULL && o->pager == MEMORY_OBJECT_NULL &&
			    os_ref_get_count_raw(&o->ref_count) == 1) {
				resmask = wanon_resident_mask(o, VME_OFFSET(e), e->vme_start, wlo, whi);
				okobj = 1;
			}
		}
		vm_map_ilk_unlock_shared(map);
		if (!okobj) {
			__atomic_fetch_add(&wanon_refused, 1, __ATOMIC_RELAXED);
			return 0;
		}
	}
#define WANON_BLK_OK(b) (wanon_blk_clean(pm, sl, (b)) && !(resmask & (1ULL << (((b) - wlo) >> 16))))
	/* スピンロックを取る前にチャンク表を確保しておく */
	struct ydk_wa_tab *new_wt = NULL;
	if (__atomic_load_n(&upmap[sl].wa, __ATOMIC_ACQUIRE) == NULL) {
		new_wt = kalloc_data(sizeof(*new_wt), Z_WAITOK | Z_ZERO);
		if (new_wt == NULL) {
			return 0;
		}
	}
	int ok = 0;
	uint64_t clo = va & ~0xffffULL, chi = clo + 0x10000ULL;
	ydk_pmap_sync_lock(pm);
	if (new_wt != NULL) {
		if (upmap[sl].wa == NULL) {
			upmap[sl].wa = new_wt;
			new_wt = NULL;
		}
	}
	if (wanon_tab_classify(sl, va & ~(uint64_t)PAGE_MASK, (va & ~(uint64_t)PAGE_MASK) + PAGE_SIZE) != 0) {
		/* 別のスレッドが先にこの所のチャンクを作った (同時のフォルト): Windows のメモリがあるのでもう一度触らせる */
		ok = 2;
	} else if (upmap[sl].wa != NULL && upmap[sl].wa->n < YDK_WANON_MAX_CHUNKS && WANON_BLK_OK(clo)) {
		while (clo > wlo && WANON_BLK_OK(clo - 0x10000ULL)) {
			clo -= 0x10000ULL;
		}
		while (chi < whi && WANON_BLK_OK(chi)) {
			chi += 0x10000ULL;
		}
		if (ydk_host->win_anon(YDK_WANON_ALLOC, upid, clo, chi - clo, YDK_PROT_READ | YDK_PROT_WRITE) == 0) {
			wanon_tab_add(sl, clo, chi);
			ok = 1;
		}
	}
	ydk_pmap_sync_unlock(pm);
	if (new_wt != NULL) {
		kfree_data(new_wt, sizeof(*new_wt));
	}
#undef WANON_BLK_OK
	if (ok == 2) {
		__atomic_fetch_add(&wanon_race, 1, __ATOMIC_RELAXED);
		return 1;
	}
	if (ok) {
		__atomic_fetch_add(&wanon_allocs, 1, __ATOMIC_RELAXED);
		__atomic_fetch_add(&wanon_bytes, chi - clo, __ATOMIC_RELAXED);
	} else if (resmask) {
		__atomic_fetch_add(&wanon_resident_skip, 1, __ATOMIC_RELAXED);
	}
	return ok;
}

/* shadow_ydk.c の ydk_pmap_range_cut から呼ばれる (munmap / mprotect) */
void ydk_win_anon_cut(pmap_t pm, uint64_t start, uint64_t end, vm_prot_t prot);
void
ydk_win_anon_cut(pmap_t pm, uint64_t start, uint64_t end, vm_prot_t prot)
{
	if (ydk_win_anon <= 0 || end <= start || pm == kernel_pmap || !ydk_host->win_anon) {
		return;
	}
	int sl = upmap_slot_of(pm);
	if (sl < 0 || upmap[sl].upid <= 0 || upmap[sl].dying) {
		return;
	}
	if (!__atomic_load_n(&upmap[sl].has_wanon, __ATOMIC_ACQUIRE) &&
	    !__atomic_load_n(&upmap[sl].has_wspill, __ATOMIC_ACQUIRE)) {
		return;
	}
	int32_t upid = upmap[sl].upid;
	int called = 0;
	ydk_pmap_sync_lock(pm);
	int hit = wanon_tab_classify(sl, start, end);
	int has_sp = __atomic_load_n(&upmap[sl].has_wspill, __ATOMIC_ACQUIRE);
	if (hit != 0 || (prot == VM_PROT_NONE && has_sp)) {
		if (prot == VM_PROT_NONE) {
			int32_t r = ydk_host->win_anon(YDK_WANON_FREE, upid, start, end - start, 0);
			wanon_tab_cut(sl, start, end);
			if (r > 0) {
				__atomic_store_n(&upmap[sl].has_wspill, 1, __ATOMIC_RELEASE);
			} else if (r == 0) {
				__atomic_store_n(&upmap[sl].has_wspill, 0, __ATOMIC_RELEASE);
			}
		} else {
			uint32_t p = ((prot & VM_PROT_READ) ? YDK_PROT_READ : 0) |
			    ((prot & VM_PROT_WRITE) ? YDK_PROT_WRITE : 0) |
			    ((prot & VM_PROT_EXECUTE) ? YDK_PROT_EXEC : 0);
			int32_t r = ydk_host->win_anon(YDK_WANON_PROTECT, upid, start, end - start, p);
			if ((prot & VM_PROT_EXECUTE) || (r > 0 && (r & 4))) {
				wanon_tab_cut(sl, start, end);
			}
			if (r > 0 && (r & 1)) {
				__atomic_store_n(&upmap[sl].has_wspill, 1, __ATOMIC_RELEASE);
			}
		}
		called = 1;
	}
	ydk_pmap_sync_unlock(pm);
	if (called) {
		__atomic_fetch_add(&wanon_cuts, 1, __ATOMIC_RELAXED);
	}
}

/* copyio_ydk.c から呼ばれる: win_anon 領域なら 0 (エラーなら -1)、対象外なら 1 */
int ydk_win_anon_copyio(pmap_t pm, uint64_t va, void *kbuf, uint64_t len, int write);
int
ydk_win_anon_copyio(pmap_t pm, uint64_t va, void *kbuf, uint64_t len, int write)
{
	if (ydk_win_anon <= 0 || pm == kernel_pmap || !ydk_host->win_anon) {
		return 1;
	}
	int sl = upmap_slot_of(pm);
	if (sl < 0 || upmap[sl].upid <= 0 || upmap[sl].dying) {
		return 1;
	}
	int hw = __atomic_load_n(&upmap[sl].has_wanon, __ATOMIC_ACQUIRE);
	int hs = __atomic_load_n(&upmap[sl].has_wspill, __ATOMIC_ACQUIRE);
	if (!hw && !hs) {
		return 1;
	}
	if (!hs) {
		ydk_pmap_sync_lock(pm);
		int hit = wanon_tab_classify(sl, va, va + len);
		ydk_pmap_sync_unlock(pm);
		if (!hit) {
			return 1;
		}
	}
	int32_t r = ydk_host->win_anon(write ? YDK_WANON_WRITE : YDK_WANON_READ, upmap[sl].upid, va, len,
	    ydk_host_addr((unsigned long long)(uintptr_t)kbuf));
	if (r == 0) {
		__atomic_fetch_add(&wanon_copyio, 1, __ATOMIC_RELAXED);
	}
	return r;
}

/* 範囲 [base, base+len) が win_anon チャンクと重なれば XNU へ吸い上げる (重なりが無ければ 5 ns で戻る) */
static void
ydk_win_anon_mat_if_hit(vm_map_t map, pmap_t pm, int sl, uint64_t base, uint64_t len)
{
	if (len == 0 || base < 0x100000000ULL || base >= 0x7ff800000000ULL) {
		return;
	}
	uint64_t lo = base & ~(uint64_t)PAGE_MASK;
	uint64_t hi = (base + len + PAGE_MASK) & ~(uint64_t)PAGE_MASK;
	if (hi <= lo) {
		return;
	}
	ydk_pmap_sync_lock(pm);
	int hit = wanon_tab_classify(sl, lo, hi);
	ydk_pmap_sync_unlock(pm);
	if (hit != 0) {
		ydk_win_anon_materialize_range(map, lo, hi);
	}
}

/*
 * パッチ 0041: XNU がユーザーの範囲を VM object の段で読み書きする入口 (vm_map_copyin: OOL、mach_vm_read / copy。
 * vm_map_copy_overwrite: mach_vm_write。vm_map_remap と vm_map_copy_extract: remap、memory entry。vm_map_create_upl: IOKit の
 * memory descriptor、直の I/O) から、map の錠を取る前に呼ばれる。委譲の範囲に当たれば、その範囲だけ XNU へ吸い上げる
 * (12-12。前は syscall を読んで推し量り、MIG を見たら全部を吸い上げていた。184439 で 2,994 回 26 万ページ)
 */
static uint64_t wanon_site_n[6], wanon_site_hit[6];
void ydk_vm_user_object_access(vm_map_t map, uint64_t start, uint64_t size, int site);
void
ydk_vm_user_object_access(vm_map_t map, uint64_t start, uint64_t size, int site)
{
	if (ydk_win_anon <= 0 || map == VM_MAP_NULL || size == 0 || start + size < start) {
		return;
	}
	/* 起動の引数 ydk_wanon_sites=<マスク> (bit n = 入口 n: 1 copyin、2 copy_overwrite、3 remap、4 copy_extract、5 create_upl)。切り分けのため */
	static int smask = -1;
	if (smask < 0) {
		uint32_t m = 0x3e;
		(void)PE_parse_boot_argn("ydk_wanon_sites", &m, sizeof(m));
		smask = (int)m;
	}
	if (site < 1 || site > 5 || !(smask & (1 << site))) {
		return;
	}
	pmap_t pm = vm_map_pmap(map);
	if (pm == kernel_pmap) {
		return;
	}
	int sl = upmap_slot_of(pm);
	if (sl < 0 || upmap[sl].upid <= 0 || upmap[sl].dying) {
		return;
	}
	if (!__atomic_load_n(&upmap[sl].has_wanon, __ATOMIC_ACQUIRE)) {
		return;
	}
	__atomic_fetch_add(&wanon_site_n[site], 1, __ATOMIC_RELAXED);
	uint64_t p0 = __atomic_load_n(&wanon_mat_calls, __ATOMIC_RELAXED);
	uint64_t g0 = __atomic_load_n(&wanon_mat_pages, __ATOMIC_RELAXED);
	WMAT(6, ydk_win_anon_mat_if_hit(map, pm, sl, start, size));
	if (__atomic_load_n(&wanon_mat_calls, __ATOMIC_RELAXED) != p0) {
		__atomic_fetch_add(&wanon_site_hit[site], 1, __ATOMIC_RELAXED);
		/* 調べ (12-12): どのプロセスの範囲を、誰の文脈で吸い上げたか (40 回まで) */
		static int logged;
		if (__atomic_fetch_add(&logged, 1, __ATOMIC_RELAXED) < 40) {
			char cur[32] = "";
			proc_selfname(cur, sizeof(cur));
			char line[400];
			int n = snprintf(line, sizeof(line), "ydk_wanon: 入口 %d で吸い上げ upid %d (今 %s、map は今の%s) %#llx+%#llx、戻したページ %llu:", site,
			    upmap[sl].upid, cur, map == current_map() ? "もの" : "ものでない", (unsigned long long)start, (unsigned long long)size,
			    (unsigned long long)(__atomic_load_n(&wanon_mat_pages, __ATOMIC_RELAXED) - g0));
			thread_t th = current_thread();
			vm_offset_t kstack = th != THREAD_NULL ? th->kernel_stack : 0;
			uint64_t fp = ydk_xnu_addr((uint64_t)(uintptr_t)__builtin_frame_address(0));
			for (int d = 0; d < 10 && kstack && n < (int)sizeof(line) - 40; d++) {
				if (fp < kstack || fp > kstack + kernel_stack_size - 16 || (fp & 7)) {
					break;
				}
				volatile uint64_t *f = (volatile uint64_t *)(uintptr_t)fp;
				char sb[96];
				if (!ydk_host->addr2sym(ydk_host_addr(f[1]), sb, sizeof(sb))) {
					snprintf(sb, sizeof(sb), "%#llx", (unsigned long long)f[1]);
				}
				n += snprintf(line + n, sizeof(line) - (size_t)n, " %s", sb);
				uint64_t nx = ydk_xnu_addr(f[0]);
				if (nx <= fp) {
					break;
				}
				fp = nx;
			}
			kprintf("%s\n", line);
		}
	}
}

void wanon_site_print(void);
void
wanon_site_print(void)
{
	kprintf("ydk_fc: パッチ 0041 の入口 (呼ばれた/吸い上げた): copyin %llu/%llu、copy_overwrite %llu/%llu、remap %llu/%llu、copy_extract %llu/%llu、create_upl %llu/%llu\n",
	    wanon_site_n[1], wanon_site_hit[1], wanon_site_n[2], wanon_site_hit[2], wanon_site_n[3], wanon_site_hit[3], wanon_site_n[4],
	    wanon_site_hit[4], wanon_site_n[5], wanon_site_hit[5]);
}

/* munmap / mprotect / mmap(MAP_FIXED) / fork / vfork 前の整合処理 */
static void
ydk_win_anon_pre_unix(x86_saved_state64_t *ss)
{
	uint32_t uno = (uint32_t)(ss->rax & 0xffffffu);
	switch (uno) {
	case 2u: case 66u:   /* fork / vfork */
	case 75u:            /* madvise (MADV_ZERO は XNU の page だけを 0 にする) */
	case 73u: case 74u: case 197u: /* munmap / mprotect / mmap */
	case 489u: /* mremap_encrypted */
	case 318u: case 319u: /* aio_read / aio_write */
	/*
	 * read / write / ioctl / mlock などは見ない (12-12): XNU がユーザーのページを object の段で使う道 (直の I/O の UPL、IOKit の
	 * memory descriptor、wire) は、パッチ 0041 の入口 (ydk_vm_user_object_access) で範囲だけ吸い上げる。前は read / write の
	 * たびに 4MB のチャンクを吸い上げていた
	 */
		break;
	default:
		return;
	}
	vm_map_t map = current_map();
	if (map == VM_MAP_NULL) {
		return;
	}
	pmap_t pm = vm_map_pmap(map);
	int sl = upmap_slot_of(pm);
	if (sl < 0 || upmap[sl].upid <= 0 || upmap[sl].dying) {
		return;
	}
	if (!__atomic_load_n(&upmap[sl].has_wanon, __ATOMIC_ACQUIRE) &&
	    !__atomic_load_n(&upmap[sl].has_wspill, __ATOMIC_ACQUIRE)) {
		return;
	}
	if (uno == 2u || uno == 66u || uno == 318u || uno == 319u) {
		/* fork / vfork / aio: 全 win_anon チャンクを XNU の物理ページへ吸い上げて COW・DMA を正しく引き継ぐ */
		WMAT(0, ydk_win_anon_materialize_range(map, 0, 0));
		return;
	}
	if (uno == 75u) {
		/* madvise(addr, len, advice): MADV_ZERO (11) は吸い上げる */
		if (ss->rdx == 11u) {
			WMAT(5, ydk_win_anon_mat_if_hit(map, pm, sl, ss->rdi, ss->rsi));
		} else if (ss->rdx == 3u) {
			/*
			 * MADV_WILLNEED: XNU の vm_map_willneed が委譲の範囲に XNU のページを先に置く (12-12、mds_stores)。委譲の範囲は
			 * Windows のメモリで先置きが要らないので、当たる時は MADV_NORMAL (0) にする
			 */
			uint64_t lo2 = ss->rdi & ~(uint64_t)PAGE_MASK, hi2 = (ss->rdi + ss->rsi + PAGE_MASK) & ~(uint64_t)PAGE_MASK;
			if (hi2 > lo2) {
				ydk_pmap_sync_lock(pm);
				int h = wanon_tab_classify(sl, lo2, hi2);
				ydk_pmap_sync_unlock(pm);
				if (h != 0) {
					ss->rdx = 0u;
					__atomic_fetch_add(&wanon_willneed, 1, __ATOMIC_RELAXED);
				}
			}
		}
		return;
	}
	uint64_t lo = ss->rdi & ~(uint64_t)PAGE_MASK;
	uint64_t len = (ss->rsi + (ss->rdi & (uint64_t)PAGE_MASK) + PAGE_MASK) & ~(uint64_t)PAGE_MASK;
	if (len == 0 || lo + len < lo) {
		return;
	}
	uint64_t hi = lo + len;
	if (uno == 489u) {
		WMAT(7, ydk_win_anon_mat_if_hit(map, pm, sl, lo, hi - lo));
		return;
	}
	if (uno == 74u) {
		/* mprotect: 書き込み不可 (PROT_NONE / PROT_READ) または PROT_EXEC はデータを保ったまま XNU 通常空間へ戻す */
		uint64_t prot = ss->rdx;
		if (!(prot & 2u) || (prot & 4u)) {
			WMAT(4, ydk_win_anon_materialize_range(map, lo, hi));
		}
		return;
	}
	if (uno == 197u && !(ss->r10 & 0x10u)) {
		return; /* MAP_FIXED でない mmap は既存領域を消さない */
	}
	/* munmap (73) / mmap(MAP_FIXED) (197): 部分重なりチャンクだけ退避して残存ページを XNU へ復元 (完全包含は pmap_remove で高速解放) */
	int32_t upid = upmap[sl].upid;
	ydk_pmap_sync_lock(pm);
	int cls = wanon_tab_classify(sl, lo, hi);
	ydk_pmap_sync_unlock(pm);
	if (cls == 2) {
		lck_mtx_lock(&ydk_wanon_mat_mtx);
		__atomic_store_n(&upmap[sl].mat_busy, 1, __ATOMIC_RELEASE);
		ydk_pmap_sync_lock(pm);
		if (wanon_tab_classify(sl, lo, hi) == 2) {
			int32_t r = ydk_host->win_anon(YDK_WANON_FREE, upid, lo, hi - lo, 0);
			wanon_tab_cut(sl, lo, hi);
			if (r > 0) {
				__atomic_store_n(&upmap[sl].has_wspill, 1, __ATOMIC_RELEASE);
			}
		}
		ydk_pmap_sync_unlock(pm);
		ydk_win_anon_drain_spill_locked(map, pm, sl);
		__atomic_store_n(&upmap[sl].mat_busy, 0, __ATOMIC_RELEASE);
		lck_mtx_unlock(&ydk_wanon_mat_mtx);
	}
}

/* Mach trap (mach_msg OOL / mach_vm_* / io_connect_method) 前の整合処理 */
static void
ydk_win_anon_pre_mach(x86_saved_state64_t *ss)
{
	uint32_t mno = (uint32_t)(ss->rax & 0xffffffu);
	if (mno != 12u && mno != 14u) { /* mach_msg (OOL、MIG、io_connect) はパッチ 0041 の入口で受ける (12-12) */
		return;
	}
	vm_map_t map = current_map();
	if (map == VM_MAP_NULL) {
		return;
	}
	pmap_t pm = vm_map_pmap(map);
	int sl = upmap_slot_of(pm);
	if (sl < 0 || upmap[sl].upid <= 0 || upmap[sl].dying) {
		return;
	}
	if (!__atomic_load_n(&upmap[sl].has_wanon, __ATOMIC_ACQUIRE) &&
	    !__atomic_load_n(&upmap[sl].has_wspill, __ATOMIC_ACQUIRE)) {
		return;
	}
	if (mno == 12u) {
		/* _kernelrpc_mach_vm_deallocate_trap(target, addr=rsi, size=rdx): 部分重なりを退避して復元 */
		uint64_t lo = ss->rsi & ~(uint64_t)PAGE_MASK;
		uint64_t len = (ss->rdx + (ss->rsi & (uint64_t)PAGE_MASK) + PAGE_MASK) & ~(uint64_t)PAGE_MASK;
		if (len > 0 && lo + len > lo) {
			int32_t upid = upmap[sl].upid;
			ydk_pmap_sync_lock(pm);
			int cls = wanon_tab_classify(sl, lo, lo + len);
			ydk_pmap_sync_unlock(pm);
			if (cls == 2) {
				lck_mtx_lock(&ydk_wanon_mat_mtx);
				__atomic_store_n(&upmap[sl].mat_busy, 1, __ATOMIC_RELEASE);
				ydk_pmap_sync_lock(pm);
				if (wanon_tab_classify(sl, lo, lo + len) == 2) {
					int32_t r = ydk_host->win_anon(YDK_WANON_FREE, upid, lo, len, 0);
					wanon_tab_cut(sl, lo, lo + len);
					if (r > 0) {
						__atomic_store_n(&upmap[sl].has_wspill, 1, __ATOMIC_RELEASE);
					}
				}
				ydk_pmap_sync_unlock(pm);
				ydk_win_anon_drain_spill_locked(map, pm, sl);
				__atomic_store_n(&upmap[sl].mat_busy, 0, __ATOMIC_RELEASE);
				lck_mtx_unlock(&ydk_wanon_mat_mtx);
			}
		}
		return;
	}
	if (mno == 14u) {
		/* _kernelrpc_mach_vm_protect_trap(target, addr=rsi, size=rdx, set_max=r10, prot=r8) */
		uint64_t prot = ss->r8;
		if (!(prot & VM_PROT_WRITE) || (prot & VM_PROT_EXECUTE)) {
			WMAT(4, ydk_win_anon_mat_if_hit(map, pm, sl, ss->rsi, ss->rdx));
		}
		return;
	}
}

static void __attribute__((noreturn))
ydk_syscall(x86_saved_state_t *state)
{
	x86_saved_state64_t *ss = saved_state64(state);
	uint32_t cls = ((uint32_t)ss->rax & SYSCALL_CLASS_MASK) >> SYSCALL_CLASS_SHIFT;
	(void)ml_set_interrupts_enabled(TRUE);
	/*
	 * 自分で終わる理由をいつも出す: 521 abort_with_payload (namespace, code, payload, size, reason_string, flags) と
	 * 520 terminate_with_payload (pid, namespace, code, payload, size, reason_string)。os_crash や assert の文が入る。
	 * 落ちた報告 (ReportCrash) は書き終わる前に止めると残らないので (install-stage3.md の 7.5)。まれなので記録は軽い
	 */
	/*
	 * exit (1) の値が 0 でない時は、呼んだ所の鎖 (rip と rbp の鎖) を出す。同じデーモンが exit 1 で 10 秒ごとに起動し
	 * 直していた (xprotectd、sharingd、siriactionsd。7.5)。tools/perf/chainsym.py は「呼び出しの鎖:」の行を引く
	 */
	if (cls == SYSCALL_CLASS_UNIX && (ss->rax & 0xffffff) == 1 && (int)ss->rdi != 0) {
		char name[32] = "";
		proc_selfname(name, sizeof(name));
		char chain[400];
		int cn = snprintf(chain, sizeof(chain), "%#llx", (unsigned long long)ss->isf.rip);
		uint64_t fp = ss->rbp;
		for (int d = 0; d < 20 && fp && cn < (int)sizeof(chain) - 24; d++) {
			uint64_t fr[2];
			if (copyin((user_addr_t)fp, fr, sizeof(fr)) != 0) {
				break;
			}
			cn += snprintf(chain + cn, sizeof(chain) - (size_t)cn, " %#llx", (unsigned long long)fr[1]);
			if (fr[0] <= fp) {
				break;
			}
			fp = fr[0];
		}
		kprintf("ydk: pid %d %s exit(%d)\n", strace_pid(), name, (int)ss->rdi);
		kprintf("ydk:   呼び出しの鎖: %s\n", chain);
		if (strace_pid() == 1) {
			sc_dump();
			ydk_replay_dump();
			fault_classify_print();
			tl_dump();
			ut_count_print("launchd の終わり:");
		}
	}
	sc_enter(ut_get(current_thread(), FALSE), ss, cls);
	sd_enter(ut_get(current_thread(), FALSE), ss, cls); /* ydk_simdev */
	if (cls == SYSCALL_CLASS_UNIX && ((ss->rax & 0xffffff) == 521 || (ss->rax & 0xffffff) == 520)) {
		int is521 = (ss->rax & 0xffffff) == 521;
		char reason[200] = "";
		size_t n = 0;
		user_addr_t rs = (user_addr_t)(is521 ? ss->r8 : ss->r9);
		if (rs == 0 || copyinstr(rs, reason, sizeof(reason), &n) != 0) {
			reason[0] = 0;
		}
		char name[32] = "", tname[32] = "";
		proc_selfname(name, sizeof(name));
		/* terminate_with_payload は相手の pid (rdi) と名前も出す */
		if (!is521) {
			extern void proc_name(int pid, char *buf, int size);
			proc_name((int)ss->rdi, tname, sizeof(tname));
		}
		kprintf("ydk: pid %d %s %s%s%s namespace %llu code %#llx: \"%s\"\n", strace_pid(), name,
		    is521 ? "abort_with_payload" : "terminate_with_payload", is521 ? "" : " -> ",
		    is521 ? "" : tname, (unsigned long long)(is521 ? ss->rdi : ss->rsi),
		    (unsigned long long)(is521 ? ss->rsi : ss->rdx), reason);
		if (!is521) {
			kprintf("ydk:   terminate target pid %d\n", (int)ss->rdi);
		}
	}
	if (strace_err_mode() && strace_on()) {
		struct ydk_uthread *su = ut_get(current_thread(), FALSE);
		if (su) {
			uint64_t no = ss->rax & 0xffffff;
			int is_unix = (ss->rax >> 24) == 2;
			int at = no == 463 || no == 469 || no == 470 || no == 466 || no == 472 || no == 473;
			int pathcall = no == 5 || no == 398 || no == 33 || no == 338 || no == 340 || no == 59 || no == 220 ||
			    no == 136 || no == 137 || no == 12 || no == 216 || no == 441 || no == 484 || no == 128 || no == 10;
			/*
			 * ydk_strace_err=2: 標準エラー (fd 2) への write の中身も出す。launchctl setenv OS_ACTIVITY_DT_MODE YES で
			 * os_log が標準エラーにも書かれるので、logd の無い Recovery でもライブラリの記録 (libimage4 など) が読める
			 */
			if (ydk_strace_err >= 2 && is_unix && (no == 4 || no == 397) && ss->rdi == 2) {
				char wb[248];
				size_t len = ss->rdx < 240 ? (size_t)ss->rdx : 240;
				if (copyin(ss->rsi, wb, len) == 0) {
					for (size_t i = 0; i < len; i++) {
						wb[i] = (wb[i] >= 0x20 && wb[i] < 0x7f) ? wb[i] : '.';
					}
					wb[len] = 0;
					kprintf("strace: %d   stderr \"%s\"\n", strace_pid(), wb);
				}
			}
			su->strace_no = ss->rax ? ss->rax : 1;
			su->strace_err = 1;
			su->strace_stat = 0;
			su->strace_path = is_unix && (pathcall || at) ? (at ? ss->rsi : ss->rdi) : 0;
			/* 236 setxattr、238 removexattr (パス、名前)、237 fsetxattr、239 fremovexattr (fd、名前) */
			su->strace_name = is_unix && no >= 236 && no <= 239 ? ss->rsi : 0;
			if (is_unix && (no == 236 || no == 238)) {
				su->strace_path = ss->rdi;
			}
			su->strace_mib[0] = su->strace_mib[1] = su->strace_mib[2] = su->strace_mib[3] = -1;
			if (is_unix && no == 202) {
				/* sysctl: MIB の頭 4 つ。0.3 (名前引き) なら名前 (newp = r8) も戻りで出す */
				int mib[4] = {-1, -1, -1, -1};
				uint64_t nl = ss->rsi < 4 ? ss->rsi : 4;
				if (copyin(ss->rdi, mib, nl * sizeof(int)) == 0) {
					memcpy(su->strace_mib, mib, sizeof(mib));
					if (mib[0] == 0 && mib[1] == 3) {
						su->strace_path = ss->r8;
					}
				}
			}
		}
	} else if (strace_on()) {
		struct ydk_uthread *su = ut_get(current_thread(), FALSE);
		kprintf("strace: %d %#llx(%#llx, %#llx, %#llx, %#llx, %#llx, %#llx)\n", strace_pid(),
		    (unsigned long long)ss->rax, (unsigned long long)ss->rdi, (unsigned long long)ss->rsi,
		    (unsigned long long)ss->rdx, (unsigned long long)ss->r10, (unsigned long long)ss->r8,
		    (unsigned long long)ss->r9);
		if (su) {
			su->strace_no = ss->rax ? ss->rax : 1;
			uint64_t n2 = ss->rax & 0xffffff;
			su->strace_stat = (ss->rax >> 24) != 2 ? 0 : (n2 == 338 || n2 == 339 || n2 == 340) ? ss->rsi :
			    n2 == 470 ? ss->rdx : 0;
		}
		/* open 系のパス (64 バイトまで) と write の中身 (先頭の 240 バイト。syslogd が書く記録の 1 行が読める長さ) も出す */
		uint64_t no = ss->rax & 0xffffff;
		int at = no == 463 || no == 469 || no == 470 || no == 466 || no == 472 || no == 473; /* *at: パスは 2 つ目 */
		/* 216 open_dprotected_np、441 guarded_open_np、484 guarded_open_dprotected_np も open の仲間 */
		int pathcall = no == 5 || no == 398 || no == 33 || no == 338 || no == 340 || no == 59 || no == 220 ||
		    no == 136 || no == 137 || no == 12 || no == 216 || no == 441 || no == 484;
		if ((ss->rax >> 24) == 2 && no == 202) {
			/* sysctl: MIB の先頭 4 つ */
			int mib[4] = {0, 0, 0, 0};
			uint64_t nl = ss->rsi < 4 ? ss->rsi : 4;
			if (copyin(ss->rdi, mib, nl * sizeof(int)) == 0) {
				kprintf("strace: %d   mib %d.%d.%d.%d (%llu)\n", strace_pid(), mib[0], mib[1], mib[2], mib[3],
				    (unsigned long long)ss->rsi);
				/* 0.3 は sysctlbyname の名前引き (name2oid): 名前は newp (r8)、長さは newlen (r9) */
				if (mib[0] == 0 && mib[1] == 3) {
					char nm[64];
					size_t len = ss->r9 < sizeof(nm) - 1 ? (size_t)ss->r9 : sizeof(nm) - 1;
					if (copyin(ss->r8, nm, len) == 0) {
						nm[len] = 0;
						kprintf("strace: %d   name2oid \"%s\"\n", strace_pid(), nm);
					}
				}
			}
		}
		if ((ss->rax >> 24) == 2 && (pathcall || at || no == 4 || no == 397)) {
			char buf[248];
			size_t n = 0;
			if (no == 4 || no == 397) {
				size_t len = ss->rdx < 240 ? (size_t)ss->rdx : 240;
				if (copyin(ss->rsi, buf, len) == 0) {
					for (size_t i = 0; i < len; i++) {
						buf[i] = (buf[i] >= 0x20 && buf[i] < 0x7f) ? buf[i] : '.';
					}
					buf[len] = 0;
					kprintf("strace: %d   write \"%s\"\n", strace_pid(), buf);
				}
			} else {
				uint64_t path = at ? ss->rsi : ss->rdi;
				if (copyinstr(path, buf, 64, &n) == 0) {
					kprintf("strace: %d   path \"%s\"\n", strace_pid(), buf);
				}
			}
		}
	}
	if (ydk_align64k < 0) {
		int a64 = 0;
		(void)PE_parse_boot_argn("ydk_align64k", &a64, sizeof(a64));
		ydk_align64k = a64 > 0 ? 1 : 0;
	}
	switch (cls) {
	case SYSCALL_CLASS_UNIX:
		if (ydk_align64k > 0 && (ss->rax & 0xffffffu) == 197u && ss->rdi == 0 && (ss->r10 & 0x1000u) &&
		    !(ss->r10 & 0x10u) && ss->rsi >= 0x10000ull && ss->rsi <= 0x100000000ull) {
			vm_map_t map = current_map();
			if (map != VM_MAP_NULL) {
				int sl = upmap_slot_fast(vm_map_pmap(map));
				uint64_t cached = (sl >= 0 && upmap[sl].mmap_hint >= 0x100000000ull &&
				    (upmap[sl].mmap_hint & 0xffffull) == 0) ? upmap[sl].mmap_hint : 0;
				if (cached != 0) {
					/* 既知の 64KB 整列ヒントを vm_map ロック無しで直渡し (空きなら XNU が即採用、埋まっていれば通常探索へ) */
					ss->rdi = cached;
				} else {
					uint64_t rlen = (ss->rsi + PAGE_MASK) & ~(uint64_t)PAGE_MASK;
					uint64_t a = 0, hint = 0;
					vm_map_ilk_lock_shared(map);
					/* ASLR 下限より下にヒントを置くと XNU に無視されるため、4GB 以上の先頭領域の後ろから探す */
					vm_map_entry_t first = VM_MAP_ENTRY_NULL;
					(void)vm_map_lookup_or_next(map, (vm_map_address_t)0x100000000ull, &first);
					a = (first != VM_MAP_ENTRY_NULL && first != vm_map_to_entry(map)) ? first->vme_end : 0x100000000ull;
					for (int step = 0; step < 64 && a < 0x7FF800000000ull; step++) {
						uint64_t cand = (a + 0xffffull) & ~0xffffull;
						if (cand + rlen <= cand || cand + rlen > 0x7FF800000000ull) {
							break;
						}
						vm_map_entry_t nxt = VM_MAP_ENTRY_NULL;
						bool in = vm_map_lookup_or_next(map, (vm_map_address_t)cand, &nxt);
						if (!in && (nxt == vm_map_to_entry(map) || nxt->vme_start >= cand + rlen)) {
							hint = cand;
							break;
						}
						if (nxt == vm_map_to_entry(map) || nxt->vme_end <= a) {
							break;
						}
						a = nxt->vme_end;
					}
					vm_map_ilk_unlock_shared(map);
					if (hint != 0) {
						ss->rdi = hint;
						if (sl >= 0) {
							upmap[sl].mmap_hint = hint;
						}
					}
				}
			}
		}
		if (ydk_win_anon > 0) {
			ydk_win_anon_pre_unix(ss);
		}
		unix_syscall64(state);
	case SYSCALL_CLASS_MACH:
		if (ydk_align64k > 0 && (ss->rax & 0xffffffu) == 15u && ss->r10 == 0 && (ss->r8 & 1u) &&
		    ss->rdx >= 0x10000ull && (((ss->r8 >> 24) & 0xffu) != VM_MEMORY_STACK)) {
			ss->r10 = 0xffffull;
		} else if ((ss->rax & 0xffffffu) == 15u && (ss->r8 & 1u) && ((ss->r8 >> 24) & 0xffu) == 60u && ss->rdx >= 0x10000ull &&
		    ss->r10 < 0xffffull && (ss->r10 & (ss->r10 + 1)) == 0 && apblk_mode() > 0) {
			ss->r10 = 0xffffull; /* ydk_apblk: dyld の作業領域 (tag 60) は mask がページの大きさ - 1。64KB の境にそろえる */
		}
		if (ydk_win_anon > 0) {
			ydk_win_anon_pre_mach(ss);
		}
		mach_call_munger64(state);
	case SYSCALL_CLASS_MDEP:
		machdep_syscall64(state);
	case SYSCALL_CLASS_DIAG:
		if (diagCall64(state)) {
			thread_exception_return();
		}
		i386_exception(EXC_SYSCALL, 0x6000, 1);
		break;
	default:
		i386_exception(EXC_SYSCALL, ss->rax, 1);
		break;
	}
	thread_exception_return();
}

/*
 * %gs を使う命令のうち、トランポリンにできないもの (5 バイトより短いものなど) は、ホストの hostfs が先頭の 0x65 を
 * int3 に替えている (src/ydkd-xnu/gstramp.c の gs_int3_ok)。int3 のトラップ (rip は int3 の次 = 0x65 を除いた命令の
 * 先頭) で、その命令を「%gs の基点 = スレッドの TSD の基点 (pcb の cthread_self)」として真似る。真似られる形:
 * [REX] 8b / 89 / c7 / 3b / 39 と、メモリの operand (rip 相対は除く)。違えば 0 を返し、ふつうの int3 (SIGTRAP) にする
 */
static uint64_t *
ss_reg(x86_saved_state64_t *ss, int r)
{
	switch (r) {
	case 0: return &ss->rax;
	case 1: return &ss->rcx;
	case 2: return &ss->rdx;
	case 3: return &ss->rbx;
	case 4: return &ss->isf.rsp;
	case 5: return &ss->rbp;
	case 6: return &ss->rsi;
	case 7: return &ss->rdi;
	case 8: return &ss->r8;
	case 9: return &ss->r9;
	case 10: return &ss->r10;
	case 11: return &ss->r11;
	case 12: return &ss->r12;
	case 13: return &ss->r13;
	case 14: return &ss->r14;
	default: return &ss->r15;
	}
}

/*
 * sidt の真似 (src/ydkd-xnu/hostfs.c が sidt の先頭の 0x0F を int3 にした)。本物の XNU は CPU ごとに IDT の大きさを
 * 0x1000 + CPU の番号にしていて (osfmk/i386/mp_desc.c)、libdispatch などは sidt の大きさの下 12 ビットを CPU の番号
 * として CPU ごとの領域を引く。ユーザーの sidt は特権の要らない命令なので、そのままでは Windows の IDT (大きさ
 * 0xfff) を読み、CPU 4095 番として領域の外を読んで落ちる。int3 の次が 01 /1 (メモリの operand) なら、operand に
 * 大きさ (2 バイト) と番地 (8 バイト。本物の形の XNU の番地の見かけ) を書き、命令の次から続ける。1: 真似た
 */
static int
ydk_sidt_int3_emulate(x86_saved_state64_t *ss)
{
	uint8_t b[12];
	uint64_t at = ss->isf.rip; /* int3 の次 (元の 0F の次) */
	memset(b, 0, sizeof(b));
	for (int k = 0; k < (int)sizeof(b) && copyin(at + k, b + k, 1) == 0; k++) {
	}
	if (b[0] != 0x01 || (b[1] >> 6) == 3 || ((b[1] >> 3) & 7) != 1) {
		return 0;
	}
	int i = 1;
	uint8_t modrm = b[i++];
	int mod = modrm >> 6, rm = modrm & 7;
	uint64_t ea = 0;
	int disp_size = mod == 1 ? 1 : mod == 2 ? 4 : 0;
	if (rm == 4) {
		uint8_t sib = b[i++];
		int scale = sib >> 6, idx = (sib >> 3) & 7, base = sib & 7;
		if (idx != 4) {
			ea += *ss_reg(ss, idx) << scale;
		}
		if (base == 5 && mod == 0) {
			disp_size = 4;
		} else {
			ea += *ss_reg(ss, base);
		}
	} else if (rm == 5 && mod == 0) {
		int32_t d32;
		memcpy(&d32, b + i, 4);
		i += 4;
		ea = at + (uint64_t)i + (uint64_t)(int64_t)d32; /* rip 相対 (次の命令の番地から) */
		disp_size = 0;
	} else {
		ea += *ss_reg(ss, rm);
	}
	if (disp_size == 1) {
		ea += (uint64_t)(int64_t)(int8_t)b[i];
	} else if (disp_size == 4) {
		int32_t d32;
		memcpy(&d32, b + i, 4);
		ea += (uint64_t)(int64_t)d32;
	}
	i += disp_size;
	struct __attribute__((packed)) {
		uint16_t limit;
		uint64_t base;
	} idtr = {(uint16_t)(0x1000 + (cpu_number() & 0xfff)), 0xffffff8000100000ULL};
	if (copyout(&idtr, ea, sizeof(idtr)) != 0) {
		return 0; /* 書けない: int3 として扱う (SIGTRAP) */
	}
	ss->isf.rip = at + (uint64_t)i;
	return 1;
}

/* a - b の算術のフラグ (cmp) を rflags に */
static void
cmp_flags(x86_saved_state64_t *ss, uint64_t a, uint64_t b, int size)
{
	uint64_t mask = size == 8 ? ~0ULL : 0xffffffffULL;
	unsigned sh = size == 8 ? 63 : 31;
	a &= mask;
	b &= mask;
	uint64_t r = (a - b) & mask;
	uint64_t f = ss->isf.rflags & ~(uint64_t)(EFL_CF | EFL_PF | EFL_AF | EFL_ZF | EFL_SF | EFL_OF);
	if (a < b) {
		f |= EFL_CF;
	}
	if (!__builtin_parity((unsigned)(r & 0xff))) {
		f |= EFL_PF;
	}
	if (((a ^ b ^ r) >> 4) & 1) {
		f |= EFL_AF;
	}
	if (r == 0) {
		f |= EFL_ZF;
	}
	if ((r >> sh) & 1) {
		f |= EFL_SF;
	}
	if ((((a ^ b) & (a ^ r)) >> sh) & 1) {
		f |= EFL_OF;
	}
	ss->isf.rflags = f;
}

static int
ydk_gs_int3_emulate(thread_t th, x86_saved_state64_t *ss)
{
	uint8_t b[15];
	uint64_t at = ss->isf.rip; /* int3 の次 */
	if (copyin(at, b, sizeof(b)) != 0) {
		/* ページの終わりに掛かるとき: 読めるだけ */
		memset(b, 0, sizeof(b));
		for (int k = 0; k < 15 && copyin(at + k, b + k, 1) == 0; k++) {
		}
	}
	int i = 0;
	uint8_t rex = 0;
	if ((b[i] & 0xf0) == 0x40) {
		rex = b[i++];
	}
	uint8_t op = b[i++];
	if (op != 0x8b && op != 0x89 && op != 0xc7 && op != 0x3b && op != 0x39) {
		return 0;
	}
	uint8_t modrm = b[i++];
	int mod = modrm >> 6, reg = ((modrm >> 3) & 7) | ((rex & 4) ? 8 : 0), rm = modrm & 7;
	if (mod == 3 || (op == 0xc7 && ((modrm >> 3) & 7))) {
		return 0;
	}
	uint64_t ea = 0;
	int disp_size = mod == 1 ? 1 : mod == 2 ? 4 : 0;
	if (rm == 4) {
		uint8_t sib = b[i++];
		int scale = sib >> 6, idx = ((sib >> 3) & 7) | ((rex & 2) ? 8 : 0), base = sib & 7;
		if (idx != 4) {
			ea += *ss_reg(ss, idx) << scale;
		}
		if (base == 5 && mod == 0) {
			disp_size = 4;
		} else {
			ea += *ss_reg(ss, base | ((rex & 1) ? 8 : 0));
		}
	} else if (rm == 5 && mod == 0) {
		return 0; /* rip 相対 */
	} else {
		ea += *ss_reg(ss, rm | ((rex & 1) ? 8 : 0));
	}
	if (disp_size == 1) {
		ea += (uint64_t)(int64_t)(int8_t)b[i];
	} else if (disp_size == 4) {
		int32_t d;
		memcpy(&d, b + i, 4);
		ea += (uint64_t)(int64_t)d;
	}
	i += disp_size;
	int size = (rex & 8) ? 8 : 4;
	uint64_t addr = THREAD_TO_PCB(th)->cthread_self + ea;
	uint64_t v = 0, imm = 0;
	if (op == 0xc7) {
		int32_t d;
		memcpy(&d, b + i, 4);
		imm = (uint64_t)(int64_t)d;
		i += 4;
	}
	if (i > 15) {
		return 0;
	}
	int err = 0;
	switch (op) {
	case 0x8b:
		err = copyin(addr, &v, (vm_size_t)size);
		if (!err) {
			*ss_reg(ss, reg) = v; /* 32 ビットは上を 0 に */
		}
		break;
	case 0x89:
		v = *ss_reg(ss, reg);
		err = copyout(&v, addr, (vm_size_t)size);
		break;
	case 0xc7:
		err = copyout(&imm, addr, (vm_size_t)size);
		break;
	case 0x3b: /* cmp mem, reg: reg - mem */
		err = copyin(addr, &v, (vm_size_t)size);
		if (!err) {
			cmp_flags(ss, *ss_reg(ss, reg), v, size);
		}
		break;
	case 0x39: /* cmp reg, mem: mem - reg */
		err = copyin(addr, &v, (vm_size_t)size);
		if (!err) {
			cmp_flags(ss, v, *ss_reg(ss, reg), size);
		}
		break;
	}
	if (err) {
		return 0; /* 読めない / 書けない: ふつうの int3 のまま (SIGTRAP。トランポリンでも同じ番地で落ちる) */
	}
	ss->isf.rip = at + (uint64_t)i;
	if (strace_on()) {
		kprintf("strace: %d gs int3 emulated at %#llx (op %#x, ea %#llx) tid %#llx base %#llx v %#llx reg %d=%#llx\n",
		    strace_pid(), (unsigned long long)(at - 1), op, (unsigned long long)ea,
		    (unsigned long long)thread_tid(th), (unsigned long long)THREAD_TO_PCB(th)->cthread_self,
		    (unsigned long long)v, reg, (unsigned long long)*ss_reg(ss, reg));
	}
	return 1;
}

/* ホストのレジスタの形 (Windows の CONTEXT の順) から、スレッドの保存された状態へ */
static void
regs_to_ss(x86_saved_state64_t *ss, const struct ydk_uregs *r)
{
	ss->isf._pad = 0; /* 全部を書くので、後で取る印 (YDK_PCB_LAZY) も外す */
	ss->rax = r->gpr[0];
	ss->rcx = r->gpr[1];
	ss->rdx = r->gpr[2];
	ss->rbx = r->gpr[3];
	ss->isf.rsp = r->gpr[4];
	ss->rbp = r->gpr[5];
	ss->rsi = r->gpr[6];
	ss->rdi = r->gpr[7];
	ss->r8 = r->gpr[8];
	ss->r9 = r->gpr[9];
	ss->r10 = r->gpr[10];
	ss->r11 = r->gpr[11];
	ss->r12 = r->gpr[12];
	ss->r13 = r->gpr[13];
	ss->r14 = r->gpr[14];
	ss->r15 = r->gpr[15];
	ss->isf.rip = r->rip;
	ss->isf.rflags = r->rflags;
	ss->isf.cs = USER64_CS;
	ss->isf.ss = USER_DS;
}

static void
ydk_user_continue(void *param, wait_result_t wr)
{
	(void)param;
	kt_step(6);
	thread_t th = current_thread();
	struct ydk_uthread *u = ut_get(th, FALSE);
	x86_saved_state_t *state = th->machine.iss; /* USER_STATE() を通さない (後で取る印を見て埋めないように) */
	x86_saved_state64_t *ss = saved_state64(state);

	/* ydk_kspin_adapt=1: urun から、このトラップが届いて走り出すまでの間隔をならして覚える (ydk_user_spin_take が使う) */
	if (u != NULL && u->ks_t_run != 0 && u->pending) {
		uint64_t gap = ydk_rdtsc() - u->ks_t_run;
		u->ks_t_run = 0;
		u->ks_gap = u->ks_gap ? (3 * u->ks_gap + gap) / 4 : gap;
	}

	if (u != NULL && u->utid && !u->pending) {
		/*
		 * ユーザーのモードの間に待ちが中断された (thread_abort: シグナル、終わらせる、止める)。ホストのスレッドを
		 * その場で止めて今のレジスタを保存した状態にし、AST を処理させる (シグナルのフレームはそのレジスタから
		 * 作られる。戻るときの urun が、止めたスレッドをそのまま続ける)。トラップを渡す途中なら、届くまで待つ
		 */
		struct ydk_uregs r;
		int32_t st = ydk_host->ustop(u->upid, u->utid, &r);
		if (st == 1) {
			u->ev.kind = 0; /* 止めた所から続ける (前の syscall の rip と比べない) */
			regs_to_ss(ss, &r);
			thread_exception_return();
		}
		if (st == 0) {
			/*
			 * 先に待ちに入ってから pending を見る (ほかの CPU の ydk_user_poll が、見た後で pending を立てて起こすと
			 * 取りこぼすため)。もう届いていれば待ちを取り消す
			 */
			assert_wait((event_t)u, ydk_user_wait_flags(THREAD_UNINT));
			if (!__atomic_load_n(&u->pending, __ATOMIC_ACQUIRE)) {
				thread_block(ydk_user_continue);
				/* NOTREACHED */
			}
			clear_wait(current_thread(), THREAD_AWAKENED);
		}
	}
	if (u == NULL || !u->pending) {
		/* ホストのスレッドが無い、または止められない: ホストのスレッドを捨て、AST を処理させる */
		if (u != NULL && u->utid) {
			ut_drop_host(u);
		}
		thread_exception_return();
	}
	(void)wr;
	u->pending = 0;
	u->rs_from = 0;
	const struct ydk_uevent *ev = &u->ev;
	if (ev->kind == YDK_UEV_FAULT && ev->code == YDK_UEV_LAZY) {
		/* レジスタを後で取るフォルト (上の lazy_*): rip だけを書き、ほかは前のまま。印を付ける */
		ss->isf.rip = ev->regs.rip;
		ss->isf.cs = USER64_CS;
		ss->isf.ss = USER_DS;
		u->lazy_rip = ev->regs.rip;
		__atomic_store_n(&ss->isf._pad, YDK_PCB_LAZY, __ATOMIC_RELEASE);
		__atomic_fetch_add(&lazy_faults, 1, __ATOMIC_RELAXED);
	} else {
		regs_to_ss(ss, &ev->regs);
	}

	tl_note(ev->kind == YDK_UEV_SYSCALL ? 'S' : ev->kind == YDK_UEV_FAULT ? 'F' : 'E',
	    ev->kind == YDK_UEV_SYSCALL ? ev->regs.gpr[0] : ev->kind == YDK_UEV_FAULT ? ev->addr : ev->code,
	    ev->kind == YDK_UEV_FAULT ? ev->err : 0);
	switch (ev->kind) {
	case YDK_UEV_SYSCALL:
		u->lazy_last_va = 0;
		ss->isf.trapno = 0;
		kt_step(0);
		pp_snapshot(u, th); /* ydk_protfault=1: VM_PROT_COPY の mach_vm_protect の前の PTE を控える */
		ydk_syscall(state);
	case YDK_UEV_FAULT:
		if (ev->code == 0x80000001u) {
			/* VEH PAGE_GUARD スタッククッション tripwire: XNU の例外は起こさず戻りループで次の 64KB を先置きする */
			u->lazy_last_va = 0;
			break;
		}
		ss->isf.trapno = T_PAGE_FAULT;
		ss->isf.err = ev->err;
		ss->cr2 = ev->addr;
		if (strace_on()) {
			kprintf("strace: %d fault %#llx at rip %#llx err %#llx\n", strace_pid(), (unsigned long long)ev->addr,
			    (unsigned long long)ev->regs.rip, (unsigned long long)ev->err);
		}
		/* 全部のフォルトを出すのは 2 の時だけ (3 は例外の詳しい記録だけ。前は 3 でも全部を出し、起動が遅く記録が 160 MB を超えた) */
		if (uexc_level() == 2 || (uexc_level() != 2 && uexc_level() >= 1 && uexc_fault_bad(ev->addr, ev->err))) {
			uexc_log("fault", (unsigned)ev->err, ev->regs.rip, ev->addr);
		}
		if (ydk_shadow_fault(vm_map_pmap(current_thread()->map), ev->addr)) {
			/* 共有キャッシュの影の単位を今置いた (shadow_ydk.c の遅延の置き): XNU を通さずに戻ってもう一度触る */
			u->lazy_last_va = 0;
			break;
		}
		if (ydk_lazy_sync > 0 && ev->addr >= YDK_USER_HOST_MIN && ev->addr < YDK_USER_MAX) {
			/*
			 * ydk_lazy_sync=1/2: 初回一括同期を飛ばした pmap で、XNU の pmap には既に要求権限を満たす valid な PTE が
			 * あるなら、XNU の vm_fault を通さずに ydkproc へ同期して即戻る (直前と同じ (page, err) なら無限ループ防止で
			 * 通常の user_trap へ落とす)
			 */
			uint64_t pg = ev->addr & ~(uint64_t)PAGE_MASK;
			if (!(u->lazy_last_va == pg && u->lazy_last_err == ev->err)) {
				pmap_t pm = vm_map_pmap(current_thread()->map);
				int sl = upmap_slot_of(pm);
				if (sl >= 0 && upmap[sl].lazy_synced && upmap[sl].upid > 0 && !upmap[sl].dying) {
					int32_t lupid = upmap[sl].upid;
					int hit = 0;
					uint64_t nput = 0;
					ydk_pmap_sync_lock(pm);
					pt_entry_t *pte = pmap_pte(pm, pg);
					if (pte != NULL && (*pte & INTEL_PTE_VALID) &&
					    (!(ev->err & T_PF_WRITE) || (*pte & INTEL_PTE_WRITE)) &&
					    (!(ev->err & T_PF_EXECUTE) || !(*pte & INTEL_PTE_NX))) {
						uint64_t lo = ydk_lazy_sync >= 2 ? (pg & ~0xffffULL) : pg;
						uint64_t hi = ydk_lazy_sync >= 2 ? (lo + 0x10000ULL) : (pg + PAGE_SIZE);
						if (lo < YDK_USER_HOST_MIN) {
							lo = YDK_USER_HOST_MIN;
						}
						nput = user_sync_range(pm, lupid, lo, hi, 1);
						hit = (nput > 0);
					}
					ydk_pmap_sync_unlock(pm);
					if (hit) {
						u->lazy_last_va = pg;
						u->lazy_last_err = ev->err;
						__atomic_fetch_add(&lazy_sync_hits, 1, __ATOMIC_RELAXED);
						__atomic_fetch_add(&lazy_sync_pages, nput, __ATOMIC_RELAXED);
						break;
					}
				}
			}
			u->lazy_last_va = 0;
		}
		if (ydk_win_anon_fault(vm_map_pmap(current_thread()->map), current_thread()->map, ev->addr, ev->err)) {
			break;
		}
		{
			int fcls = fault_classify(current_thread()->map, ev->addr, ev->err);
			tl_note('f', ev->addr, (uint64_t)fcls); /* 0 PTE なし、1 PTE があり権限も足りる、2 権限が足りない */
			struct ydk_uthread *fu = ut_get(current_thread(), FALSE);
			fs_enter(fu, current_thread());
			ydk_replay_note(vm_map_pmap(current_thread()->map), ev->addr, ev->err);
			forkcow_note(fu, ev->addr, ev->err);
			ap_note(fu, vm_map_pmap(current_thread()->map), ev->addr, fcls);
			if (fu != NULL) {
				fu->ct_pre = ct_pre_trap(fu, current_thread()->map, ev->addr, ev->err, fcls);
			}
			/* Phase 1a (ydk_sptab=1、dry-run): shared page table で答えられたかを数える (shadow_ydk.c。map の挙動は変えない) */
			struct ydk_sp_tok sp_tok;
			uint64_t sp_va = ev->addr, sp_t0 = 0, sp_u0 = 0, sp_c0 = 0;
			int sp_cpu = -1;
			int sp_on = ydk_sptab_pre(vm_map_pmap(current_thread()->map), sp_va, ev->err, &sp_tok);
			if (sp_on) {
				sp_cpu = cpu_number();
				sp_u0 = sp_cpu < MAX_CPUS ? __atomic_load_n(&sp_umap_ns_cpu[sp_cpu], __ATOMIC_RELAXED) : 0;
				sp_c0 = sp_cpu < MAX_CPUS ? __atomic_load_n(&sp_umap_n_cpu[sp_cpu], __ATOMIC_RELAXED) : 0;
				sp_t0 = mach_absolute_time();
			}
			user_trap(state);
			if (sp_on) {
				uint64_t ns = 0;
				absolutetime_to_nanoseconds(mach_absolute_time() - sp_t0, &ns);
				int same_cpu = sp_cpu < MAX_CPUS && cpu_number() == sp_cpu;
				uint64_t un = same_cpu ? __atomic_load_n(&sp_umap_ns_cpu[sp_cpu], __ATOMIC_RELAXED) - sp_u0 : 0;
				uint64_t uc = same_cpu ? __atomic_load_n(&sp_umap_n_cpu[sp_cpu], __ATOMIC_RELAXED) - sp_c0 : 0;
				ydk_sptab_post(vm_map_pmap(current_thread()->map), current_thread()->map, sp_va, &sp_tok, ns, un, uc, same_cpu);
			}
			fs_leave(fu);
			fault_around(ut_get(current_thread(), FALSE), current_thread()->map, ev->addr, ev->err, fcls);
			if (fu != NULL && fu->ct_pre > 0) {
				/* fault_around が早く戻った: 席を終える (使い残しを返し、止めていた同期を流す) */
				ct_end(fu->ct_pre - 1);
				fu->ct_pre = 0;
			}
		}
		break;
	default:
		if (strace_on()) {
			kprintf("strace: %d exception %u at rip %#llx\n", strace_pid(), ev->code, (unsigned long long)ev->regs.rip);
		} else if (ev->code == T_INVALID_OPCODE) {
			/* 不正な命令 (SIGILL。ud2 の assert など) は strace なしでも 1 行出す (launchd が稀に落ちる件を追うため) */
			kprintf("ydk: pid %d invalid opcode at rip %#llx rsp %#llx rax %#llx rdi %#llx rbx %#llx\n", strace_pid(),
			    (unsigned long long)ev->regs.rip, (unsigned long long)ev->regs.gpr[4], (unsigned long long)ev->regs.gpr[0],
			    (unsigned long long)ev->regs.gpr[7], (unsigned long long)ev->regs.gpr[3]);
			/*
			 * libdispatch の DISPATCH_CLIENT_CRASH は ud2 の直前にメッセージ (asprintf した文字列) の番地を rbx に持つ
			 * (12-09。iPad の SpringBoard の dispatch_assert_queue。todo の sbassert)。文字なら出す
			 */
			uexc_ascii("rbx の先", ev->regs.gpr[3], 160);
		}
		if (ev->code == T_INT3 && !ydk_dbg_site(ev->upid, ev->regs.rip - 1) &&
		    (ydk_sidt_int3_emulate(ss) || ydk_gs_int3_emulate(current_thread(), ss))) {
			break;
		}
		if (uexc_level() >= 1) {
			uexc_log("exception", ev->code, ev->regs.rip, ev->addr);
			/* 例外 (#GP など) はレジスタも出す (壊れた番地を呼んだ時に、どの値かを見るため) */
			const uint64_t *g = ev->regs.gpr;
			kprintf("uexc:   rax %#llx rcx %#llx rdx %#llx rbx %#llx rsp %#llx rbp %#llx rsi %#llx rdi %#llx\n",
			    (unsigned long long)g[0], (unsigned long long)g[1], (unsigned long long)g[2], (unsigned long long)g[3],
			    (unsigned long long)g[4], (unsigned long long)g[5], (unsigned long long)g[6], (unsigned long long)g[7]);
			kprintf("uexc:   r8 %#llx r9 %#llx r10 %#llx r11 %#llx r12 %#llx r13 %#llx r14 %#llx r15 %#llx\n",
			    (unsigned long long)g[8], (unsigned long long)g[9], (unsigned long long)g[10], (unsigned long long)g[11],
			    (unsigned long long)g[12], (unsigned long long)g[13], (unsigned long long)g[14], (unsigned long long)g[15]);
			/* ydk_uexc=3: r12 の先 0x48 バイトと、rbp の鎖 (戻り番地) も出す (巻き戻しの途中で落ちた時に、どの枠かを見るため) */
			if (uexc_level() >= 3) {
				uexc_region(ev->regs.rip);
				{
					/* rip の前 0x30 バイトのコード (書き換えが当たっているか) と、TSD の基点と [基点+0xa0] (dispatch の今のキュー) */
					uint8_t cb[0x40];
					if (copyin((user_addr_t)(ev->regs.rip - 0x30), cb, sizeof(cb)) == 0) {
						for (int k = 0; k < 0x40; k += 16) {
							kprintf("uexc:   code %#llx: %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x\n",
							    (unsigned long long)(ev->regs.rip - 0x30 + k), cb[k], cb[k + 1], cb[k + 2], cb[k + 3], cb[k + 4],
							    cb[k + 5], cb[k + 6], cb[k + 7], cb[k + 8], cb[k + 9], cb[k + 10], cb[k + 11], cb[k + 12],
							    cb[k + 13], cb[k + 14], cb[k + 15]);
						}
					}
					uint64_t tsd = THREAD_TO_PCB(current_thread())->cthread_self, t[24];
					kprintf("uexc:   tsd %#llx\n", (unsigned long long)tsd);
					if (copyin((user_addr_t)tsd, t, sizeof(t)) == 0) {
						for (int k = 0; k < 24; k += 6) {
							kprintf("uexc:   tsd[%d] %#llx %#llx %#llx %#llx %#llx %#llx\n", k, (unsigned long long)t[k],
							    (unsigned long long)t[k + 1], (unsigned long long)t[k + 2], (unsigned long long)t[k + 3],
							    (unsigned long long)t[k + 4], (unsigned long long)t[k + 5]);
						}
					}
				}
				uint64_t w[9];
				if (copyin((user_addr_t)g[12], w, sizeof(w)) == 0) {
					kprintf("uexc:   [r12] %#llx %#llx %#llx %#llx %#llx %#llx %#llx %#llx %#llx\n",
					    (unsigned long long)w[0], (unsigned long long)w[1], (unsigned long long)w[2], (unsigned long long)w[3],
					    (unsigned long long)w[4], (unsigned long long)w[5], (unsigned long long)w[6], (unsigned long long)w[7],
					    (unsigned long long)w[8]);
				}
				uint64_t fp = g[5];
				for (int d = 0; d < 24 && fp; d++) {
					uint64_t fr[2];
					if (copyin((user_addr_t)fp, fr, sizeof(fr)) != 0) {
						break;
					}
					kprintf("uexc:   frame %d fp %#llx ret %#llx\n", d, (unsigned long long)fp, (unsigned long long)fr[1]);
					uexc_region(fr[1]);
					if (fr[0] <= fp) {
						break;
					}
					fp = fr[0];
				}
				/* rdx が C++ の例外の種類 ("CLNGC++\0") なら、rbx は _Unwind_Exception (巻き戻しの途中で落ちた) */
				if (g[2] == 0x434c4e47432b2b00ULL) {
					uexc_objc_exc(g[3]);
				}
			}
		}
		ss->isf.trapno = ev->code;
		ss->isf.err = 0;
		user_trap(state);
		break;
	}
	thread_exception_return();
}

/*
 * idle_ydk.c から (割り込みの文脈): ydkproc から届いたトラップを受け取り、そのスレッドを起こす。mailbox の数が
 * 変わっていなければ何もしない
 */
int ydk_user_pending(void);
int
ydk_user_pending(void)
{
	volatile int32_t *mb = ydk_host->umailbox;
	if (mb == NULL) {
		return 0;
	}
	if (force_poll) {
		return 1;
	}
	int32_t c = *mb, s = mailbox_seen;
	if (c == s) {
		return 0;
	}
	/*
	 * 起動の引数 ydk_pollclaim=1 (12-13、todo の simcpu): 数の変化を見た CPU が全部 upoll しに行かないように、mailbox_seen を
	 * cmpxchg で進めた CPU だけが受け取る (呼び手の ydk_timer_check は、取ったら必ず ydk_user_poll を呼ぶ)。ydk_user_poll は
	 * 待ちを全部受け取るので、取った後に届いた分は次の変化で次の CPU が取る
	 */
	static int pollclaim = -1;
	if (pollclaim < 0) {
		int v = 0;
		(void)PE_parse_boot_argn("ydk_pollclaim", &v, sizeof(v));
		pollclaim = v;
	}
	if (pollclaim <= 0 || ydk_host->ncpus <= 1) {
		return 1;
	}
	return __atomic_compare_exchange_n(&mailbox_seen, &s, c, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED);
}

/* idle_ydk.c の ydk_cpu_halt から、眠る前に。upoll を呼ばせる (took_since_poll) なら 1 */
int ydk_user_before_halt(void);
int
ydk_user_before_halt(void)
{
	if (took_since_poll) {
		force_poll = true;
		return 1;
	}
	return 0;
}

void ydk_user_poll(void);
void
ydk_user_poll(void)
{
	volatile int32_t *mb = ydk_host->umailbox;
	if (mb == NULL) {
		return;
	}
	mailbox_seen = *mb;
	took_since_poll = force_poll = false;
	struct ydk_uevent ev;
	while (ydk_host->upoll(&ev)) {
		struct ydk_uthread *u = ut_find(ev.upid, ev.utid);
		if (u == NULL) {
			kprintf("ydk: trap from an unknown user thread %d/%d (kind %u rip %#llx)\n", ev.upid, ev.utid, ev.kind,
			    (unsigned long long)ev.regs.rip);
			continue;
		}
		u->ev = ev;
		u->pending = 1;
		thread_wakeup((event_t)u);
	}
}

/*
 * 起動の引数 ydk_exit_delay=µs: ydk_thread_destroyed でホストのスレッドを返した後、帳簿を外す (th を NULL にする) 前に
 * その時間だけ空回りする (internal/design/stalls.md の A の窓を広げる試し。0 か無ければしない)。直す前はこれで新しい
 * スレッドのトラップが古い帳簿に入って止まった
 */
static uint32_t ydk_exit_delay = UINT32_MAX, ydk_exit_delay_every = 1, exit_delay_n;

static void
exit_delay(void)
{
	if (ydk_exit_delay == UINT32_MAX) {
		/* ydk_exit_delay_every=N: N 回に 1 回だけ (毎回だと消すのが作るのに追いつかず、枠 64 個が尽きる) */
		uint32_t v = 0, e = 1;
		(void)PE_parse_boot_argn("ydk_exit_delay_every", &e, sizeof(e));
		ydk_exit_delay_every = e ? e : 1;
		(void)PE_parse_boot_argn("ydk_exit_delay", &v, sizeof(v));
		ydk_exit_delay = v;
	}
	if (ydk_exit_delay && __atomic_fetch_add(&exit_delay_n, 1, __ATOMIC_RELAXED) % ydk_exit_delay_every == 0) {
		uint64_t t0 = mach_absolute_time();
		while (mach_absolute_time() - t0 < (uint64_t)ydk_exit_delay * 1000) {
			__builtin_ia32_pause();
		}
	}
}

/*
 * パッチ 0026 のフック (thread_set_apc_ast。thread_hold = thread_suspend / task_suspend と terminate。thread の錠の外、
 * thread の mutex は持っている): ほかのスレッドに AST_APC が置かれた。そのスレッドがユーザーのモードの待ち
 * (ydkproc でコードが走っている) なら起こす。起きたスレッドは ydk_user_continue で pending が無いのを見て ustop し
 * (レジスタを PCB に取る)、AST で止まる。thread_suspend の thread_wait はそれを待つので、後の thread_get_state は本物の
 * レジスタを読む (前は止めたつもりのスレッドが走り続け、古いトラップのレジスタが読まれた。保守的な GC が見る)。
 * 空回りの間 (待っていない) は、待ちに入る所で AST_APC を見る
 */
void ydk_thread_ast_remote(thread_t thread);
void
ydk_thread_ast_remote(thread_t thread)
{
	struct ydk_uthread *u = ut_get(thread, FALSE);
	if (u == NULL || u->utid <= 0 || __atomic_load_n(&u->pending, __ATOMIC_ACQUIRE)) {
		return;
	}
	/* その事象で待っている時だけ起こす (カーネルの中の別の待ちは起こさない) */
	(void)thread_wakeup_thread((event_t)u, thread);
	__atomic_fetch_add(&ast_remote_wakes, 1, __ATOMIC_RELAXED);
}

/* パッチ 0005 のフック: スレッドが消える (ホストのスレッドを終わらせる) */
void ydk_thread_destroyed(thread_t thread);
void
ydk_thread_destroyed(thread_t thread)
{
	ct_release_thread(thread, "スレッドが消えた");
	struct ydk_uthread *u = ut_get(thread, FALSE);
	if (u == NULL) {
		return;
	}
	u->ct_pre = 0;
	ut_drop_host(u);
	exit_delay();
	/* 空きの帳簿は utid が 0 (ut_get が取ってから初めの値を書くまでの間も ut_find が一致しないように) */
	int idx = (int)(u - uthread);
	__atomic_store_n(&ut_th[idx], NULL, __ATOMIC_RELEASE);
	__atomic_store_n(&u->th, NULL, __ATOMIC_RELEASE);
	__atomic_store_n(&ut_free_hint, idx, __ATOMIC_RELAXED);
}

/* パッチ 0005 のフック: pmap が消える (ydkproc を終わらせる) */
void ydk_pmap_destroyed(pmap_t pmap);
void
ydk_pmap_destroyed(pmap_t pmap)
{
	ydk_shadow_pmap_destroyed(pmap);
	for (int i = 0; i < MAX_UPMAP; i++) {
		if (upmap[i].pmap == pmap) {
			int32_t upid = upmap[i].upid;
			struct ydk_wa_tab *wt;
			ydk_pmap_sync_lock(pmap);
			wt = upmap[i].wa;
			upmap[i].wa = NULL;
			upmap[i].pmap = NULL;
			upmap[i].upid = 0;
			upmap[i].init_done = 0;
			upmap[i].lazy_synced = 0;
			upmap[i].has_wanon = 0;
			upmap[i].has_wspill = 0;
			upmap[i].mat_busy = 0;
			upmap[i].is_veh = 0;
			ydk_pmap_sync_unlock(pmap);
			if (wt != NULL) {
				kfree_data(wt, sizeof(*wt));
			}
			int hi = __atomic_load_n(&uthread_hi, __ATOMIC_ACQUIRE);
			for (int t = 0; t < hi; t++) {
				if (uthread[t].th && uthread[t].upid == upid) {
					uthread[t].upid = uthread[t].utid = 0;
				}
			}
			ydk_dbgs_forget(upid);
			ydk_host->uproc_destroy(upid);
			return;
		}
	}
}
