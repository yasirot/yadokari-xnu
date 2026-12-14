/*
 * SPDX-License-Identifier: MIT
 *
 * yadokari-xnu の arch 層: band (起動の引数 ydk_band=1。internal/design/shared-translation.md の 3.3)。
 *
 * macOS の共有キャッシュは Cryptex の中で圧縮されていて、Windows がファイルとして直に map できない。そこで XNU が page-in する時に、
 * そのページを物理番地の決まった所 (band) に置き、ホスト (src/ydkd-xnu/shadow.c) が、16 ページとも揃った 64KB の粒を、ゲストの
 * 物理メモリのセクションのビューで ydkproc に置く。影のファイル (書き換え済みの写し) が要らない。
 *
 * - 置き場: band の共有キャッシュの番号が初めて来た時に、裏のスレッドが cpm_allocate で 64MB の続いた物理ページを ydk_band_mb
 *   (既定 3072) まで取る。mapping の 512KB の単位ごとに、初めて page-in が来た時に割り当てる (ビューは単位の中で続く。続けて割り当てた
 *   単位どうしは物理番地でも続くことが多い。ホストは粒の物理番地が続かない所でビューを分ける)
 * - page-in (パッチ 0040 の vm_object_upl_request の口): 共有キャッシュの組のファイル (dscfill_ydk.c が参照を持つ vnode) の
 *   object なら、その位置の band のページを渡す (パッチ 0027 の口で vm_page_grab_finalize を通す)。band の 1 ページは 1 度だけ渡す
 * - 解放 (パッチ 0040 の vm_page_free_queue_enter_list の口): band のページは空きの列に戻さない。中身 (ファイルの中身) はそのまま
 *   残り、ホストのビューから見え続ける。その位置がまた page-in される時は、ふつうのページを使う (渡し直すと読み直しの途中の中身が
 *   ビューに見えるかもしれない)
 * - 揃った印: arch 層が PTE をホストに写す時 (user_ydk.c の umap) に、band のページなら印を付ける (XNU が PTE を置いたページは
 *   読み終わっている)
 * - 書き換え (パッチ 0009) のあるページの粒は、ホストがビューにしない (ホストの書き換えの表で決める)
 */
#include <stdint.h>
#include <kern/kalloc.h>
#include <kern/locks.h>
#include <kern/thread.h>
#include <kern/sched_prim.h>
#include <kern/misc_protos.h>
#include <vm/vm_object_internal.h>
#include <vm/vm_page_internal.h>
#include <vm/cpm_internal.h>
#include <vm/memory_object_internal.h>
#include <pexpert/pexpert.h>
#include <ydk_xnu/host.h>
#include <ydk_xnu/window.h>

extern const struct ydk_host_ops *ydk_host;
struct vnode;
extern memory_object_control_t ubc_getobject(struct vnode *, int);
extern vm_page_t ydk_page_grab_give(vm_page_t m, int options);

volatile int ydk_band_active; /* パッチ 0040 が読む */

#define BAND_CHUNK_SHIFT 26 /* 64MB (ydkd-xnu の物理メモリのセクションの大きさと同じ) */
#define BAND_CHUNK_PAGES (1u << (BAND_CHUNK_SHIFT - PAGE_SHIFT))
#define BAND_UNIT_SHIFT 19 /* 512KB (2MB では単位の中の 3 割しか使わず、3 GB の置き場が尽きかけた。12-11) */
#define BAND_UPC (1u << (BAND_CHUNK_SHIFT - BAND_UNIT_SHIFT))
#define BAND_GPU (1u << (BAND_UNIT_SHIFT - YDK_SHADOW_GRAN_SHIFT)) /* 単位の中の 64KB の粒の数 */
#define BAND_MAX_CHUNKS 256
#define BAND_PA_SLOTS 4096 /* 物理番地の 64MB ごと (256GB まで) */
#define BAND_MAX_SIDS 8
#define BAND_MAX_FILES 64

static int band_onv = -1;
static uint32_t band_mb = 3072;
static uint64_t chunk_pa[BAND_MAX_CHUNKS];
static vm_page_t *chunk_pages[BAND_MAX_CHUNKS];
static volatile uint32_t nchunks;
static uint16_t chunk_of_pa[BAND_PA_SLOTS]; /* 物理番地 >> 26 → chunk + 1 */
static volatile uint32_t next_unit;
static uint32_t unit_owner[BAND_MAX_CHUNKS * BAND_UPC]; /* (sid の番号 + 1) << 24 | mapping << 16 | 単位 */
static int pool_started;

static struct {
	volatile int on;
	const struct ydk_shadow_desc *d;
	uint64_t *gpa;
	uint16_t *valid;
	uint16_t *taken;
	uint64_t maps[2 * YDK_SHADOW_MAXMAPS]; /* mapping ごとのファイルの番号とその中の位置 (ホストが書く) */
	uint64_t *unit_pa[YDK_SHADOW_MAXMAPS];
} bs[BAND_MAX_SIDS];

static struct {
	vm_object_t obj;
	uint32_t slot;
} bfile[BAND_MAX_FILES];
static volatile int nbfile;

static uint64_t st_handed, st_taken, st_nopool, st_retired, st_valid, st_give_fail, st_noobj;

/*
 * 実行ファイル用連続物理帯 (eband。12-14):
 * /usr/lib/dyld や主要バイナリ (<= 2MB) の page-in を 8MB 連続物理プールからファイル位置順に配る。
 * ASLR で 4KB 単位にスライドしても内部の 64KB 塊がすべて物理連続になり、file_replay の umap と
 * dyld 切替後の munmap が 75 回の 4KB ビュー操作から数回の 64KB/大ビュー操作へ縮む (ydk_execband=0 で無効化)
 */
#define EBAND_PAGES 2048      /* 8 MB */
#define EBAND_MAX_FILES 32
#define EBAND_MAX_FPAGES 256  /* 1 ファイル最大 1 MB (dyld ~600 KB) */
static vm_page_t eband_pages[EBAND_PAGES];
static uint64_t eband_lo, eband_hi;
static volatile uint32_t eband_used;
static volatile int eband_ready;
static struct {
	vm_object_t volatile obj;
	uint32_t base_idx;
	uint32_t npages;
	uint64_t taken[EBAND_MAX_FPAGES / 64];
} efile[EBAND_MAX_FILES];
static volatile int nefile;
static uint64_t st_ehanded, st_efiles;

void ydk_execband_init(void);
void
ydk_execband_init(void)
{
	int v = 1, cg = 0;
	(void)PE_parse_boot_argn("ydk_contig", &cg, sizeof(cg));
	if (PE_parse_boot_argn("ydk_execband", &v, sizeof(v))) {
		if (v <= 0) {
			return;
		}
	} else if (cg <= 0) {
		return;
	}
	vm_page_t list = VM_PAGE_NULL;
	if (cpm_allocate((vm_size_t)EBAND_PAGES << PAGE_SHIFT, &list, 0, EBAND_PAGES - 1, FALSE, 0) != KERN_SUCCESS ||
	    list == VM_PAGE_NULL) {
		printf("ydk: eband: 8MB の連続物理ページを確保できない\n");
		return;
	}
	ppnum_t base = (ppnum_t)-1;
	for (vm_page_t m = list; m != VM_PAGE_NULL; m = NEXT_PAGE(m)) {
		if (VM_PAGE_GET_PHYS_PAGE(m) < base) {
			base = VM_PAGE_GET_PHYS_PAGE(m);
		}
	}
	uint32_t n = 0;
	for (vm_page_t m = list, next; m != VM_PAGE_NULL; m = next) {
		next = NEXT_PAGE(m);
		NEXT_PAGE(m) = VM_PAGE_NULL;
		uint32_t idx = VM_PAGE_GET_PHYS_PAGE(m) - base;
		if (idx < EBAND_PAGES && eband_pages[idx] == VM_PAGE_NULL) {
			eband_pages[idx] = m;
			n++;
		}
	}
	if (n != EBAND_PAGES) {
		printf("ydk: eband: ページ数不一致 (%u / %u)\n", n, EBAND_PAGES);
		return;
	}
	eband_lo = (uint64_t)base << PAGE_SHIFT;
	eband_hi = eband_lo + ((uint64_t)EBAND_PAGES << PAGE_SHIFT);
	__atomic_store_n(&eband_ready, 1, __ATOMIC_RELEASE);
	__atomic_store_n(&ydk_band_active, 1, __ATOMIC_RELEASE);
	printf("ydk: eband: 実行ファイル連続帯 8 MB を確保 (%#llx-%#llx)\n", (unsigned long long)eband_lo, (unsigned long long)eband_hi);
}

int ydk_execband_pa(uint64_t pa);
int
ydk_execband_pa(uint64_t pa)
{
	return __atomic_load_n(&eband_ready, __ATOMIC_ACQUIRE) && pa >= eband_lo && pa < eband_hi;
}

/* ingest_ydk.c の ydk_code_ingest から: 実行ファイル・dylib (64KB〜4MB) の vm_object を eband に登録する */
void ydk_execband_vnode(struct vnode *vp, int64_t size);
void
ydk_execband_vnode(struct vnode *vp, int64_t size)
{
	if (!__atomic_load_n(&eband_ready, __ATOMIC_ACQUIRE) || vp == NULL || size < 0x10000 || size > (4ll << 20)) {
		return;
	}
	memory_object_control_t c = ubc_getobject(vp, 0);
	vm_object_t o = c != MEMORY_OBJECT_CONTROL_NULL ? memory_object_control_to_vm_object(c) : VM_OBJECT_NULL;
	if (o == VM_OBJECT_NULL) {
		return;
	}
	int nf = __atomic_load_n(&nefile, __ATOMIC_ACQUIRE);
	for (int i = 0; i < nf; i++) {
		if (__atomic_load_n(&efile[i].obj, __ATOMIC_ACQUIRE) == o) {
			return; /* 登録済み */
		}
	}
	uint32_t want = (uint32_t)(((uint64_t)size + PAGE_MASK) >> PAGE_SHIFT);
	if (want > EBAND_MAX_FPAGES) {
		want = EBAND_MAX_FPAGES;
	}
	want = (want + 15u) & ~15u;
	if (want > EBAND_MAX_FPAGES) {
		want = EBAND_MAX_FPAGES;
	}
	for (int i = 0; i < EBAND_MAX_FILES; i++) {
		vm_object_t z = VM_OBJECT_NULL;
		if (__atomic_load_n(&efile[i].obj, __ATOMIC_RELAXED) == VM_OBJECT_NULL &&
		    __atomic_compare_exchange_n(&efile[i].obj, &z, (vm_object_t)(uintptr_t)1, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
			uint32_t cur = __atomic_load_n(&eband_used, __ATOMIC_RELAXED);
			int got = 0;
			while (cur + want <= EBAND_PAGES) {
				if (__atomic_compare_exchange_n(&eband_used, &cur, cur + want, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
					efile[i].base_idx = cur;
					efile[i].npages = want;
					__atomic_store_n(&efile[i].obj, o, __ATOMIC_RELEASE);
					int old_nf = __atomic_load_n(&nefile, __ATOMIC_RELAXED);
					while (i + 1 > old_nf &&
					    !__atomic_compare_exchange_n(&nefile, &old_nf, i + 1, false, __ATOMIC_RELEASE, __ATOMIC_RELAXED)) {
					}
					__atomic_fetch_add(&st_efiles, 1, __ATOMIC_RELAXED);
					got = 1;
					break;
				}
			}
			if (!got) {
				__atomic_store_n(&efile[i].obj, VM_OBJECT_NULL, __ATOMIC_RELEASE);
			}
			return;
		}
	}
}
/*
 * 12-13: band のページは動かさせない (ydk_band_pin。既定 1、0 で前の形)。vm_page_find_contiguous (cpm_allocate。ydk_contig の
 * ct_grab16 が 16 枚続きを取るたびに呼ぶ) は、空きの続きが無いと使用中のページを付け替えて取る。渡した band のページ (ファイルの
 * object に居る、ふつうのきれいなページ) も付け替えの相手になり、中身を別のページに移して band の物理ページを呼び手に渡していた
 * (空きの列を通らないので ydk_band_filter に掛からない)。揃った印は残るので、ホストはその物理ページ (無名メモリなど別の中身) を
 * 共有キャッシュのビューとして見せ続け、その粒を使うプロセスが一斉に落ちた (インストールの稽古の -Fast。探す位置が物理メモリを
 * 一回りして band の頭 = 一番よく使う所に来る、起動から 3〜6 分で)
 */
static int band_pin = 1;
static uint32_t band_stealtest; /* 起動の引数 ydk_band_stealtest=秒: 下の band_steal_test */
static uint64_t st_foreign;     /* umap に来た band の物理ページが、そのファイルのその位置のページでなかった */
uint64_t ydk_band_ct_stolen;    /* user_ydk.c の ct_grab16 が取った 16 枚続きの中の band の物理ページ */

static int
band_on(void)
{
	if (band_onv < 0) {
		int v = 0;
		uint32_t mb = 0;
		(void)PE_parse_boot_argn("ydk_band", &v, sizeof(v));
		if (PE_parse_boot_argn("ydk_band_mb", &mb, sizeof(mb)) && mb >= 64) {
			band_mb = mb;
		} else {
			/* 既定: ゲストの RAM の 5 分の 1、3 GB まで (16 GB のゲストで 3 GB。macOS の起動と Safari で 2.6 GB ほど使う) */
			extern uint64_t max_mem;
			uint64_t m = (max_mem >> 20) / 5;
			band_mb = m < 3072 ? (uint32_t)m : 3072;
		}
		(void)PE_parse_boot_argn("ydk_band_pin", &band_pin, sizeof(band_pin));
		(void)PE_parse_boot_argn("ydk_band_stealtest", &band_stealtest, sizeof(band_stealtest));
		band_onv = v > 0;
	}
	return band_onv;
}

/* dscfill_ydk.c から: band が入っているか (読むスレッドの数を決める) */
int ydk_band_enabled(void);
int
ydk_band_enabled(void)
{
	return band_on();
}

static inline int
band_pa_is(uint64_t pa)
{
	uint64_t ci = pa >> BAND_CHUNK_SHIFT;
	return ci < BAND_PA_SLOTS && chunk_of_pa[ci] != 0;
}

/* パッチ 0040 (vm_page_is_relocatable の頭): band / eband の物理ページは付け替えの相手にしない */
int ydk_band_owns(vm_page_t m);
int
ydk_band_owns(vm_page_t m)
{
	uint64_t pa = (uint64_t)VM_PAGE_GET_PHYS_PAGE(m) << PAGE_SHIFT;
	return band_pin && (band_pa_is(pa) || (pa >= eband_lo && pa < eband_hi));
}

/* user_ydk.c の ct_grab16 から: 取った続きのページの中の band の物理ページを数える (ydk_band_pin=1 なら 0 のはず) */
void ydk_band_ct_check(vm_page_t list);
void
ydk_band_ct_check(vm_page_t list)
{
	if (!__atomic_load_n(&ydk_band_active, __ATOMIC_RELAXED)) {
		return;
	}
	for (vm_page_t m = list; m != VM_PAGE_NULL; m = NEXT_PAGE(m)) {
		if (band_pa_is((uint64_t)VM_PAGE_GET_PHYS_PAGE(m) << PAGE_SHIFT)) {
			__atomic_fetch_add(&ydk_band_ct_stolen, 1, __ATOMIC_RELAXED);
		}
	}
}

/*
 * band のページ m が、今もそのファイルの object の、その位置 (影 s の mapping k の頭から rel) に居るか。錠を取らずに読む (見誤っても
 * 居ないとする向きにだけ)
 */
static bool
band_page_at(vm_page_t m, int s, uint32_t k, uint64_t rel)
{
	if (!m->vmp_tabled) {
		return false;
	}
	vm_object_t o = VM_PAGE_OBJECT(m);
	int nf = __atomic_load_n(&nbfile, __ATOMIC_ACQUIRE);
	for (int f = 0; f < nf; f++) {
		if (bfile[f].obj == o) {
			return bfile[f].slot == bs[s].maps[2 * k] && m->vmp_offset == bs[s].maps[2 * k + 1] + (rel & ~(uint64_t)PAGE_MASK);
		}
	}
	return false;
}

/* dscfill_ydk.c から (その錠の中、vp の参照を取った後): 共有キャッシュの組のファイル slot の vnode */
void ydk_band_file(struct vnode *vp, uint32_t slot);
void
ydk_band_file(struct vnode *vp, uint32_t slot)
{
	if (!band_on() || nbfile >= BAND_MAX_FILES) {
		return;
	}
	memory_object_control_t c = ubc_getobject(vp, 0);
	vm_object_t o = c != MEMORY_OBJECT_CONTROL_NULL ? memory_object_control_to_vm_object(c) : VM_OBJECT_NULL;
	if (o == VM_OBJECT_NULL) {
		st_noobj++;
		return;
	}
	int i = nbfile;
	bfile[i].obj = o;
	bfile[i].slot = slot;
	__atomic_store_n(&nbfile, i + 1, __ATOMIC_RELEASE);
}

static void band_adopt_all(void);
static void band_steal_test(void);
static uint64_t st_adopt;
static int band_adopt_chan;

static void
band_pool_thread(void *arg, wait_result_t wr)
{
	(void)arg;
	(void)wr;
	uint32_t want = band_mb >> (BAND_CHUNK_SHIFT - 20);
	if (want > BAND_MAX_CHUNKS) {
		want = BAND_MAX_CHUNKS;
	}
	uint64_t t0 = mach_absolute_time();
	uint32_t c;
	for (c = 0; c < want; c++) {
		vm_page_t list = VM_PAGE_NULL;
		if (cpm_allocate((vm_size_t)1 << BAND_CHUNK_SHIFT, &list, 0, BAND_CHUNK_PAGES - 1, FALSE, 0) != KERN_SUCCESS ||
		    list == VM_PAGE_NULL) {
			printf("ydk: band: 64MB の続いた物理ページを取れない (%u 個目)\n", c);
			break;
		}
		ppnum_t base = (ppnum_t)-1;
		for (vm_page_t m = list; m != VM_PAGE_NULL; m = NEXT_PAGE(m)) {
			if (VM_PAGE_GET_PHYS_PAGE(m) < base) {
				base = VM_PAGE_GET_PHYS_PAGE(m);
			}
		}
		vm_page_t *pages = kalloc_data(BAND_CHUNK_PAGES * sizeof(vm_page_t), Z_WAITOK | Z_ZERO);
		uint32_t n = 0;
		for (vm_page_t m = list, next; m != VM_PAGE_NULL; m = next) {
			next = NEXT_PAGE(m);
			NEXT_PAGE(m) = VM_PAGE_NULL;
			uint32_t idx = VM_PAGE_GET_PHYS_PAGE(m) - base;
			if (pages != NULL && idx < BAND_CHUNK_PAGES && pages[idx] == VM_PAGE_NULL) {
				pages[idx] = m;
				n++;
			}
		}
		uint64_t pa = (uint64_t)base << PAGE_SHIFT;
		if (pages == NULL || n != BAND_CHUNK_PAGES || (pa & ((1ull << BAND_CHUNK_SHIFT) - 1)) ||
		    (pa >> BAND_CHUNK_SHIFT) >= BAND_PA_SLOTS) {
			/* 取ったページは返さない (形が違うのは cpm_allocate の誤り。起こらないはず) */
			printf("ydk: band: 取った物理ページの形が違う (%u 枚、%#llx)。ここで止める\n", n, pa);
			break;
		}
		chunk_pa[c] = pa;
		chunk_pages[c] = pages;
		chunk_of_pa[pa >> BAND_CHUNK_SHIFT] = (uint16_t)(c + 1);
		__atomic_store_n(&nchunks, c + 1, __ATOMIC_RELEASE);
		__atomic_store_n(&ydk_band_active, 1, __ATOMIC_RELEASE);
	}
	printf("ydk: band: 物理メモリ %u MB を置き場にした (%llu ms)\n", c << (BAND_CHUNK_SHIFT - 20),
	    (mach_absolute_time() - t0) / 1000000ull);
	/* 居座ったページを取り込む: 今と、その後 1 分ほど 2 秒おきに (ファイルを覚える前や置き場ができる前に読み込まれた分) */
	for (int i = 0; i < 30 && c > 0; i++) {
		band_adopt_all();
		assert_wait_timeout((event_t)&band_adopt_chan, THREAD_UNINT, 2000, 1000 * NSEC_PER_USEC);
		thread_block(THREAD_CONTINUE_NULL);
	}
	printf("ydk: band: 居座ったページを取り込んだ %llu 枚\n", st_adopt);
	if (band_stealtest && c > 0) {
		assert_wait_timeout((event_t)&band_adopt_chan, THREAD_UNINT, band_stealtest * 1000, 1000 * NSEC_PER_USEC);
		thread_block(THREAD_CONTINUE_NULL);
		band_steal_test();
	}
}

/*
 * 試し (起動の引数 ydk_band_stealtest=秒。居座りの取り込みが終わってからその秒数の後に 1 回): ct_grab16 と同じ 16 枚続きを、探す位置が
 * 物理メモリを一回りするまで取っては返し、band の物理ページが混ざった数を出す。ydk_band_pin=0 なら渡した band のページが取られ
 * (64 枚で止める。その粒を使うプロセスが落ちる = 稽古の落ち方)、1 なら 0 のはず。取ったページは ct_end と同じ形で返す
 */
static void
band_steal_test(void)
{
	uint64_t first = UINT64_MAX, prev = 0, runs = 0, stolen = 0, low = 0, t0 = mach_absolute_time();
	int wrapped = 0;
	const char *why = "回数の上限";
	for (uint32_t i = 0; i < 600000; i++) {
		if (vm_page_free_count < 2 * vm_page_free_target) {
			if (++low > 3000) {
				why = "空きが少ない";
				break;
			}
			assert_wait_timeout((event_t)&band_adopt_chan, THREAD_UNINT, 10, 1000 * NSEC_PER_USEC);
			thread_block(THREAD_CONTINUE_NULL);
			continue;
		}
		vm_page_t list = VM_PAGE_NULL;
		if (cpm_allocate(16 * PAGE_SIZE, &list, 0, 15, FALSE, 0) != KERN_SUCCESS || list == VM_PAGE_NULL) {
			why = "取れなかった";
			break;
		}
		uint64_t pa = UINT64_MAX;
		vm_page_lockspin_queues();
		for (vm_page_t m = list; m != VM_PAGE_NULL; m = NEXT_PAGE(m)) {
			uint64_t mpa = (uint64_t)VM_PAGE_GET_PHYS_PAGE(m) << PAGE_SHIFT;
			pa = mpa < pa ? mpa : pa;
			stolen += band_pa_is(mpa);
			m->vmp_busy = TRUE;
			m->vmp_gobbled = FALSE;
			vm_page_gobble_count--;
			vm_page_wire_count--;
		}
		vm_page_unlock_queues();
		for (vm_page_t m = list, next; m != VM_PAGE_NULL; m = next) {
			next = NEXT_PAGE(m);
			NEXT_PAGE(m) = VM_PAGE_NULL;
			VM_PAGE_FREE(m);
		}
		runs++;
		if (first == UINT64_MAX) {
			first = pa;
		} else if (pa < prev) {
			wrapped++;
		}
		prev = pa;
		if (stolen >= 64) {
			why = "band のページが 64 枚混ざった";
			break;
		}
		if (wrapped && pa >= first) {
			why = "一回りした";
			break;
		}
	}
	printf("ydk: band: 続きの取りの試し (ydk_band_pin=%d): %llu 回取って返した (%s、頭に戻った %d 回、%llu ms)。band の物理ページが混ざった "
	    "%llu 枚\n", band_pin, runs, why, wrapped, (mach_absolute_time() - t0) / 1000000ull, stolen);
}

/* shadow_ydk.c の sid_for から (その錠の中): 影の番号 sid が決まった。ホストが band の共有キャッシュなら表を作る */
void ydk_band_sid(int sidx, int32_t sid, const struct ydk_shadow_desc *d);
void
ydk_band_sid(int sidx, int32_t sid, const struct ydk_shadow_desc *d)
{
	if (!band_on() || sidx < 0 || sidx >= BAND_MAX_SIDS || bs[sidx].on || ydk_host->version < 36 || ydk_host->shadow_band == NULL) {
		return;
	}
	uint32_t ng = d->ngran;
	uint64_t *gpa = kalloc_data((vm_size_t)ng * 8, Z_WAITOK | Z_ZERO);
	/*
	 * valid の後ろに ng 個: 書き換え済みのページの印 (ydk_band_rewritten。ホストは valid + ng を読む)。その後ろに ng 個: 書き換えの要る
	 * ページの印 (ホストが shadow_band の時に書く。ydk_band_ready が見る)
	 */
	uint16_t *valid = kalloc_data((vm_size_t)ng * 6, Z_WAITOK | Z_ZERO);
	uint16_t *taken = kalloc_data((vm_size_t)ng * 2, Z_WAITOK | Z_ZERO);
	if (gpa == NULL || valid == NULL || taken == NULL) {
		return;
	}
	if (ydk_host->shadow_band(sid, ydk_host_addr((unsigned long long)(uintptr_t)gpa), ydk_host_addr((unsigned long long)(uintptr_t)valid),
	    ng, ydk_host_addr((unsigned long long)(uintptr_t)bs[sidx].maps)) < 0) {
		kfree_data(gpa, (vm_size_t)ng * 8);
		kfree_data(valid, (vm_size_t)ng * 6);
		kfree_data(taken, (vm_size_t)ng * 2);
		return; /* ホストの band でない (iPad のキャッシュなど) */
	}
	uint32_t nmaps = 0;
	for (uint32_t k = 0; k < d->nmaps && k < YDK_SHADOW_MAXMAPS; k++) {
		if (bs[sidx].maps[2 * k] == UINT64_MAX) {
			continue;
		}
		uint32_t nu = (uint32_t)((d->maps[k].size + (1ull << BAND_UNIT_SHIFT) - 1) >> BAND_UNIT_SHIFT);
		bs[sidx].unit_pa[k] = kalloc_data((vm_size_t)nu * 8, Z_WAITOK | Z_ZERO);
		nmaps += bs[sidx].unit_pa[k] != NULL;
	}
	bs[sidx].d = d;
	bs[sidx].gpa = gpa;
	bs[sidx].valid = valid;
	bs[sidx].taken = taken;
	__atomic_store_n(&bs[sidx].on, 1, __ATOMIC_RELEASE);
	printf("ydk: band: 影の番号 %d (粒 %u、mapping %u 個) を band にする\n", sid, ng, nmaps);
	if (!pool_started) {
		pool_started = 1;
		thread_t th;
		if (kernel_thread_start(band_pool_thread, NULL, &th) == KERN_SUCCESS) {
			thread_deallocate(th);
		}
	}
}

/* 予約の 2MB の単位を 1 つ取る (置き場が足りなければ 0) */
static uint64_t
band_take_unit(int s, uint32_t k, uint32_t u)
{
	uint32_t cur = __atomic_load_n(&next_unit, __ATOMIC_ACQUIRE);
	for (;;) {
		if (cur >= __atomic_load_n(&nchunks, __ATOMIC_ACQUIRE) * BAND_UPC) {
			st_nopool++;
			return 0;
		}
		if (__atomic_compare_exchange_n(&next_unit, &cur, cur + 1, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
			break;
		}
	}
	uint64_t cand = chunk_pa[cur / BAND_UPC] + ((uint64_t)(cur % BAND_UPC) << BAND_UNIT_SHIFT);
	uint64_t exp = 0;
	if (!__atomic_compare_exchange_n(&bs[s].unit_pa[k][u], &exp, cand, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
		return exp; /* ほかが先に割り当てた (取った単位は使わない) */
	}
	unit_owner[cur] = ((uint32_t)(s + 1) << 24) | (k << 16) | u;
	const struct ydk_shadow_map *m = &bs[s].d->maps[k];
	uint32_t ng = (uint32_t)(m->size >> YDK_SHADOW_GRAN_SHIFT);
	for (uint32_t j = 0; j < BAND_GPU && u * BAND_GPU + j < ng; j++) {
		__atomic_store_n(&bs[s].gpa[m->gbase + u * BAND_GPU + j], cand + ((uint64_t)j << YDK_SHADOW_GRAN_SHIFT), __ATOMIC_RELEASE);
	}
	return cand;
}

static vm_page_t
eband_grab(vm_object_t object, vm_object_offset_t off, int options)
{
	int nf = __atomic_load_n(&nefile, __ATOMIC_ACQUIRE);
	if (nf == 0) {
		return VM_PAGE_NULL;
	}
	uint64_t pg = off >> PAGE_SHIFT;
	if (pg >= EBAND_MAX_FPAGES) {
		return VM_PAGE_NULL;
	}
	int idx = -1;
	for (int i = 0; i < nf; i++) {
		if (__atomic_load_n(&efile[i].obj, __ATOMIC_ACQUIRE) == object) {
			idx = i;
			break;
		}
	}
	if (idx < 0 || pg >= efile[idx].npages) {
		return VM_PAGE_NULL;
	}
	uint64_t bit = 1ull << (pg & 63);
	if (__atomic_fetch_or(&efile[idx].taken[pg >> 6], bit, __ATOMIC_ACQ_REL) & bit) {
		return VM_PAGE_NULL;
	}
	vm_page_t m = eband_pages[efile[idx].base_idx + pg];
	vm_page_lockspin_queues();
	m->vmp_busy = TRUE;
	m->vmp_gobbled = FALSE;
	vm_page_gobble_count--;
	vm_page_wire_count--;
	vm_page_unlock_queues();
	vm_page_t r = ydk_page_grab_give(m, options);
	if (r != m) {
		st_give_fail++;
		return r;
	}
	__atomic_fetch_add(&st_ehanded, 1, __ATOMIC_RELAXED);
	return m;
}

/*
 * パッチ 0040 (vm_object_upl_request の、absent のページを取る所。object の錠を持っている): object の off の band のページ。
 * band でなければ eband (実行ファイル連続帯) を試し、それも対象外なら VM_PAGE_NULL (ふつうに取る)
 */
vm_page_t ydk_band_grab(vm_object_t object, vm_object_offset_t off, int options);
vm_page_t
ydk_band_grab(vm_object_t object, vm_object_offset_t off, int options)
{
	int nf = __atomic_load_n(&nbfile, __ATOMIC_ACQUIRE), f;
	for (f = 0; f < nf && bfile[f].obj != object; f++) {
	}
	if (f == nf) {
		return eband_grab(object, off, options);
	}
	uint32_t slot = bfile[f].slot;
	for (int s = 0; s < BAND_MAX_SIDS; s++) {
		if (!__atomic_load_n(&bs[s].on, __ATOMIC_ACQUIRE)) {
			continue;
		}
		const struct ydk_shadow_desc *d = bs[s].d;
		for (uint32_t k = 0; k < d->nmaps && k < YDK_SHADOW_MAXMAPS; k++) {
			uint64_t co = bs[s].maps[2 * k + 1];
			if (bs[s].maps[2 * k] != slot || off < co || off >= co + d->maps[k].size || bs[s].unit_pa[k] == NULL) {
				continue;
			}
			uint64_t rel = off - co;
			uint32_t u = (uint32_t)(rel >> BAND_UNIT_SHIFT);
			uint64_t upa = __atomic_load_n(&bs[s].unit_pa[k][u], __ATOMIC_ACQUIRE);
			if (upa == 0 && (upa = band_take_unit(s, k, u)) == 0) {
				return VM_PAGE_NULL;
			}
			uint32_t g = d->maps[k].gbase + (uint32_t)(rel >> YDK_SHADOW_GRAN_SHIFT);
			uint16_t bit = (uint16_t)(1u << ((rel >> PAGE_SHIFT) & 15));
			if (__atomic_fetch_or(&bs[s].taken[g], bit, __ATOMIC_ACQ_REL) & bit) {
				st_taken++;
				return VM_PAGE_NULL; /* 前に渡して解放された位置: ふつうのページで */
			}
			uint64_t pa = upa + ((rel & ((1ull << BAND_UNIT_SHIFT) - 1)) & ~(uint64_t)PAGE_MASK);
			uint32_t c = chunk_of_pa[pa >> BAND_CHUNK_SHIFT] - 1u;
			vm_page_t m = chunk_pages[c][(pa - chunk_pa[c]) >> PAGE_SHIFT];
			/* ct_grab16 (user_ydk.c) と同じく、cpm_allocate で取ったページをふつうに取ったページの形にする */
			vm_page_lockspin_queues();
			m->vmp_busy = TRUE;
			m->vmp_gobbled = FALSE;
			vm_page_gobble_count--;
			vm_page_wire_count--;
			vm_page_unlock_queues();
			vm_page_t r = ydk_page_grab_give(m, options);
			if (r != m) {
				st_give_fail++; /* 渡せなかった band のページは使わない (起こらないはず) */
				return r;
			}
			st_handed++;
			return m;
		}
	}
	return VM_PAGE_NULL;
}

/*
 * 居座ったページの取り込み (12-11 の夜): band ができる前 (や、ファイルを覚える前) に普通のページで読み込まれたページは、object に居座って
 * band に来ない。数は少ないが、launchd が最初に触るような一番よく使われる所で、その粒は起動の間ずっと揃わず、どの process も 4KB で
 * map していた (201256 で 79 万回)。そこで、居座った普通のページの中身を band のその位置のページに写し、渡した印と揃った印を付ける。
 * object のページは普通のページのまま (中身は同じファイルの中身。書き換え済みかもしれないが、書き換えのある粒はホストが書き換えを当てた
 * 写しを使う)
 */
extern void bcopy_phys(addr64_t from, addr64_t to, vm_size_t bytes);

static void
band_adopt_file(int f)
{
	vm_object_t o = bfile[f].obj;
	uint32_t slot = bfile[f].slot;
	vm_object_lock(o);
	vm_page_t m;
	vm_page_queue_iterate(&o->memq, m, vmp_listq) {
		if (m->vmp_busy || m->vmp_absent || m->vmp_error || vm_page_is_fictitious(m) || m->vmp_cleaning || m->vmp_dirty) {
			continue;
		}
		uint64_t mpa = (uint64_t)VM_PAGE_GET_PHYS_PAGE(m) << PAGE_SHIFT;
		if ((mpa >> BAND_CHUNK_SHIFT) < BAND_PA_SLOTS && chunk_of_pa[mpa >> BAND_CHUNK_SHIFT] != 0) {
			continue; /* もう band のページ */
		}
		uint64_t off = m->vmp_offset;
		for (int s = 0; s < BAND_MAX_SIDS; s++) {
			if (!__atomic_load_n(&bs[s].on, __ATOMIC_ACQUIRE)) {
				continue;
			}
			const struct ydk_shadow_desc *d = bs[s].d;
			for (uint32_t k = 0; k < d->nmaps && k < YDK_SHADOW_MAXMAPS; k++) {
				uint64_t co = bs[s].maps[2 * k + 1];
				if (bs[s].maps[2 * k] != slot || off < co || off >= co + d->maps[k].size || bs[s].unit_pa[k] == NULL) {
					continue;
				}
				uint64_t rel = off - co;
				uint32_t u = (uint32_t)(rel >> BAND_UNIT_SHIFT);
				uint64_t upa = __atomic_load_n(&bs[s].unit_pa[k][u], __ATOMIC_ACQUIRE);
				if (upa == 0 && (upa = band_take_unit(s, k, u)) == 0) {
					continue;
				}
				uint32_t g = d->maps[k].gbase + (uint32_t)(rel >> YDK_SHADOW_GRAN_SHIFT);
				uint16_t bit = (uint16_t)(1u << ((rel >> PAGE_SHIFT) & 15));
				if (__atomic_fetch_or(&bs[s].taken[g], bit, __ATOMIC_ACQ_REL) & bit) {
					continue; /* band のその位置はもう使った */
				}
				uint64_t bpa = upa + ((rel & ((1ull << BAND_UNIT_SHIFT) - 1)) & ~(uint64_t)PAGE_MASK);
				bcopy_phys((addr64_t)mpa, (addr64_t)bpa, PAGE_SIZE);
				__atomic_fetch_or(&bs[s].valid[g], bit, __ATOMIC_RELEASE);
				st_adopt++;
			}
		}
	}
	vm_object_unlock(o);
}

/* band を使い始めた時と、その後しばらく (裏のスレッドから): 覚えたファイル全部の居座ったページを取り込む */
static void
band_adopt_all(void)
{
	int nf = __atomic_load_n(&nbfile, __ATOMIC_ACQUIRE);
	for (int f = 0; f < nf; f++) {
		band_adopt_file(f);
	}
}

/* パッチ 0040 (vm_page_free_queue_enter_list の頭): band のページを抜いた残り */
vm_page_list_t ydk_band_filter(vm_page_list_t list);
vm_page_list_t
ydk_band_filter(vm_page_list_t list)
{
	vm_page_list_t out = { };
	vm_page_t m;
	while ((m = _vm_page_list_pop(&list.vmpl_head)) != VM_PAGE_NULL) {
		uint64_t pa = (uint64_t)VM_PAGE_GET_PHYS_PAGE(m) << PAGE_SHIFT;
		uint64_t ci = pa >> BAND_CHUNK_SHIFT;
		if ((ci < BAND_PA_SLOTS && chunk_of_pa[ci] != 0) || (pa >= eband_lo && pa < eband_hi)) {
			__atomic_fetch_add(&st_retired, 1, __ATOMIC_RELAXED);
			continue;
		}
		vm_page_list_push(&out, m);
	}
	return out;
}

/* user_ydk.c の umap から: ydkproc に写すページ (物理番地 pa) が band なら、中身が揃った印を付ける */
void ydk_band_note(uint64_t pa);
void
ydk_band_note(uint64_t pa)
{
	uint64_t ci = pa >> BAND_CHUNK_SHIFT;
	if (ci >= BAND_PA_SLOTS || chunk_of_pa[ci] == 0) {
		return;
	}
	uint32_t c = chunk_of_pa[ci] - 1u;
	uint64_t r = pa - chunk_pa[c];
	uint32_t ow = unit_owner[c * BAND_UPC + (uint32_t)(r >> BAND_UNIT_SHIFT)];
	if (ow == 0) {
		return;
	}
	int s = (int)(ow >> 24) - 1;
	uint32_t k = (ow >> 16) & 0xff, u = ow & 0xffff;
	uint32_t g = bs[s].d->maps[k].gbase + u * BAND_GPU + (uint32_t)((r >> YDK_SHADOW_GRAN_SHIFT) & (BAND_GPU - 1));
	uint16_t bit = (uint16_t)(1u << ((r >> PAGE_SHIFT) & 15));
	uint16_t v = __atomic_load_n(&bs[s].valid[g], __ATOMIC_RELAXED);
	if (v == 0xffff) {
		return;
	}
	/* この物理ページが、そのファイルのその位置のページでなければ印を付けない (band のページが別の用途に回っていた時。12-13) */
	uint64_t urel = ((uint64_t)u << BAND_UNIT_SHIFT) + (r & ((1ull << BAND_UNIT_SHIFT) - 1));
	if (!band_page_at(chunk_pages[c][r >> PAGE_SHIFT], s, k, urel)) {
		__atomic_fetch_add(&st_foreign, 1, __ATOMIC_RELAXED);
		return;
	}
	/*
	 * 同じ粒の他のページも見る: 渡したページが object に入っていて、読み終わっている (busy でも absent でもなく、誤りも無い) なら中身は
	 * ファイルのまま揃っている (page-in は 64KB 以上の塊で来るので、たいてい粒ごと揃う)。band のページは渡し直さないので、一度揃った
	 * 中身は変わらない。錠を取らずに読むが、見誤っても揃っていないページを揃ったとはしない向きにだけ見る
	 */
	uint16_t add = bit, tk = __atomic_load_n(&bs[s].taken[g], __ATOMIC_ACQUIRE);
	uint64_t gpa0 = pa & ~(((uint64_t)1 << YDK_SHADOW_GRAN_SHIFT) - 1);
	uint32_t c0 = chunk_of_pa[gpa0 >> BAND_CHUNK_SHIFT] - 1u;
	for (int p = 0; p < 16; p++) {
		uint16_t b = (uint16_t)(1u << p);
		if ((v & b) || !(tk & b) || b == bit) {
			continue;
		}
		vm_page_t m = chunk_pages[c0][((gpa0 - chunk_pa[c0]) >> PAGE_SHIFT) + (uint64_t)p];
		uint64_t prel = (urel & ~(((uint64_t)1 << YDK_SHADOW_GRAN_SHIFT) - 1)) + ((uint64_t)p << PAGE_SHIFT);
		if (band_page_at(m, s, k, prel) && !m->vmp_busy && !m->vmp_absent && !m->vmp_error && !m->vmp_restart && !m->vmp_unusual) {
			add |= b;
		}
	}
	add &= (uint16_t)~v;
	if (add) {
		__atomic_fetch_or(&bs[s].valid[g], add, __ATOMIC_RELEASE);
		__atomic_fetch_add(&st_valid, (uint64_t)__builtin_popcount(add), __ATOMIC_RELAXED);
	}
}

/*
 * dscfill_ydk.c から: ゲストのスレッドがファイル slot の [off, off + len) を読み終えた (vn_rdwr。page-in は band に入る)。読み終わった
 * band のページに揃った印を付ける (ホストが起動の初めに、前の起動で揃った粒を読ませる。影のファイルの「前の起動までに埋めた分」の代わり)
 */
void ydk_band_mark_file(uint32_t slot, uint64_t off, uint64_t len);
void
ydk_band_mark_file(uint32_t slot, uint64_t off, uint64_t len)
{
	if (!__atomic_load_n(&ydk_band_active, __ATOMIC_ACQUIRE)) {
		return;
	}
	for (int s = 0; s < BAND_MAX_SIDS; s++) {
		if (!__atomic_load_n(&bs[s].on, __ATOMIC_ACQUIRE)) {
			continue;
		}
		const struct ydk_shadow_desc *d = bs[s].d;
		for (uint32_t k = 0; k < d->nmaps && k < YDK_SHADOW_MAXMAPS; k++) {
			uint64_t co = bs[s].maps[2 * k + 1];
			if (bs[s].maps[2 * k] != slot || bs[s].unit_pa[k] == NULL) {
				continue;
			}
			uint64_t lo = off > co ? off : co, hi = off + len < co + d->maps[k].size ? off + len : co + d->maps[k].size;
			for (uint64_t o = lo & ~(uint64_t)PAGE_MASK; o < hi; o += PAGE_SIZE) {
				uint64_t rel = o - co, upa = __atomic_load_n(&bs[s].unit_pa[k][rel >> BAND_UNIT_SHIFT], __ATOMIC_ACQUIRE);
				if (upa == 0) {
					o = co + ((rel | ((1ull << BAND_UNIT_SHIFT) - 1)) & ~(uint64_t)PAGE_MASK); /* 割り当ての無い単位は飛ばす */
					continue;
				}
				uint32_t g = d->maps[k].gbase + (uint32_t)(rel >> YDK_SHADOW_GRAN_SHIFT);
				uint16_t b = (uint16_t)(1u << ((rel >> PAGE_SHIFT) & 15));
				if ((bs[s].valid[g] & b) || !(__atomic_load_n(&bs[s].taken[g], __ATOMIC_ACQUIRE) & b)) {
					continue;
				}
				uint64_t pa = upa + ((rel & ((1ull << BAND_UNIT_SHIFT) - 1)) & ~(uint64_t)PAGE_MASK);
				uint32_t c = chunk_of_pa[pa >> BAND_CHUNK_SHIFT] - 1u;
				vm_page_t m = chunk_pages[c][(pa - chunk_pa[c]) >> PAGE_SHIFT];
				if (band_page_at(m, s, k, rel) && !m->vmp_busy && !m->vmp_absent && !m->vmp_error && !m->vmp_restart &&
				    !m->vmp_unusual) {
					__atomic_fetch_or(&bs[s].valid[g], b, __ATOMIC_RELEASE);
					__atomic_fetch_add(&st_valid, 1, __ATOMIC_RELAXED);
				}
			}
		}
	}
}

/*
 * patch_ydk.c から: 物理番地 pa のコードのページを書き換えた (か、書き換えが要らなかった)。band のページなら書き換え済みの印を付ける。
 * band のページは渡し直さないので、書き換えた中身は残り続ける (ホストは、書き換えの要るページが全部書き換わった粒をビューにする)
 */
static uint64_t st_rewritten;
void ydk_band_rewritten(uint64_t pa);
void
ydk_band_rewritten(uint64_t pa)
{
	uint64_t ci = pa >> BAND_CHUNK_SHIFT;
	if (ci >= BAND_PA_SLOTS || chunk_of_pa[ci] == 0) {
		return;
	}
	uint32_t c = chunk_of_pa[ci] - 1u;
	uint64_t r = pa - chunk_pa[c];
	uint32_t ow = unit_owner[c * BAND_UPC + (uint32_t)(r >> BAND_UNIT_SHIFT)];
	if (ow == 0) {
		return;
	}
	int s = (int)(ow >> 24) - 1;
	uint32_t k = (ow >> 16) & 0xff, u = ow & 0xffff;
	uint32_t g = bs[s].d->maps[k].gbase + u * BAND_GPU + (uint32_t)((r >> YDK_SHADOW_GRAN_SHIFT) & (BAND_GPU - 1));
	__atomic_fetch_or(&bs[s].valid[bs[s].d->ngran + g], (uint16_t)(1u << ((r >> PAGE_SHIFT) & 15)), __ATOMIC_RELEASE);
	__atomic_fetch_add(&st_rewritten, 1, __ATOMIC_RELAXED);
}

/*
 * 調べ (12-11 の夜): 揃っていない粒の欠けたページの訳。cache のファイルの object に居座っているページを、band のページか普通のページかで
 * 数え、揃っていない粒の欠けたページを「普通のページで居座っている」「band に渡したが揃った印が無い」「どちらでもない (読まれていない)」に分ける
 */
static void
band_resident_dump(void)
{
	uint64_t res_band = 0, res_normal = 0, miss_normal = 0, miss_taken = 0, miss_none = 0, partial = 0;
	for (int f = 0; f < nbfile; f++) {
		vm_object_t o = bfile[f].obj;
		vm_object_lock(o);
		vm_page_t m;
		vm_page_queue_iterate(&o->memq, m, vmp_listq) {
			uint64_t ci = ((uint64_t)VM_PAGE_GET_PHYS_PAGE(m) << PAGE_SHIFT) >> BAND_CHUNK_SHIFT;
			int band = ci < BAND_PA_SLOTS && chunk_of_pa[ci] != 0;
			res_band += band;
			res_normal += !band;
		}
		for (int s = 0; s < BAND_MAX_SIDS; s++) {
			if (!bs[s].on) {
				continue;
			}
			const struct ydk_shadow_desc *d = bs[s].d;
			for (uint32_t k = 0; k < d->nmaps && k < YDK_SHADOW_MAXMAPS; k++) {
				if (bs[s].maps[2 * k] != bfile[f].slot) {
					continue;
				}
				uint64_t co = bs[s].maps[2 * k + 1];
				uint32_t ng = (uint32_t)(d->maps[k].size >> YDK_SHADOW_GRAN_SHIFT);
				for (uint32_t j = 0; j < ng; j++) {
					uint32_t g = d->maps[k].gbase + j;
					uint16_t v = bs[s].valid[g];
					if (v == 0 || v == 0xffff) {
						continue;
					}
					partial++;
					for (int p = 0; p < 16; p++) {
						if (v & (1u << p)) {
							continue;
						}
						vm_object_offset_t off = co + ((uint64_t)j << YDK_SHADOW_GRAN_SHIFT) + ((uint64_t)p << PAGE_SHIFT);
						vm_page_t r = vm_page_lookup(o, off);
						uint64_t rci = r != VM_PAGE_NULL ? ((uint64_t)VM_PAGE_GET_PHYS_PAGE(r) << PAGE_SHIFT) >> BAND_CHUNK_SHIFT : 0;
						if (r != VM_PAGE_NULL && !(rci < BAND_PA_SLOTS && chunk_of_pa[rci] != 0)) {
							miss_normal++;
						} else if (bs[s].taken[g] & (1u << p)) {
							miss_taken++;
						} else {
							miss_none++;
						}
					}
				}
			}
		}
		vm_object_unlock(o);
	}
	printf("ydk: band: 居座っているページ band %llu / 普通 %llu。揃っていない粒 %llu の欠けたページ: 普通のページで居座り %llu、band に渡したが"
	    "印が無い %llu、読まれていない %llu\n", res_band, res_normal, partial, miss_normal, miss_taken, miss_none);
}

/*
 * shadow_ydk.c の ydk_shadow_fault から (その pmap の同期の錠の中): 影の番号 sidx の粒 g が band で揃い、ビューにしてよいか。ホストの
 * shadow_filled と同じ決まり (16 ページとも揃い、書き換えの要るページが全部書き換え済み)
 */
int ydk_band_ready(int sidx, uint32_t g);
int
ydk_band_ready(int sidx, uint32_t g)
{
	if (sidx < 0 || sidx >= BAND_MAX_SIDS || !__atomic_load_n(&bs[sidx].on, __ATOMIC_ACQUIRE)) {
		return 0;
	}
	uint32_t ng = bs[sidx].d->ngran;
	if (g >= ng || __atomic_load_n(&bs[sidx].gpa[g], __ATOMIC_ACQUIRE) == 0 ||
	    __atomic_load_n(&bs[sidx].valid[g], __ATOMIC_ACQUIRE) != 0xffff) {
		return 0;
	}
	/*
	 * 書き換えのある粒は、ホストが RAM の写しに書き換えを当ててビューにする (shadow.c の band_pc_make。12-11)。ここでは揃っていれば
	 * よいとし、ホストが置けなければ穴を足し直す (ydk_shadow_fault が印を戻して写す)
	 */
	return 1;
}

/* 数え (shadow_ydk.c の ydk_shadow_prof_save から) */
void ydk_band_dump(void);
void
ydk_band_dump(void)
{
	if (__atomic_load_n(&eband_ready, __ATOMIC_ACQUIRE)) {
		printf("ydk: eband: 実行ファイル %llu 個、予約 %u / %u 枚、渡したページ %llu 枚\n", (unsigned long long)st_efiles,
		    eband_used, EBAND_PAGES, (unsigned long long)st_ehanded);
	}
	if (!band_on()) {
		return;
	}
	band_resident_dump();
	printf("ydk: band: 置き場 %u MB、使った単位 %u (%u MB)、渡したページ %llu、揃った印 %llu、空きに戻さなかった %llu、2 度目の page-in "
	    "(ふつうのページ) %llu、置き場が足りない %llu、渡せなかった %llu、object の無いファイル %llu、居座りの取り込み %llu\n", nchunks << (BAND_CHUNK_SHIFT - 20),
	    next_unit, next_unit << (BAND_UNIT_SHIFT - 20), st_handed, st_valid, st_retired, st_taken, st_nopool, st_give_fail, st_noobj, st_adopt);
	printf("ydk: band: 付け替えさせない (ydk_band_pin) %d、続きの取り (ct_grab16) に回った band のページ %llu、umap に来たがその位置のページで"
	    "なかった %llu\n", band_pin, ydk_band_ct_stolen, st_foreign);
}
