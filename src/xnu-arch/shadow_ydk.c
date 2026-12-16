/*
 * SPDX-License-Identifier: MIT
 *
 * yadokari-xnu の arch 層: 共有キャッシュのビュー (影)。internal/design/shared-cache-view.md。
 *
 * ホスト (src/ydkd-xnu/shadow.c) は、共有キャッシュの読むだけでスライドに依らない mapping (__TEXT と __LINKEDIT) に
 * 書き換えを当てた写し (影のファイル) を作り、その区画を ydkproc の共有領域の番地に大きなビューで置ける (ushadow_sync)。
 * XNU はこのビューを知らない (pmap に PTE は無い)。ここでは、いつ・どの pmap に置き、XNU の操作に合わせてどこを外すかを
 * 決める。影の状態の正本は pmap ごとの「穴」の印 (64KB の粒ごとのビット。1 は影にしない)。
 *
 * XNU の帳簿とずれないための約束:
 * 1. XNU が影の上のページを pmap に入れたら (copyin、COW、mlock)、user_ydk.c の同期がここに来る
 *    (ydk_shadow_take)。保護が影の保護に含まれ、中身が影と同じならホストに置かない (影に任せる)。違えば、その粒を
 *    穴にしてからふつうに置く
 * 2. XNU が範囲を外す・保護を下げる (pmap_remove_options、pmap_protect_options) 時は、先に影のその範囲を穴にする
 *    (パッチ 0021 の ydk_pmap_range_cut)。PTE の無い範囲では pmap_flush_tlbs (同期) に届かないため
 * 3. 地図を壊す時 (vm_map_destroy と、タスクの終わりの vm_map_terminate。パッチ 0021) は、その pmap の影はもう
 *    外さない (その地図に戻るユーザーのモードは無い。影は XNU の物理ページを指さず、読めるのは共有キャッシュの中身
 *    だけ。ydkproc は pmap_destroy で消える)
 * 影を持たせる (穴の印を決める) のは、タスクの地図に共有領域が入った時 (vm_shared_region_update_task、パッチ 0021) と、
 * fork の子の ydkproc を作った時 (user_ydk.c の upid_get。地図に共有領域の submap があれば)。
 * どれも pmap ごとの同期の錠 (pmap_sync.c) の中で。
 *
 * 遅延の置き (既定。起動の引数 ydk_shadow_lazy=0 で前の「全部置く」形): ホストのビューは、ユーザーが触った単位
 * (mapping の頭から 2MB ごと。ydk_shadow_unit_mb で 64MB まで。SH_UNIT) だけに置く。全部置くと、ydkproc 1 個ごとに 5 GB
 * 余りのビューのページの表のコミット (約 10 MB) が掛かっていた (shadow-replacement.md の 2.6)。64MB の単位では
 * プロセスが単位の 2/3 に触り、1 個 約 2.6 MB しか減らなかった (g12a、g12b)。置くきっかけはフォルトだけ (ydk_shadow_fault):
 * 影の上の穴でない粒で、単位がまだなら、その単位を置いてユーザーへ戻す (user_trap を通さない)。
 * 共有領域は入れ子の pmap なので PTE は全プロセスで共有で、「PTE がある = このプロセスが触った」ではない。なので
 * ydk_shadow_take (同期から) では置かない。cut は置いた単位だけホストに置き直させ、置いていない単位は穴の印だけ。
 * ホストは渡された範囲より大きい塊を使わない (uproc.c の uproc_shadow_sync) ので、ホストを呼ぶのはいつも単位ちょうどの
 * 範囲 (か全範囲) にして、ビューが単位の境をまたがないようにする
 */
#include <stdint.h>
#include <kern/debug.h>
#include <kern/task.h>
#include <kern/thread.h>
#include <kern/locks.h>
#include <i386/pmap.h>
#include <i386/pmap_internal.h>
#include <vm/vm_fault.h> /* vm_fault は XNU の中の名前 (vm_fault$XNU_INTERNAL) で呼ぶ (無いとまだ無い記号になった) */
#include <vm/vm_map.h>
#include <vm/vm_map_xnu.h>
#include <vm/vm_map_internal.h>
#include <vm/vm_map_lock_internal.h>
#include <vm/vm_shared_region_xnu.h>
#include <vm/vm_shared_region_internal.h>
#include <vm/vm_object_internal.h> /* simshadow: 地図の項目の object がファイルのものか */
#include <vm/vm_page_internal.h>   /* Phase 1a: page の持ち主の object */
#include <kern/misc_protos.h>      /* copyin */
#include <ydk_xnu/host.h>
#include <ydk_xnu/window.h>
#include <pexpert/pexpert.h>
#include <kern/clock.h>

extern const struct ydk_host_ops *ydk_host;
extern void kprintf(const char *fmt, ...) __printflike(1, 2);
extern void ydk_pmap_sync_lock(pmap_t pmap);
extern void ydk_pmap_sync_unlock(pmap_t pmap);
/* user_ydk.c */
extern uint64_t ydk_user_sync_range(pmap_t pmap, int32_t upid, uint64_t start, uint64_t end);
extern uint64_t ydk_user_sync_range_fresh(pmap_t pmap, int32_t upid, uint64_t start, uint64_t end);
extern int32_t ydk_upid_of(pmap_t pmap);

#define SH_MAX_SIDS 8
/*
 * user_ydk.c の MAX_UPMAP と同じ。前は 256 のまま (MAX_UPMAP だけ 1024 に上げた) で、設定アシスタントの起動で
 * ydkproc が 256 を超えると、後のプロセスは黙って影なしになり、ページを 1 枚ずつ置いていた (install-stage3.md の 7.5)
 */
#define SH_MAX_PM 1024
#define SH_MAX_GRAN YDK_SHADOW_MAXGRAN /* 8GB (host.h) */
#define SH_GRAN (1ULL << YDK_SHADOW_GRAN_SHIFT)
/* 穴がこれより多い (粒の数) か、穴を開けた回数がこれより多い pmap は、影をやめる (ふつうの形に戻す) */
#define SH_MAX_HOLES 4096
#define SH_MAX_CUTS 256
/*
 * 遅延の置きの単位 (mapping の頭から)。既定 2MB (ページの表 1 枚の範囲。Windows はビューの 2MB ごとにページの表 4KB を
 * コミットする)、起動の引数 ydk_shadow_unit_mb=2〜64 (2 の冪)。前の形 (ydk_shadow_lazy=0) では 64MB。
 * 単位の数は、粒の上限の分と、mapping ごとの端数の分 (いちばん小さい 2MB で数える)
 */
#define SH_UNIT_SHIFT_MIN 21
#define SH_MAX_UNITS ((SH_MAX_GRAN >> (SH_UNIT_SHIFT_MIN - YDK_SHADOW_GRAN_SHIFT)) + YDK_SHADOW_MAXMAPS)
static uint32_t sh_ushift = 0; /* 0 はまだ決めていない (lazy_on で決める) */
#define SH_UNIT_SHIFT sh_ushift
#define SH_UNIT (1ULL << sh_ushift)

/* arch 層の数 (ホストが YDK_PERF で出す。shadow.c の stat_names と同じ順) */
enum { ST_PLACED, ST_ADOPT, ST_PLACE_HOLE, ST_SAME, ST_DIFF, ST_REMOVE, ST_PROTECT, ST_PROTECT_CUT, ST_CUT_GRAN,
       ST_DROPPED, ST_FORK, ST_DEAD_SKIP, ST_NOSID, ST_BADSLIDE, ST_UNIT_FAULT, ST_UNIT_FAIL, ST_UNIT_HOT,
       ST_RESYNC, ST_RESYNC_NS };
static uint64_t sh_stats[YDK_SHADOW_NSTATS];

static struct sh_sid {
	uint8_t uuid[16];
	uint64_t slide; /* 版 26: スライドを当てた __DATA_CONST の中身はスライドで決まるので、UUID とスライドで引く */
	int32_t sid;   /* > 0 使える、0 まだ (ホストが作っている)、-1 使えない */
	/* __DATA_CONST の影: 見本を確かめたか、違っていたので使わない (全部の粒を穴にする) か */
	uint8_t dc_checked, dc_bad;
	struct ydk_shadow_desc d;
	uint32_t ubase[YDK_SHADOW_MAXMAPS]; /* mapping ごとの最初の単位の番号 (遅延の置き) */
	uint32_t nunits;
	/*
	 * よく触る単位 (下の hot_place): 単位ごとに、フォルトで置いたプロセスの数 (hits) と、影を持たせたプロセスの数 (nproc)。
	 * 印は付けるだけで減らさない (起動の初めのプロセスの癖も残るが、どの単位も上がるだけなので、置きすぎは多くない)
	 */
	uint32_t hits[SH_MAX_UNITS];
	uint32_t nproc;
} sids[SH_MAX_SIDS];
static int nsids;
static LCK_GRP_DECLARE(ydk_shadow_lck_grp, "ydk_shadow");
static LCK_MTX_DECLARE(ydk_shadow_mtx, &ydk_shadow_lck_grp);

struct ydk_shadow_pm {
	pmap_t pmap;
	int32_t upid;
	int32_t sidx; /* sids[] の番号 */
	uint64_t slide;
	uint64_t lo, hi; /* 影の全体の帯 (スライド後) */
	uint32_t nholes, ncuts;
	uint8_t dead;
	uint8_t prof_done; /* ydk_shadow_byname: 名前の表の単位をまとめて置いた */
	uint8_t dropped;   /* drop_all で影をやめた (全部が穴、ビューは外した)。simshadow が別の影を置き直してよい印 */
	uint8_t nsim;      /* simshadow がこの pmap に置いた回数 (SIM_REPLACE まで。欄を新しい pmap に取った時に 0) */
	/*
	 * Phase 1a の validity の dry-run (ydk_sptab=1): この process で shared page table の答えが使えない所 (4KB の page index)。
	 * sp_all は全部使えない、sp_r は remove / protect で落とした範囲 (8 個まで。溢れたら sp_all)、sp_inv は 1 page ずつの集合
	 * (page fault の入口と出口で足す。kalloc なので sync の錠の外で作る)
	 */
	uint8_t sp_all;
	uint8_t sp_nr;
	struct {
		uint64_t lo, hi;
	} sp_r[8];
	struct sp_inv *sp_inv;
	uint8_t holes[SH_MAX_GRAN / 8];
	/*
	 * arch 層が自分で開けた穴 (set_hole。私的な写し、保護の変更、影をやめた時など)。holes にはホストが足した穴 (Windows が使っている所、
	 * まだ埋まっていない粒) も入るので、band の置き直し (ydk_shadow_fault) はホストが足した穴だけを相手にするために見分ける
	 */
	uint8_t own[SH_MAX_GRAN / 8];
	uint8_t units[(SH_MAX_UNITS + 7) / 8]; /* ホストにビューを置いた単位 (1)。遅延の置き */
};
static struct ydk_shadow_pm shpm[SH_MAX_PM];
static volatile uint32_t sh_active; /* 使っている shpm の数 */
static uint64_t sh_band_upgrade, sh_band_upgrade_fail; /* band: 揃った穴の粒を置き直した回数 (ydk_shadow_fault) */
/*
 * shpm[i] の pmap だけを並べた表と、使ったことのある欄の上端 (上がるだけ)。ydk_shadow_of は umap のたびに呼ばれるので、
 * 1 個 8 KB を超える shpm をまたがず、ここを sh_hi まで探す。欄を取るのはここへの cmpxchg、外すのは NULL を書く
 */
static pmap_t volatile shkey[SH_MAX_PM];
static volatile uint32_t sh_hi;
#define SH_PM_HASH 2048
static int16_t sh_hash[SH_PM_HASH];
static volatile uint64_t sh_glo = UINT64_MAX, sh_ghi; /* どの影の帯も含む範囲 (広がるだけ) */

/* shadow_same のロックフリーキャッシュ (読み取り専用共有キャッシュ物理ページの 4KB 比較 2.17 µs/回を省く。12-14) */
#define SH_SAME_CACHE 32768
static struct {
	uint64_t tag;
	uint64_t pa;
	uint64_t fp;
} sh_same_cache[SH_SAME_CACHE];

static inline uint64_t
sh_page_fp(uint64_t kva)
{
	const uint64_t *w = (const uint64_t *)(uintptr_t)kva;
	return w[0] ^ (w[128] * 0x9e3779b97f4a7c15ull) ^ (w[256] * 0xbf58476d1ce4e5b9ull) ^ (w[511] * 0x94d049bb133111ebull);
}

/*
 * 試すため: 起動の引数 ydk_shadow_inject=N で、比べて同じだったものを N 回に 1 回「違う」とみなす (穴を開ける道、
 * 塊を置き直す道、穴の中に 4KB を置く道、影をやめる道を通す)。そのときは穴を開けた回数が 16 を超えた pmap の影をやめる
 */
static uint32_t sh_inject = UINT32_MAX, sh_inject_cnt, sh_max_cuts = SH_MAX_CUTS;

static int
inject_hit(void)
{
	if (sh_inject == UINT32_MAX) {
		uint32_t v = 0;
		(void)PE_parse_boot_argn("ydk_shadow_inject", &v, sizeof(v));
		sh_inject = v;
		if (v) {
			sh_max_cuts = 16;
			kprintf("ydk: shadow: ydk_shadow_inject=%u (every %u-th equal page is treated as different)\n", v, v);
		}
	}
	return sh_inject != 0 && ++sh_inject_cnt % sh_inject == 0;
}

static inline int
hole(const struct ydk_shadow_pm *s, uint32_t g)
{
	return (s->holes[g >> 3] >> (g & 7)) & 1;
}

/* 遅延の置き (既定)。起動の引数 ydk_shadow_lazy=0 で、前の形 (影を持たせた時に全範囲を置く) */
static int sh_lazy = -1;

static int
lazy_on(void)
{
	if (sh_lazy < 0) {
		uint32_t v = 1, mb = 2;
		(void)PE_parse_boot_argn("ydk_shadow_lazy", &v, sizeof(v));
		(void)PE_parse_boot_argn("ydk_shadow_unit_mb", &mb, sizeof(mb));
		uint32_t sh = 26;
		if (v) {
			for (sh = SH_UNIT_SHIFT_MIN; sh < 26 && (1u << (sh - 20)) < mb; sh++) {
			}
		}
		sh_ushift = sh;
		sh_lazy = v != 0;
		if (sh_lazy) {
			kprintf("ydk: shadow: lazy placement (views per touched %u MB unit)\n", 1u << (sh - 20));
		} else {
			kprintf("ydk: shadow: eager placement (ydk_shadow_lazy=0)\n");
		}
	}
	return sh_lazy;
}

static inline int
unit_placed(const struct ydk_shadow_pm *s, uint32_t u)
{
	return (s->units[u >> 3] >> (u & 7)) & 1;
}

static inline void
unit_mark(struct ydk_shadow_pm *s, uint32_t u)
{
	s->units[u >> 3] |= (uint8_t)(1u << (u & 7));
}

/*
 * 粒が __DATA_CONST の mapping (版 26) か。__DATA_CONST の穴は「影をやめる」の数 (nholes、ncuts) に入れない:
 * __DATA_CONST を私の写しに替えるプロセス (mprotect、VM_PROT_COPY) は範囲全体 (約 4,900 粒) を穴にするので、数えると
 * SH_MAX_HOLES を超えて __TEXT と __LINKEDIT の影までやめていた (g7f で 37 個)
 */
static bool
gran_is_dc(const struct ydk_shadow_pm *s, uint32_t g)
{
	const struct ydk_shadow_desc *d = &sids[s->sidx].d;
	for (uint32_t i = 0; i < d->nmaps; i++) {
		uint32_t n = (uint32_t)(d->maps[i].size >> YDK_SHADOW_GRAN_SHIFT);
		if (g >= d->maps[i].gbase && g < d->maps[i].gbase + n) {
			/* YDK_SHADOW_MAP_RAW (シミュレーターのキャッシュの書ける mapping) の穴も数えない (dyld_sim が書くたびに穴になる) */
			return (d->maps[i].flags & (YDK_SHADOW_MAP_DC | YDK_SHADOW_MAP_RAW)) != 0;
		}
	}
	return false;
}

static inline int
set_hole(struct ydk_shadow_pm *s, uint32_t g)
{
	s->own[g >> 3] |= (uint8_t)(1u << (g & 7));
	if (hole(s, g)) {
		return 0;
	}
	s->holes[g >> 3] |= (uint8_t)(1u << (g & 7));
	if (!gran_is_dc(s, g)) {
		s->nholes++;
	}
	return 1;
}

static int
enabled(void)
{
	return ydk_host->version >= 24 && ydk_host->shadow_enabled && ydk_host->shadow_open != NULL;
}

/* 影の粒の番号と、その mapping の保護。影の外なら -1 */
static int64_t
gran_of(const struct ydk_shadow_pm *s, uint64_t va, uint32_t *prot)
{
	if (va < s->lo || va >= s->hi) {
		return -1;
	}
	const struct ydk_shadow_desc *d = &sids[s->sidx].d;
	for (uint32_t i = 0; i < d->nmaps; i++) {
		uint64_t a = d->maps[i].addr + s->slide;
		if (va >= a && va < a + d->maps[i].size) {
			if (prot) {
				*prot = d->maps[i].prot;
			}
			return (int64_t)d->maps[i].gbase + (int64_t)((va - a) >> YDK_SHADOW_GRAN_SHIFT);
		}
	}
	return -1;
}

/* pmap の影 (無ければ NULL)。同期の錠を持って呼ぶ */
struct ydk_shadow_pm *ydk_shadow_of(pmap_t pmap);
struct ydk_shadow_pm *
ydk_shadow_of(pmap_t pmap)
{
	if (sh_active == 0) {
		return NULL;
	}
	uint32_t h = (uint32_t)((((uintptr_t)pmap >> 6) * 0x9e3779b97f4a7c15ull) >> 53) & (SH_PM_HASH - 1);
	int16_t c = __atomic_load_n(&sh_hash[h], __ATOMIC_RELAXED);
	if (c > 0 && shkey[c - 1] == pmap) {
		return &shpm[c - 1];
	}
	uint32_t hi = __atomic_load_n(&sh_hi, __ATOMIC_ACQUIRE);
	for (uint32_t i = 0; i < hi; i++) {
		if (shkey[i] == pmap) {
			__atomic_store_n(&sh_hash[h], (int16_t)(i + 1), __ATOMIC_RELAXED);
			return &shpm[i];
		}
	}
	return NULL;
}

static int
sh_same_fast(int32_t sid, uint64_t unslid_va, uint64_t pa)
{
	if (inject_hit()) {
		return 0;
	}
	uint64_t kva = YDK_PHYSMAP_BASE + pa;
	uint64_t pg = unslid_va >> 12;
	uint64_t tag = ((uint64_t)(uint32_t)sid << 40) | (pg & 0xffffffffffull);
	uint32_t idx = (uint32_t)((pg * 0x9e3779b97f4a7c15ull) >> 49) & (SH_SAME_CACHE - 1);
	uint64_t fp = sh_page_fp(kva);
	if (fp != 0 && __atomic_load_n(&sh_same_cache[idx].tag, __ATOMIC_ACQUIRE) == tag) {
		uint64_t cpa = __atomic_load_n(&sh_same_cache[idx].pa, __ATOMIC_RELAXED);
		uint64_t cfp = __atomic_load_n(&sh_same_cache[idx].fp, __ATOMIC_RELAXED);
		if (cpa == pa && cfp == fp && __atomic_load_n(&sh_same_cache[idx].tag, __ATOMIC_ACQUIRE) == tag) {
			return 1;
		}
	}
	int r = ydk_host->shadow_same(sid, unslid_va, kva);
	if (r == 1 && fp != 0) {
		__atomic_store_n(&sh_same_cache[idx].tag, 0, __ATOMIC_RELEASE);
		__atomic_store_n(&sh_same_cache[idx].pa, pa, __ATOMIC_RELAXED);
		__atomic_store_n(&sh_same_cache[idx].fp, fp, __ATOMIC_RELAXED);
		__atomic_store_n(&sh_same_cache[idx].tag, tag, __ATOMIC_RELEASE);
	}
	return r;
}

static uint32_t
pte_prot_bits(uint64_t pte)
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

extern void proc_selfname(char *buf, int size);
static void drop_all(struct ydk_shadow_pm *s, uint64_t lo, uint64_t hi, uint32_t n, int whole_remove);
static int sim_on(void);
static void sim_maybe_attach(pmap_t pmap, uint64_t va);
static void sp_dump(void);
static void sp_reset(struct ydk_shadow_pm *s);
static void sp_cut(struct ydk_shadow_pm *s, uint64_t start, uint64_t end);
static void sp_destroyed(struct ydk_shadow_pm *s);
/* 今の cut を呼んだ口 (drop_all の行に出す。調べるため。別の pmap と競っても行が混ざるだけ) */
static const char *volatile sh_cut_why = "?";

/*
 * [lo, hi) に掛かる影の粒を穴にし、ホストに置き直させ、穴になった所の PTE のあるページ (影に任せていたもの) を
 * ydkproc に写す。同期の錠を持って呼ぶ
 */
static void cut_ex(struct ydk_shadow_pm *s, uint64_t lo, uint64_t hi, int remove);

static void
cut(struct ydk_shadow_pm *s, uint64_t lo, uint64_t hi)
{
	cut_ex(s, lo, hi, 0);
}

/* remove: pmap_remove の口から (範囲の PTE と私的なページはこの後全部消える) */
static void
cut_ex(struct ydk_shadow_pm *s, uint64_t lo, uint64_t hi, int remove)
{
	/* 影の帯をまるごと外す remove か (simshadow が別の影を置き直してよいのは、この時だけ) */
	int whole_remove = remove && lo <= s->lo && hi >= s->hi;
	lo &= ~(SH_GRAN - 1);
	hi = (hi + SH_GRAN - 1) & ~(SH_GRAN - 1);
	if (lo < s->lo) {
		lo = s->lo;
	}
	if (hi > s->hi) {
		hi = s->hi;
	}
	if (hi <= lo) {
		return;
	}
	uint32_t n = 0, n_other = 0;
	const struct ydk_shadow_desc *d = &sids[s->sidx].d;
	for (uint32_t i = 0; i < d->nmaps; i++) {
		uint64_t a = d->maps[i].addr + s->slide, e = a + d->maps[i].size;
		uint64_t c0 = lo > a ? lo : a, c1 = hi < e ? hi : e;
		for (uint64_t v = c0; v < c1; v += SH_GRAN) {
			uint32_t k = (uint32_t)set_hole(s, d->maps[i].gbase + (uint32_t)((v - a) >> YDK_SHADOW_GRAN_SHIFT));
			n += k;
			if (!(d->maps[i].flags & (YDK_SHADOW_MAP_DC | YDK_SHADOW_MAP_RAW))) {
				n_other += k;
			}
		}
	}
	if (n == 0) {
		return;
	}
	sh_stats[ST_CUT_GRAN] += n;
	/* __DATA_CONST だけの切り込みは、やめる数に入れない (gran_is_dc) */
	if (s->nholes > SH_MAX_HOLES || (n_other != 0 && ++s->ncuts > sh_max_cuts)) {
		drop_all(s, lo, hi, n, whole_remove);
		return;
	}
	/*
	 * ホストに置き直させるのは、ビューを置いた単位だけ (置いていない単位をホストに渡すと、掛かった塊が丸ごと置かれて
	 * 単位の印とずれる)。ホストが塊を置き直せずに穴を足したら (どの粒かはビットにある)、その単位を写し直す。写さないと、
	 * 影に任せていた PTE のあるページにビューも 4KB も無く、フォルトが回り続ける。単位はホストの塊をちょうど含むので、
	 * 足された穴は単位の中にある
	 */
	uint64_t redo_lo[4], redo_hi[4];
	int nredo = 0, redo_all = 0;
	for (uint32_t i = 0; i < d->nmaps; i++) {
		uint64_t a = d->maps[i].addr + s->slide, e = a + d->maps[i].size;
		uint64_t c0 = lo > a ? lo : a, c1 = hi < e ? hi : e;
		if (c1 <= c0) {
			continue;
		}
		for (uint64_t k = (c0 - a) >> SH_UNIT_SHIFT; a + (k << SH_UNIT_SHIFT) < c1; k++) {
			if (!unit_placed(s, sids[s->sidx].ubase[i] + (uint32_t)k)) {
				continue;
			}
			/*
			 * 単位ちょうどの範囲で呼ぶ (ホストは範囲より大きい塊を使わないので、単位の外のビューに触らない。単位の中の
			 * ビューは、どれも同じ単位の範囲の呼びで置いたもの)
			 */
			uint64_t ulo = a + (k << SH_UNIT_SHIFT), uhi = ulo + SH_UNIT < e ? ulo + SH_UNIT : e;
			int32_t r = ydk_host->ushadow_sync(s->upid, sids[s->sidx].sid, s->slide, ulo, uhi - ulo, s->holes);
			if (r < 0) {
				kprintf("ydk: shadow: ushadow_sync failed (upid %d)\n", s->upid);
			}
			if (r != 0) {
				if (nredo < 4) {
					redo_lo[nredo] = ulo;
					redo_hi[nredo] = uhi;
					nredo++;
				} else {
					redo_all = 1;
				}
			}
		}
	}
	/* 穴にした所の PTE のあるページ (影に任せていたもの) を写す。置いていない単位の分も要る */
	ydk_user_sync_range(s->pmap, s->upid, lo, hi);
	if (redo_all) {
		for (uint32_t i = 0; i < d->nmaps; i++) {
			uint64_t a = d->maps[i].addr + s->slide, e = a + d->maps[i].size;
			if (hi > a && lo < e) {
				ydk_user_sync_range(s->pmap, s->upid, a, e);
			}
		}
		return;
	}
	for (int k = 0; k < nredo; k++) {
		ydk_user_sync_range(s->pmap, s->upid, redo_lo[k], redo_hi[k]);
	}
}

/*
 * 単位を置いた時にホストが穴を足した (Windows が使っている所、YDK_DSCFILL=sim のまだ埋まっていない粒): その単位の PTE の
 * あるページを写す。回数と時間を数える (ホストが YDK_PERF と dscfill の様子で出す)
 */
static void
resync_unit(struct ydk_shadow_pm *s, uint64_t ulo, uint64_t uhi)
{
	/* 2MB 単位の中に有効な PDE が 1 つも無ければ写す PTE が 0 なので即返す (12-14) */
	int any_pde = 0;
	for (uint64_t va = ulo; va < uhi;) {
		pml4_entry_t *l4 = pmap64_pml4(s->pmap, va);
		if (l4 == NULL || !(*l4 & INTEL_PTE_VALID)) {
			uint64_t e4 = (va + NBPML4) & ~(NBPML4 - 1);
			va = (e4 > uhi || e4 == 0) ? uhi : e4;
			continue;
		}
		pdpt_entry_t *l3 = pmap64_pdpt(s->pmap, va);
		if (l3 == NULL || !(*l3 & INTEL_PTE_VALID)) {
			uint64_t e3 = (va + NBPDPT) & ~(NBPDPT - 1);
			va = (e3 > uhi || e3 == 0) ? uhi : e3;
			continue;
		}
		pd_entry_t *l2 = pmap_pde(s->pmap, va);
		if (l2 != NULL && (*l2 & INTEL_PTE_VALID)) {
			any_pde = 1;
			break;
		}
		uint64_t e2 = (va + NBPD) & ~(NBPD - 1);
		va = (e2 > uhi || e2 == 0) ? uhi : e2;
	}
	if (!any_pde) {
		return;
	}
	uint64_t t0 = mach_absolute_time();
	/* ホストが穴を足した単位に既存の valid PTE だけを写す (fresh=1: 空の 2MB に対する不要な uunmap を省く。12-14) */
	ydk_user_sync_range_fresh(s->pmap, s->upid, ulo, uhi);
	uint64_t ns = 0;
	absolutetime_to_nanoseconds(mach_absolute_time() - t0, &ns);
	sh_stats[ST_RESYNC]++;
	sh_stats[ST_RESYNC_NS] += ns;
}

/* この pmap の影をやめる: 全部を穴にし、ビューを外し、PTE のあるページを写す */
static uint64_t drop_ns_sum, drop_pages_sum;

static void
drop_all(struct ydk_shadow_pm *s, uint64_t lo, uint64_t hi, uint32_t n, int whole_remove)
{
	sh_stats[ST_DROPPED]++;
	const struct ydk_shadow_desc *d = &sids[s->sidx].d;
	uint32_t holes0 = s->nholes;
	for (uint32_t g = 0; g < d->ngran; g++) {
		(void)set_hole(s, g);
	}
	uint64_t t0 = mach_absolute_time();
	(void)ydk_host->ushadow_sync(s->upid, sids[s->sidx].sid, s->slide, s->lo, s->hi - s->lo, s->holes);
	/*
	 * ydk_simshadow: 全部が穴の呼びでホストはビューを全部外した。単位の印も消す (後で iPad のキャッシュの影を置く時に
	 * 「前のビューが残る」と見て全部を置く形にしない)。別の影を置き直してよい印 (dropped) は、影の帯をまるごと外す
	 * remove の時だけ立てる (dyld_sim が macOS の共有領域を外す時)。ほかの理由 (protect、書き込み、帯の一部の remove) で
	 * やめた pmap に置き直すと、穴の履歴 (私的に書き換えたページ) を捨てて元の中身を見せうる (advisor、12-11)。既定の道は前のまま
	 */
	if (sim_on()) {
		memset(s->units, 0, sizeof(s->units));
		/*
		 * dyld_sim は macOS の共有領域を mmap(MAP_FIXED) で 1 GB ずつ上書きするので、帯をまるごと外す remove は来ない
		 * (12-11 の 111802: xpcproxy_sim が置き直されず 48 万回フォルトした)。置き直しの安全は sim_collect_bad の確かめ
		 * (写しの無いファイルの object で、保護が影の保護を含む所だけ) で守り、回数は pmap ごとに SIM_REPLACE まで
		 */
		s->dropped = 1;
		(void)whole_remove;
	}
	uint64_t pages = ydk_user_sync_range(s->pmap, s->upid, s->lo, s->hi);
	uint64_t ns = 0;
	absolutetime_to_nanoseconds(mach_absolute_time() - t0, &ns);
	uint64_t nsum = __atomic_add_fetch(&drop_ns_sum, ns, __ATOMIC_RELAXED);
	uint64_t psum = __atomic_add_fetch(&drop_pages_sum, pages, __ATOMIC_RELAXED);
	char name[24];
	proc_selfname(name, sizeof(name));
	/*
	 * 何が切ったか (口、範囲、その切りで穴にした粒、切る前の穴) と、やめる時に写したページと時間 (と今までの合計)。
	 * 12-11: シミュレーターの process で 1 回の起動に 559 回出て、iPad の起動の区間の umap が 1,435 万回あった
	 */
	kprintf("ydk: shadow: too many holes in upid %d (%u granules, %u cuts); dropping its shared cache views "
	    "[%s %s %#llx-%#llx +%u holes (now %u), synced %llu pages in %llu us; total %llu pages %llu ms]\n", s->upid,
	    s->nholes, s->ncuts, name, sh_cut_why, (unsigned long long)lo, (unsigned long long)hi, n, holes0,
	    (unsigned long long)pages, (unsigned long long)(ns / 1000), (unsigned long long)psum,
	    (unsigned long long)(nsum / 1000000));
}

/*
 * user_ydk.c の同期から: PTE のある va のページ。影に任せる (ホストに置かない) なら 1、ふつうに置くなら 0。
 * 違っていて穴を開けた (va を含む粒は写し終えた) なら 2 で、*next に続きの番地を返す
 */
int ydk_shadow_take(struct ydk_shadow_pm *s, uint64_t va, uint64_t pte, uint64_t *next);
bool ydk_shadow_in_chunk(const struct ydk_shadow_pm *s, uint64_t va);
bool
ydk_shadow_in_chunk(const struct ydk_shadow_pm *s, uint64_t va)
{
	if (s == NULL) {
		return false;
	}
	uint64_t c0 = va & ~0xffffull;
	return c0 + 0x10000ull > s->lo && c0 < s->hi;
}

int
ydk_shadow_take(struct ydk_shadow_pm *s, uint64_t va, uint64_t pte, uint64_t *next)
{
	if (s == NULL) {
		return 0;
	}
	uint32_t prot = 0;
	int64_t g = gran_of(s, va, &prot);
	if (g < 0 || hole(s, (uint32_t)g)) {
		return 0;
	}
	if (s->dead) {
		/* 壊す地図: 影はそのまま残すので、影の上には置かない (置くとホストが断って panic になる) */
		return 1;
	}
	uint64_t pa = pte_to_pa(pte);
	if ((pte_prot_bits(pte) & ~prot) == 0 && sh_same_fast(sids[s->sidx].sid, va - s->slide, pa) == 1) {
		sh_stats[ST_SAME]++;
		return 1;
	}
	sh_stats[ST_DIFF]++;
	uint64_t glo = va & ~(SH_GRAN - 1);
	sh_cut_why = "take";
	cut(s, glo, glo + SH_GRAN);
	*next = glo + SH_GRAN;
	return 2;
}

/*
 * 名前ごとに前に踏んだ単位をまとめて置く (起動の引数 ydk_shadow_byname=1。既定 0。利用者「フォルトを減らしまくって」12-06)。
 * フォルトで置いた単位を、プロセスの名前 (p_comm) と影ごとの表に覚える。そのプロセスで初めて単位をフォルトで置く時に、
 * 同じ名前の表の単位をまとめて置く。速さの記録 (093014) では、起動からシステム終了までにフォルトで置いた単位が 20 万回で、
 * xpcproxy (542 個) のように同じ名前を何度も立ち上げるものが多い。表は 1,024 個 (あふれたら覚えない)。前の起動の表を読む形で、フォルトで置いた単位が 19 万 5 千 → 14 万 1 千回
 */
extern void proc_selfname(char *buf, int size);
#define SH_PROF 4096 /* 12-14: 1024 が満杯になり新規プロセス (ubench 等) が覚えられなくなっていたため 4096 に拡張 + あふれ置換 */
struct sh_prof {
	uint64_t key; /* 名前のハッシュと共有キャッシュの UUID (0 は空き) */
	uint8_t bits[(SH_MAX_UNITS + 7) / 8];
};
/*
 * 表はシステム終了の時にホストへ残し (host ops 版 35 の blob_put、rtpatch の blob-shprof.bin)、次の起動で初めて引く時に読む。
 * 単位の大きさと数が違えば読まない。旧版 YDKSHPF1 (1024 枠) も起動時に新表 (4096 枠) へ引き継ぐ
 */
#define SH_PROF_MAGIC_V1 "YDKSHPF1"
#define SH_PROF_MAGIC "YDKSHPF2"
#define SH_PROF_V1 1024
struct sh_prof_file_v1 {
	char magic[8];
	uint32_t ushift, maxunits;
	struct sh_prof p[SH_PROF_V1];
};
static struct sh_prof_file {
	char magic[8];
	uint32_t ushift, maxunits;
	struct sh_prof p[SH_PROF];
} sh_proff;
static volatile int sh_prof_loaded; /* 0 まだ、1 読んでいる、2 済み */
static int sh_byname = -1;
static uint64_t sh_prof_placed;

static void
prof_load(void)
{
	int z = 0;
	if (!__atomic_compare_exchange_n(&sh_prof_loaded, &z, 1, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
		return;
	}
	if (ydk_host->version >= 35 && ydk_host->blob_get != NULL) {
		static struct sh_prof_file tmp;
		int64_t n = ydk_host->blob_get("shprof", &tmp, sizeof(tmp));
		if (n == (int64_t)sizeof(tmp) && memcmp(tmp.magic, SH_PROF_MAGIC, 8) == 0 && tmp.ushift == SH_UNIT_SHIFT &&
		    tmp.maxunits == SH_MAX_UNITS) {
			memcpy(&sh_proff, &tmp, sizeof(tmp));
			uint32_t used = 0;
			for (int i = 0; i < SH_PROF; i++) {
				used += sh_proff.p[i].key != 0;
			}
			kprintf("ydk: shadow: ydk_shadow_byname: read %u names from the previous boot\n", used);
		} else if (n == (int64_t)sizeof(struct sh_prof_file_v1) && memcmp(tmp.magic, SH_PROF_MAGIC_V1, 8) == 0 &&
		    tmp.ushift == SH_UNIT_SHIFT && tmp.maxunits == SH_MAX_UNITS) {
			const struct sh_prof_file_v1 *v1 = (const struct sh_prof_file_v1 *)&tmp;
			uint32_t migrated = 0;
			for (int i = 0; i < SH_PROF_V1; i++) {
				uint64_t h = v1->p[i].key;
				if (h == 0) {
					continue;
				}
				for (uint32_t k = 0; k < SH_PROF; k++) {
					struct sh_prof *dst = &sh_proff.p[(uint32_t)((h >> 9) + k) & (SH_PROF - 1)];
					if (dst->key == 0 || dst->key == h) {
						memcpy(dst, &v1->p[i], sizeof(*dst));
						migrated++;
						break;
					}
				}
			}
			kprintf("ydk: shadow: ydk_shadow_byname: migrated %u names from v1 table (1024 -> %d)\n", migrated, SH_PROF);
		}
	}
	__atomic_store_n(&sh_prof_loaded, 2, __ATOMIC_RELEASE);
}

static void sc_dump(void);
/* システム終了の時に (replay_ydk.c の ydk_replay_dump から) */
void ydk_shadow_prof_save(void);
void
ydk_shadow_prof_save(void)
{
	sp_dump(); /* Phase 1a の数 (ydk_sptab=1 の時だけ) */
	sc_dump(); /* simshadow の process で外した呼び出し (ydk_simcut=1 の時だけ) */
	extern void ydk_band_dump(void);
	ydk_band_dump(); /* band_ydk.c (ydk_band=1 の時だけ) */
	if (sh_band_upgrade || sh_band_upgrade_fail) {
		printf("ydk: band: 揃った穴の粒を置き直した %llu 回 (揃っていなかった %llu 回)\n", sh_band_upgrade, sh_band_upgrade_fail);
	}
	/*
	 * 調べ (12-11、影をゲストの RAM に置く案の関門): この起動で、どれかの process がフォルトで置いた単位 (hits > 0) の数と大きさ。
	 * 影の中身を RAM に固定して置くなら、この量が要る (__DATA_CONST の印の mapping は分けて出す)
	 */
	for (int i = 0; i < nsids; i++) {
		const struct sh_sid *e = &sids[i];
		if (e->sid <= 0) {
			continue;
		}
		uint64_t n = 0, bytes = 0, n_dc = 0, bytes_dc = 0;
		for (uint32_t k = 0; k < e->d.nmaps && k < YDK_SHADOW_MAXMAPS; k++) {
			uint64_t sz = e->d.maps[k].size;
			uint32_t nu = (uint32_t)((sz + SH_UNIT - 1) >> SH_UNIT_SHIFT);
			for (uint32_t u = 0; u < nu; u++) {
				if (e->ubase[k] + u >= SH_MAX_UNITS || __atomic_load_n(&e->hits[e->ubase[k] + u], __ATOMIC_RELAXED) == 0) {
					continue;
				}
				uint64_t ub = (uint64_t)u << SH_UNIT_SHIFT, len = sz - ub < SH_UNIT ? sz - ub : SH_UNIT;
				if (e->d.maps[k].flags & YDK_SHADOW_MAP_DC) {
					n_dc++;
					bytes_dc += len;
				} else {
					n++;
					bytes += len;
				}
			}
		}
		kprintf("ydk: shadow: touched units (sid %d, uuid %02x%02x%02x%02x): %llu units %llu MB, __DATA_CONST %llu units %llu MB, "
		    "%u processes\n", e->sid, e->uuid[0], e->uuid[1], e->uuid[2], e->uuid[3], (unsigned long long)n,
		    (unsigned long long)(bytes >> 20), (unsigned long long)n_dc, (unsigned long long)(bytes_dc >> 20), e->nproc);
	}
	if (sh_byname <= 0 || sh_prof_loaded != 2 || ydk_host->version < 35 || ydk_host->blob_put == NULL) {
		return;
	}
	memcpy(sh_proff.magic, SH_PROF_MAGIC, 8);
	sh_proff.ushift = SH_UNIT_SHIFT;
	sh_proff.maxunits = SH_MAX_UNITS;
	int64_t r = ydk_host->blob_put("shprof", &sh_proff, sizeof(sh_proff));
	kprintf("ydk: shadow: ydk_shadow_byname: saved the unit table (%s, placed %llu units from it this boot)\n", r == 0 ? "ok" : "failed",
	    (unsigned long long)sh_prof_placed);
}

static struct sh_prof *
prof_for(int sidx, int create)
{
	if (sh_prof_loaded != 2) {
		prof_load();
		if (sh_prof_loaded != 2) {
			return NULL; /* ほかのスレッドが読んでいる */
		}
	}
	char name[17] = "";
	proc_selfname(name, sizeof(name));
	uint64_t h = 0xcbf29ce484222325ull;
	for (int i = 0; i < 16; i++) {
		h = (h ^ sids[sidx].uuid[i]) * 0x100000001b3ull; /* 共有キャッシュ (起動をまたいで同じ。影の番号は起動ごと) */
	}
	for (int i = 0; i < 16 && name[i]; i++) {
		h = (h ^ (uint8_t)name[i]) * 0x100000001b3ull;
	}
	h |= 1;
	for (uint32_t k = 0; k < SH_PROF; k++) {
		struct sh_prof *p = &sh_proff.p[(uint32_t)((h >> 9) + k) & (SH_PROF - 1)];
		uint64_t cur = __atomic_load_n(&p->key, __ATOMIC_ACQUIRE);
		if (cur == h) {
			return p;
		}
		if (cur == 0) {
			if (!create) {
				return NULL;
			}
			uint64_t z = 0;
			if (__atomic_compare_exchange_n(&p->key, &z, h, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE) || z == h) {
				return p;
			}
		}
	}
	/* 満杯でも諦めず、自分のハッシュ位置の古い枠を置き換える */
	if (create) {
		struct sh_prof *vic = &sh_proff.p[(uint32_t)(h >> 9) & (SH_PROF - 1)];
		memset(vic->bits, 0, sizeof(vic->bits));
		__atomic_store_n(&vic->key, h, __ATOMIC_RELEASE);
		return vic;
	}
	return NULL;
}

/* 複数の 2MB 単位を 1 回の ushadow_sync_units で一括確認・配置する (版 41。同期の錠の中で) */
#define SH_BATCH_MAX 128
static void
batch_sync_units(struct ydk_shadow_pm *s, struct sh_sid *e, const uint64_t *ranges, uint32_t nr, int count_prof)
{
	if (nr == 0) {
		return;
	}
	int32_t res[SH_BATCH_MAX];
	if (ydk_host->version >= 41 && ydk_host->ushadow_sync_units != NULL) {
		struct ydk_sh_units_req req = {
			.upid = s->upid,
			.sid = e->sid,
			.slide = s->slide,
			.ranges = ranges,
			.nranges = nr,
			.pad = 0,
			.holes = s->holes,
			.res = res,
		};
		(void)ydk_host->ushadow_sync_units(&req);
	} else {
		for (uint32_t j = 0; j < nr; j++) {
			res[j] = ydk_host->ushadow_sync(s->upid, e->sid, s->slide, ranges[2 * j], ranges[2 * j + 1], s->holes);
		}
	}
	for (uint32_t j = 0; j < nr; j++) {
		uint64_t ulo = ranges[2 * j], uhi = ulo + ranges[2 * j + 1];
		if (res[j] < 0) {
			cut(s, ulo, uhi);
		} else if (res[j] > 0) {
			resync_unit(s, ulo, uhi);
		}
		sh_stats[ST_UNIT_HOT]++;
		if (count_prof) {
			sh_prof_placed++;
		}
	}
}

/* 表の単位をまとめて置く (同期の錠の中で。hot_place と同じ置き方) */
static void
prof_place(struct ydk_shadow_pm *s)
{
	struct sh_prof *p = prof_for(s->sidx, 0);
	if (p == NULL) {
		return;
	}
	struct sh_sid *e = &sids[s->sidx];
	const struct ydk_shadow_desc *d = &e->d;
	uint64_t ranges[2 * SH_BATCH_MAX];
	uint32_t nr = 0;
	for (uint32_t i = 0; i < d->nmaps; i++) {
		uint64_t a = d->maps[i].addr + s->slide, sz = d->maps[i].size, e2 = a + sz;
		uint32_t nu = (uint32_t)((sz + SH_UNIT - 1) >> SH_UNIT_SHIFT);
		for (uint32_t k = 0; k < nu; k++) {
			uint32_t un = e->ubase[i] + k;
			if (unit_placed(s, un) || !((__atomic_load_n(&p->bits[un >> 3], __ATOMIC_RELAXED) >> (un & 7)) & 1)) {
				continue;
			}
			uint64_t ulo = a + ((uint64_t)k << SH_UNIT_SHIFT), uhi = ulo + SH_UNIT < e2 ? ulo + SH_UNIT : e2;
			uint32_t g0 = d->maps[i].gbase + (uint32_t)((ulo - a) >> YDK_SHADOW_GRAN_SHIFT);
			uint32_t ng = (uint32_t)((uhi - ulo) >> YDK_SHADOW_GRAN_SHIFT), gk;
			for (gk = 0; gk < ng && hole(s, g0 + gk); gk++) {
			}
			if (gk == ng) {
				continue;
			}
			unit_mark(s, un);
			ranges[2 * nr] = ulo;
			ranges[2 * nr + 1] = uhi - ulo;
			nr++;
			if (nr == SH_BATCH_MAX) {
				batch_sync_units(s, e, ranges, nr, 1);
				nr = 0;
			}
		}
	}
	batch_sync_units(s, e, ranges, nr, 1);
}

static void
prof_note(int sidx, uint32_t un)
{
	struct sh_prof *p = prof_for(sidx, 1);
	if (p != NULL) {
		__atomic_fetch_or(&p->bits[un >> 3], (uint8_t)(1u << (un & 7)), __ATOMIC_RELAXED);
	}
}

/*
 * user_ydk.c のフォルトの口から (user_trap の前。錠は持たずに): 影の上の穴でない粒で、その単位にまだビューを置いて
 * いなければ置いて 1 を返す (ユーザーへそのまま戻り、もう一度触る。書き込みなら次のフォルトがふつうの道へ行く)。
 * それ以外は 0 (ふつうに user_trap へ)。置けなかった時は単位を穴にして写し、0 を返す (同じフォルトが回り続けない)
 */
extern int ydk_band_ready(int sidx, uint32_t g); /* band_ydk.c: band の粒が揃い、ビューにしてよいか */

int ydk_shadow_fault(pmap_t pmap, uint64_t va);
int
ydk_shadow_fault(pmap_t pmap, uint64_t va)
{
	if (sh_active == 0 || va < sh_glo || va >= sh_ghi || pmap == kernel_pmap || sh_lazy == 0) {
		return 0;
	}
	/* ydk_simshadow: シミュレーターの process で、dyld_sim が貼った iPad のキャッシュに影をまだ置いていなければ置く */
	sim_maybe_attach(pmap, va);
	ydk_pmap_sync_lock(pmap);
	struct ydk_shadow_pm *s = ydk_shadow_of(pmap);
	if (s == NULL || s->dead || va < s->lo || va >= s->hi) {
		ydk_pmap_sync_unlock(pmap);
		return 0;
	}
	const struct ydk_shadow_desc *d = &sids[s->sidx].d;
	int placed = 0;
	for (uint32_t i = 0; i < d->nmaps; i++) {
		uint64_t a = d->maps[i].addr + s->slide, e = a + d->maps[i].size;
		if (va < a || va >= e) {
			continue;
		}
		uint32_t g = d->maps[i].gbase + (uint32_t)((va - a) >> YDK_SHADOW_GRAN_SHIFT);
		uint64_t k = (va - a) >> SH_UNIT_SHIFT;
		uint32_t un = sids[s->sidx].ubase[i] + (uint32_t)k;
		if (sh_byname < 0) {
			uint32_t bn = 0;
			(void)PE_parse_boot_argn("ydk_shadow_byname", &bn, sizeof(bn));
			sh_byname = bn != 0;
		}
		if (sh_byname > 0 && !s->prof_done && !hole(s, g) && !unit_placed(s, un)) {
			/* このプロセスで初めてフォルトで置く: 同じ名前の表の単位をまとめて置く */
			s->prof_done = 1;
			prof_place(s);
			if (unit_placed(s, un) && !hole(s, g)) {
				placed = 1; /* 今置いた単位: ユーザーへ戻ってもう一度触る */
				break;
			}
		}
		/*
		 * band (起動の引数 ydk_band=1。band_ydk.c): ホストが「まだ揃っていない」と足した穴の粒が、その後揃っていたら置き直す。
		 * 穴の印を消し、その粒の 4KB の map を外し、粒のビューを置く (ユーザーへ戻ってもう一度触る)。arch 層が自分で開けた穴
		 * (own。私的な写しなど) は相手にしない。ホストがまた穴を足したら (揃っていなかった)、印を戻して PTE のあるページを写す
		 */
		if (hole(s, g) && !((s->own[g >> 3] >> (g & 7)) & 1) && unit_placed(s, un) && ydk_band_ready(s->sidx, g)) {
			uint64_t glo = a + ((uint64_t)(g - d->maps[i].gbase) << YDK_SHADOW_GRAN_SHIFT);
			uint64_t ghi = glo + (1ull << YDK_SHADOW_GRAN_SHIFT);
			s->holes[g >> 3] &= (uint8_t)~(1u << (g & 7));
			(void)ydk_host->uunmap(s->upid, glo, ghi - glo);
			int32_t r = ydk_host->ushadow_sync(s->upid, sids[s->sidx].sid, s->slide, glo, ghi - glo, s->holes);
			if (r != 0 || hole(s, g)) {
				s->holes[g >> 3] |= (uint8_t)(1u << (g & 7));
				resync_unit(s, glo, ghi);
				sh_band_upgrade_fail++;
			} else {
				sh_band_upgrade++;
				placed = 1;
			}
			break;
		}
		if (hole(s, g) || unit_placed(s, un)) {
			break;
		}
		uint64_t ulo = a + (k << SH_UNIT_SHIFT), uhi = ulo + SH_UNIT < e ? ulo + SH_UNIT : e;
		unit_mark(s, un);
		int32_t r = ydk_host->ushadow_sync(s->upid, sids[s->sidx].sid, s->slide, ulo, uhi - ulo, s->holes);
		if (r < 0) {
			/* 置けなかった: 単位を穴にして (ホストに残ったビューも外す)、PTE のあるページを 4KB で写す */
			sh_stats[ST_UNIT_FAIL]++;
			kprintf("ydk: shadow: cannot place a unit (upid %d, %#llx); its granules become holes\n", s->upid,
			    (unsigned long long)ulo);
			cut(s, ulo, uhi);
			break;
		}
		sh_stats[ST_UNIT_FAULT]++;
		__atomic_fetch_add(&sids[s->sidx].hits[un], 1, __ATOMIC_RELAXED);
		if (sh_byname > 0) {
			prof_note(s->sidx, un);
		}
		if (r > 0) {
			/* ホストが穴を足した: その粒の PTE のあるページを写す */
			resync_unit(s, ulo, uhi);
		}
		/* va の粒がホストの足した穴になったなら、ふつうの道へ (写したので、user_trap の後は 4KB で読める) */
		placed = !hole(s, g);
		break;
	}
	ydk_pmap_sync_unlock(pmap);
	return placed;
}

/*
 * よく触る単位を先に置く (遅延の置きの時、影を持たせた直後に。起動の引数 ydk_shadow_hot=割合 (既定 25、0 で切る))。
 * プロセスが立ち上がるたびに dyld が共有キャッシュの dylib の頭を何百か所も読み (forEachLoadCommand)、その単位を
 * 1 つずつフォルトで置いていた: 2MB の単位でプロセス 1 つあたり約 320 回、1 回 100〜200 µs (g12i で 31.6 万回、62 秒)。
 * それまでに影を持たせたプロセスの割合以上が触った単位は、フォルトを待たずに置く。16 プロセスまでは数えるだけ。
 * 単位ごとにホストを呼ぶ (ビューが単位の境をまたがないように)。同期の錠の中で
 */
static uint32_t sh_hot_pct = UINT32_MAX;

static void
hot_place(struct ydk_shadow_pm *s)
{
	if (sh_hot_pct == UINT32_MAX) {
		uint32_t v = 25;
		(void)PE_parse_boot_argn("ydk_shadow_hot", &v, sizeof(v));
		sh_hot_pct = v > 100 ? 100 : v;
	}
	struct sh_sid *e = &sids[s->sidx];
	uint32_t np = __atomic_add_fetch(&e->nproc, 1, __ATOMIC_RELAXED);
	if (sh_hot_pct == 0 || np <= 16) {
		return;
	}
	const struct ydk_shadow_desc *d = &e->d;
	uint64_t need = (uint64_t)np * sh_hot_pct;
	uint64_t ranges[2 * SH_BATCH_MAX];
	uint32_t nr = 0;
	for (uint32_t i = 0; i < d->nmaps; i++) {
		uint64_t a = d->maps[i].addr + s->slide, sz = d->maps[i].size, e2 = a + sz;
		uint32_t nu = (uint32_t)((sz + SH_UNIT - 1) >> SH_UNIT_SHIFT);
		for (uint32_t k = 0; k < nu; k++) {
			uint32_t un = e->ubase[i] + k;
			if (unit_placed(s, un) || (uint64_t)__atomic_load_n(&e->hits[un], __ATOMIC_RELAXED) * 100 < need) {
				continue;
			}
			uint64_t ulo = a + ((uint64_t)k << SH_UNIT_SHIFT), uhi = ulo + SH_UNIT < e2 ? ulo + SH_UNIT : e2;
			/* 単位の粒が全部穴なら置かない (置くものが無い) */
			uint32_t g0 = d->maps[i].gbase + (uint32_t)((ulo - a) >> YDK_SHADOW_GRAN_SHIFT);
			uint32_t ng = (uint32_t)((uhi - ulo) >> YDK_SHADOW_GRAN_SHIFT), gk;
			for (gk = 0; gk < ng && hole(s, g0 + gk); gk++) {
			}
			if (gk == ng) {
				continue;
			}
			unit_mark(s, un);
			ranges[2 * nr] = ulo;
			ranges[2 * nr + 1] = uhi - ulo;
			nr++;
			if (nr == SH_BATCH_MAX) {
				batch_sync_units(s, e, ranges, nr, 0);
				nr = 0;
			}
		}
	}
	batch_sync_units(s, e, ranges, nr, 0);
}

/* sids[] の番号 (UUID とスライドで引く。まだなら -1) */
static int
sid_for(const uint8_t *uuid, uint64_t slide)
{
	int r = -1;
	lck_mtx_lock(&ydk_shadow_mtx);
	int i;
	for (i = 0; i < nsids; i++) {
		if (memcmp(sids[i].uuid, uuid, 16) == 0 && sids[i].slide == slide) {
			break;
		}
	}
	if (i == nsids && nsids < SH_MAX_SIDS) {
		memcpy(sids[i].uuid, uuid, 16);
		sids[i].slide = slide;
		sids[i].sid = 0;
		sids[i].dc_checked = sids[i].dc_bad = 0;
		nsids++;
	}
	if (i < nsids && sids[i].sid == 0) {
		/* まだ: ホストに聞く (初めてならホストが作り始める) */
		struct ydk_shadow_desc d;
		int32_t sid = ydk_host->shadow_open(uuid, slide, &d, sh_stats);
		if (sid > 0) {
			sids[i].d = d;
			/* 単位の番号: mapping ごとに単位の端数を切り上げて並べる (単位の大きさはここで決まる) */
			(void)lazy_on();
			uint32_t nu = 0;
			for (uint32_t k = 0; k < d.nmaps && k < YDK_SHADOW_MAXMAPS; k++) {
				sids[i].ubase[k] = nu;
				nu += (uint32_t)((d.maps[k].size + SH_UNIT - 1) >> SH_UNIT_SHIFT);
			}
			sids[i].nunits = nu;
			if (nu > SH_MAX_UNITS) {
				kprintf("ydk: shadow: too many 64MB units (%u)\n", nu);
				sid = -1;
			}
			if (sid > 0) {
				extern void ydk_band_sid(int sidx, int32_t sid, const struct ydk_shadow_desc *d);
				ydk_band_sid(i, sid, &sids[i].d); /* band_ydk.c (起動の引数 ydk_band=1) */
			}
		}
		sids[i].sid = sid;
	}
	if (i < nsids && sids[i].sid > 0) {
		r = i;
	}
	lck_mtx_unlock(&ydk_shadow_mtx);
	return r;
}

/*
 * 地図の上で、影の範囲のうち共有領域の submap (読める) で覆われていない所 (fork の前に親が VM_PROT_COPY などで
 * 置き換えた所、保護を外した所、穴)。置く前に穴にする。多すぎれば -1 (置かない)
 */
#define SH_MAX_BAD 64
struct sh_bad {
	uint64_t lo, hi;
};

static int
collect_bad(vm_map_t map, vm_map_t srmap, int sidx, uint64_t slide, struct sh_bad *bad, int *nbad)
{
	const struct ydk_shadow_desc *d = &sids[sidx].d;
	int n = 0, r = 0;
	vm_map_ilk_lock_shared(map);
	for (uint32_t i = 0; i < d->nmaps && r == 0; i++) {
		uint64_t a = d->maps[i].addr + slide, e = a + d->maps[i].size;
		for (uint64_t addr = a; addr < e && r == 0;) {
			vm_map_entry_t ent = VM_MAP_ENTRY_NULL;
			bool in = vm_map_lookup_or_next(map, (vm_map_address_t)addr, &ent);
			uint64_t end;
			int good;
			if (in) {
				end = ent->vme_end < e ? ent->vme_end : e;
				good = ent->is_sub_map && VME_SUBMAP(ent) == srmap && (ent->protection & VM_PROT_READ);
			} else {
				end = (ent == vm_map_to_entry(map) || ent->vme_start > e) ? e : ent->vme_start;
				good = 0;
			}
			if (end <= addr) {
				r = -1;
				break;
			}
			if (!good) {
				if (n == SH_MAX_BAD) {
					r = -1;
					break;
				}
				bad[n].lo = addr;
				bad[n].hi = end;
				n++;
			}
			addr = end;
		}
	}
	vm_map_ilk_unlock_shared(map);
	*nbad = n;
	return r;
}

/*
 * pmap に影を置く。bad (collect_bad) の所は穴にする。既にある PTE のページは、中身と保護が同じなら 4KB のビューを
 * 外して影に任せ、違えばその粒を穴にする。同期の錠の中で
 */
static void
place(pmap_t pmap, int32_t upid, int sidx, uint64_t slide, const struct sh_bad *bad, int nbad)
{
	const struct ydk_shadow_desc *d = &sids[sidx].d;
	if (d->nmaps == 0 || d->ngran > SH_MAX_GRAN) {
		return;
	}
	ydk_pmap_sync_lock(pmap);
	struct ydk_shadow_pm *s = ydk_shadow_of(pmap);
	/*
	 * 既に欄のある pmap に置き直す時、前にホストに置いた単位があれば、そのビューはホストに残っている。その時だけ前の形
	 * (全範囲をホストに置き直させ、全単位を置いた扱い) にして、印と実物をそろえる
	 */
	int eager = !lazy_on();
	if (s != NULL) {
		for (uint32_t k = 0; k < sizeof(s->units) && !eager; k++) {
			eager = s->units[k] != 0;
		}
	}
	if (s == NULL) {
		/* 空きの欄を取る (ほかの pmap の place と取り合うので cmpxchg。中身は今の pmap の同期の錠の中でだけ読まれる) */
		for (uint32_t i = 0; i < SH_MAX_PM && s == NULL; i++) {
			pmap_t expected = NULL;
			if (shkey[i] == NULL &&
			    __atomic_compare_exchange_n(&shkey[i], &expected, pmap, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
				s = &shpm[i];
				s->pmap = pmap;
				s->nsim = 0;
				/* 上端を上げてから見えるようにする (ydk_shadow_of は sh_hi まで探す) */
				uint32_t h = __atomic_load_n(&sh_hi, __ATOMIC_RELAXED);
				while (h < i + 1 && !__atomic_compare_exchange_n(&sh_hi, &h, i + 1, false, __ATOMIC_ACQ_REL,
				    __ATOMIC_RELAXED)) {
				}
			}
		}
		if (s == NULL) {
			static volatile uint32_t full_logged;
			if (!__atomic_exchange_n(&full_logged, 1, __ATOMIC_RELAXED)) {
				kprintf("ydk: shadow: the table of %d pmaps is full; upid %d and later processes run without the "
				    "shared cache view (slow)\n", SH_MAX_PM, upid);
			}
			ydk_pmap_sync_unlock(pmap);
			return;
		}
		__atomic_fetch_add(&sh_active, 1, __ATOMIC_SEQ_CST);
	}
	s->upid = upid;
	s->sidx = sidx;
	s->slide = slide;
	s->dead = 0;
	s->prof_done = 0;
	s->dropped = 0;
	sp_reset(s); /* Phase 1a: 置き直しで影 (sid) が変わるので、使えない所の印も新しく */
	s->nholes = s->ncuts = 0;
	memset(s->holes, 0, sizeof(s->holes));
	memset(s->own, 0, sizeof(s->own));
	memset(s->units, 0, sizeof(s->units));
	s->lo = UINT64_MAX;
	s->hi = 0;
	for (uint32_t i = 0; i < d->nmaps; i++) {
		uint64_t a = d->maps[i].addr + slide, e = a + d->maps[i].size;
		s->lo = a < s->lo ? a : s->lo;
		s->hi = e > s->hi ? e : s->hi;
	}
	uint64_t glo = sh_glo, ghi = sh_ghi;
	if (s->lo < glo) {
		sh_glo = s->lo;
	}
	if (s->hi > ghi) {
		sh_ghi = s->hi;
	}
	/*
	 * __DATA_CONST: 見本を確かめる前と、見本が XNU のページと違った時は、その mapping を全部穴にする (影を使わない)。
	 * 確かめる前に別の CPU で置かれたプロセスにも、確かめていない中身を見せないため
	 */
	if (sids[sidx].dc_bad || !sids[sidx].dc_checked) {
		for (uint32_t i = 0; i < d->nmaps; i++) {
			if (!(d->maps[i].flags & YDK_SHADOW_MAP_DC)) {
				continue;
			}
			for (uint64_t o = 0; o < d->maps[i].size; o += SH_GRAN) {
				(void)set_hole(s, d->maps[i].gbase + (uint32_t)(o >> YDK_SHADOW_GRAN_SHIFT));
			}
		}
	}
	/* 地図の上で submap でない所 */
	for (int k = 0; k < nbad; k++) {
		for (uint32_t i = 0; i < d->nmaps; i++) {
			uint64_t a = d->maps[i].addr + slide, e = a + d->maps[i].size;
			uint64_t c0 = bad[k].lo > a ? bad[k].lo : a, c1 = bad[k].hi < e ? bad[k].hi : e;
			for (uint64_t v = c0 & ~(SH_GRAN - 1); v < c1; v += SH_GRAN) {
				if (v >= a) {
					sh_stats[ST_PLACE_HOLE] += (uint64_t)set_hole(s, d->maps[i].gbase + (uint32_t)((v - a) >> YDK_SHADOW_GRAN_SHIFT));
				}
			}
		}
	}
	/* 既にあるページ (update_task の copyin が入れたキャッシュの頭など。空の PML4/PDPT を飛ばして 2,250 回の pmap_pde を省く) */
	for (uint32_t i = 0; i < d->nmaps; i++) {
		uint64_t a = d->maps[i].addr + slide, e = a + d->maps[i].size;
		for (uint64_t va = a; va < e;) {
			pml4_entry_t *l4 = pmap64_pml4(pmap, va);
			if (l4 == NULL || !(*l4 & INTEL_PTE_VALID)) {
				uint64_t e4 = (va + NBPML4) & ~(NBPML4 - 1);
				va = (e4 > e || e4 == 0) ? e : e4;
				continue;
			}
			pdpt_entry_t *l3 = pmap64_pdpt(pmap, va);
			if (l3 == NULL || !(*l3 & INTEL_PTE_VALID)) {
				uint64_t e3 = (va + NBPDPT) & ~(NBPDPT - 1);
				va = (e3 > e || e3 == 0) ? e : e3;
				continue;
			}
			uint64_t nx = (va + NBPD) & ~(uint64_t)(NBPD - 1);
			pd_entry_t *pde = pmap_pde(pmap, va);
			if (pde == NULL || !(*pde & INTEL_PTE_VALID)) {
				va = nx;
				continue;
			}
			if (*pde & INTEL_PTE_PS) {
				for (; va < nx && va < e; va += SH_GRAN) {
					sh_stats[ST_PLACE_HOLE] += (uint64_t)set_hole(s, d->maps[i].gbase + (uint32_t)((va - a) >> YDK_SHADOW_GRAN_SHIFT));
				}
				continue;
			}
			pt_entry_t *pt0 = pmap_pte(pmap, va & ~(uint64_t)(NBPD - 1));
			if (pt0 == NULL) {
				va = nx;
				continue;
			}
			for (; va < nx && va < e; va += PAGE_SIZE) {
				pt_entry_t *pte = &pt0[(va >> PAGE_SHIFT) & 0x1ffu];
				if (!(*pte & INTEL_PTE_VALID)) {
					continue;
				}
				uint32_t g = d->maps[i].gbase + (uint32_t)((va - a) >> YDK_SHADOW_GRAN_SHIFT);
				if (hole(s, g)) {
					continue;
				}
				if ((pte_prot_bits(*pte) & ~d->maps[i].prot) == 0 &&
				    sh_same_fast(sids[sidx].sid, va - slide, pte_to_pa(*pte)) == 1) {
					/* 影に任せる: 置いた 4KB のビューを外す (影はまだ無いので、ここを VirtualQueryEx で問うてよい) */
					if (ydk_host->uunmap(upid, va, PAGE_SIZE) != 0) {
						(void)set_hole(s, g);
					}
					sh_stats[ST_ADOPT]++;
				} else {
					sh_stats[ST_PLACE_HOLE] += (uint64_t)set_hole(s, g);
				}
			}
		}
	}
	/* 遅延の置きなら、ホストにはまだ置かない (触った単位を ydk_shadow_fault が置く) */
	if (eager) {
		for (uint32_t u = 0; u < sids[sidx].nunits; u++) {
			unit_mark(s, u);
		}
		int bad_sync = 0;
		if (sh_ushift >= 26) {
			/* 前の形 (単位 64MB = ホストの塊): 全範囲を 1 回で */
			bad_sync = ydk_host->ushadow_sync(upid, sids[sidx].sid, slide, s->lo, s->hi - s->lo, s->holes) < 0;
		} else {
			/* 単位が塊より小さい: 単位ごとに置く (後の cut の単位ごとの呼びとビューの境をそろえる) */
			for (uint32_t i = 0; i < d->nmaps; i++) {
				uint64_t a = d->maps[i].addr + slide, e = a + d->maps[i].size;
				for (uint64_t ulo = a; ulo < e; ulo += SH_UNIT) {
					uint64_t uhi = ulo + SH_UNIT < e ? ulo + SH_UNIT : e;
					bad_sync |= ydk_host->ushadow_sync(upid, sids[sidx].sid, slide, ulo, uhi - ulo, s->holes) < 0;
				}
			}
		}
		if (bad_sync) {
			kprintf("ydk: shadow: cannot place the shared cache views (upid %d)\n", upid);
		}
		/* ホストが穴にした粒 (Windows が使っている所など) にある PTE のページを写し直す */
		for (uint32_t i = 0; i < d->nmaps; i++) {
			uint64_t a = d->maps[i].addr + slide;
			ydk_user_sync_range_fresh(pmap, upid, a, a + d->maps[i].size);
		}
	} else {
		if (sh_byname < 0) {
			uint32_t bn = 0;
			(void)PE_parse_boot_argn("ydk_shadow_byname", &bn, sizeof(bn));
			sh_byname = bn != 0;
		}
		if (sh_byname > 0 && !s->prof_done && current_map() != VM_MAP_NULL && vm_map_pmap(current_map()) == pmap) {
			s->prof_done = 1;
			prof_place(s);
		}
		hot_place(s);
	}
	sh_stats[ST_PLACED]++;
	ydk_pmap_sync_unlock(pmap);
}

/* replay_ydk.c から: va が既に配置済みの影ビューで need_prot を満たして覆われているか (無駄な vm_fault を省く。12-14) */
bool ydk_shadow_covers(pmap_t pmap, uint64_t va, uint32_t need_prot);
bool
ydk_shadow_covers(pmap_t pmap, uint64_t va, uint32_t need_prot)
{
	if (sh_active == 0 || va < sh_glo || va >= sh_ghi) {
		return false;
	}
	ydk_pmap_sync_lock(pmap);
	struct ydk_shadow_pm *s = ydk_shadow_of(pmap);
	bool ok = false;
	if (s != NULL && !s->dead && va >= s->lo && va < s->hi) {
		const struct ydk_shadow_desc *d = &sids[s->sidx].d;
		for (uint32_t i = 0; i < d->nmaps; i++) {
			uint64_t a = d->maps[i].addr + s->slide, e = a + d->maps[i].size;
			if (va < a || va >= e) {
				continue;
			}
			uint32_t g = d->maps[i].gbase + (uint32_t)((va - a) >> YDK_SHADOW_GRAN_SHIFT);
			if (!hole(s, g) && (need_prot & ~d->maps[i].prot) == 0) {
				ok = true;
			}
			break;
		}
	}
	ydk_pmap_sync_unlock(pmap);
	return ok;
}

/* replay_ydk.c から: 複数の (va, fl) を 1 回のロック取得で一括判定し 100+ 回のロック往復を省く (12-14) */
void ydk_shadow_covers_batch(pmap_t pmap, const uint64_t *va_fl, uint32_t n, uint8_t *out);
void
ydk_shadow_covers_batch(pmap_t pmap, const uint64_t *va_fl, uint32_t n, uint8_t *out)
{
	memset(out, 0, n);
	if (sh_active == 0 || n == 0) {
		return;
	}
	ydk_pmap_sync_lock(pmap);
	struct ydk_shadow_pm *s = ydk_shadow_of(pmap);
	if (s != NULL && !s->dead) {
		const struct ydk_shadow_desc *d = &sids[s->sidx].d;
		for (uint32_t k = 0; k < n; k++) {
			uint64_t a = va_fl[k] & ~(uint64_t)PAGE_MASK, fl = va_fl[k] & PAGE_MASK;
			if ((fl & 1ull) || a < s->lo || a >= s->hi) {
				continue; /* RP_W (bit 0) が付いた書き込みは影 (RO/RX) では覆えない */
			}
			uint32_t need = YDK_PROT_READ | ((fl & 2ull) ? YDK_PROT_EXEC : 0);
			for (uint32_t i = 0; i < d->nmaps; i++) {
				uint64_t mlo = d->maps[i].addr + s->slide, mhi = mlo + d->maps[i].size;
				if (a < mlo || a >= mhi) {
					continue;
				}
				uint32_t g = d->maps[i].gbase + (uint32_t)((a - mlo) >> YDK_SHADOW_GRAN_SHIFT);
				if (!hole(s, g) && (need & ~d->maps[i].prot) == 0) {
					out[k] = 1;
				}
				break;
			}
		}
	}
	ydk_pmap_sync_unlock(pmap);
}

/*
 * 版 26: スライドを当てた __DATA_CONST の影を確かめる (影の番号ごとに 1 度)。見本 (ホストが mapping ごとに選んだ
 * EXTRA、NO_REBASE、ふつうのページ) を今のタスクの地図に vm_fault で入れ (まだ穴なのでふつうに置かれる)、XNU の
 * ページ (共有領域の pager がスライドを当てたもの) と影の中身を 1 枚ずつ比べる。1 枚でも違えば使わない。比べられた
 * 見本が 1 枚も無ければ、次の機会にまた試す
 */
static void
dc_verify(task_t task, int sidx, uint64_t slide)
{
	struct sh_sid *e = &sids[sidx];
	if (e->dc_checked || e->dc_bad || e->d.ncheck == 0 || task != current_task()) {
		return;
	}
	pmap_t pmap = vm_map_pmap(task->map);
	uint32_t same = 0, diff = 0;
	for (uint32_t k = 0; k < e->d.ncheck && k < YDK_SHADOW_MAXCHECK; k++) {
		uint64_t va = e->d.check[k] + slide;
		if (vm_fault(task->map, va, VM_PROT_READ, FALSE, VM_KERN_MEMORY_NONE, THREAD_UNINT, NULL, 0) != KERN_SUCCESS) {
			continue;
		}
		pt_entry_t *pte = pmap_pte(pmap, va);
		if (pte == NULL || !(*pte & INTEL_PTE_VALID)) {
			continue;
		}
		if (ydk_host->shadow_same(e->sid, e->d.check[k], YDK_PHYSMAP_BASE + pte_to_pa(*pte)) == 1) {
			same++;
		} else {
			diff++;
			kprintf("ydk: shadow: __DATA_CONST sample %#llx differs from the page XNU slid\n",
			    (unsigned long long)e->d.check[k]);
		}
	}
	if (diff) {
		e->dc_bad = 1;
		e->dc_checked = 1;
		kprintf("ydk: shadow: __DATA_CONST view disabled (%u of %u samples differ)\n", diff, same + diff);
	} else if (same) {
		e->dc_checked = 1;
		kprintf("ydk: shadow: __DATA_CONST view checked (%u samples match, slide %#llx)\n", same,
		    (unsigned long long)slide);
	}
}

/* 0021: タスクの地図に共有領域の submap が入った (task の錠の外) */
void ydk_shared_region_attached(task_t task, vm_shared_region_t sr);
static void shadow_attached(task_t task, vm_shared_region_t sr);
void
ydk_shared_region_attached(task_t task, vm_shared_region_t sr)
{
	extern void ydk_replay_attach(task_t task);
	shadow_attached(task, sr);
	/* 前回の同じプログラムの共有領域のフォルトを先に解く (replay_ydk.c。影を置いた後に) */
	if (task != TASK_NULL) {
		ydk_replay_attach(task);
	}
}

static void
shadow_attached(task_t task, vm_shared_region_t sr)
{
	if (!enabled() || task == TASK_NULL || task->map == VM_MAP_NULL) {
		return;
	}
	pmap_t pmap = vm_map_pmap(task->map);
	int32_t upid = ydk_upid_of(pmap);
	if (upid <= 0) {
		return;
	}
	int sidx = sid_for(sr->sr_uuid, sr->sr_slide);
	if (sidx < 0) {
		sh_stats[ST_NOSID]++;
		return;
	}
	if (sr->sr_slide & (SH_GRAN - 1)) {
		sh_stats[ST_BADSLIDE]++;
		return;
	}
	struct sh_bad bad[SH_MAX_BAD];
	int nbad = 0;
	if (collect_bad(task->map, vm_shared_region_vm_map(sr), sidx, sr->sr_slide, bad, &nbad) < 0) {
		return;
	}
	place(pmap, upid, sidx, sr->sr_slide, bad, nbad);
	/* 版 26: __DATA_CONST の影を確かめる (このプロセスでは穴のまま。後から置かれるプロセスから使う) */
	dc_verify(task, sidx, sr->sr_slide);
}

/*
 * user_ydk.c の upid_get から: 作ったばかりの ydkproc (fork の子など)。今のタスクの地図に共有領域の submap が入って
 * いれば置く (fork の子は task_shared_region_slide が -1 のままなので、地図の項目で見分ける)
 */
void ydk_shadow_new_pmap(pmap_t pmap, int32_t upid);
void
ydk_shadow_new_pmap(pmap_t pmap, int32_t upid)
{
	if (!enabled()) {
		return;
	}
	task_t task = current_task();
	vm_map_t map = current_map();
	if (map == VM_MAP_NULL || vm_map_pmap(map) != pmap) {
		return;
	}
	vm_shared_region_t sr = vm_shared_region_get(task);
	if (sr == NULL) {
		return;
	}
	boolean_t sub = FALSE;
	vm_map_t srmap = vm_shared_region_vm_map(sr);
	vm_map_ilk_lock_shared(map);
	vm_map_entry_t entry = vm_map_lookup(map, (vm_map_address_t)sr->sr_base_address);
	if (entry != VM_MAP_ENTRY_NULL && entry->is_sub_map && VME_SUBMAP(entry) == srmap) {
		sub = TRUE;
	}
	vm_map_ilk_unlock_shared(map);
	int sidx = sub ? sid_for(sr->sr_uuid, sr->sr_slide) : -1;
	uint64_t slide = sr->sr_slide;
	/*
	 * fork の前に親が影の範囲の一部を置き換えていれば (VM_PROT_COPY、mprotect)、子の地図もそこは submap でない。
	 * そこは穴にする (影を置くと、置き換えた中身でなく元のキャッシュが見える)
	 */
	struct sh_bad bad[SH_MAX_BAD];
	int nbad = 0;
	int ok = sidx >= 0 && !(slide & (SH_GRAN - 1)) && collect_bad(map, srmap, sidx, slide, bad, &nbad) == 0;
	vm_shared_region_deallocate(sr);
	if (!ok) {
		return;
	}
	sh_stats[ST_FORK]++;
	place(pmap, upid, sidx, slide, bad, nbad);
}

/*
 * simshadow (起動の引数 ydk_simshadow=1。既定 0。todo の simboot と simshadow、12-11):
 * iOS シミュレーターの process は、dyld_sim が macOS の共有領域を外し (shared_region_check_np → vm_shared_region_remove)、
 * 同じ番地に iPad の共有キャッシュ (/Library/Developer/CoreSimulator/Caches/dyld/…/dyld_sim_shared_cache_x86_64 と .01〜.05) を
 * 普通の私的な mmap で貼る (スライド 0。12-11 の vmmap)。共有領域でないので影が無く、どの process もキャッシュを 4KB ずつ
 * フォルトしていた (iPad の起動の区間の読みのフォルトの 9 割近く)。
 * ここでは、影が無い (か macOS の影をやめた) pmap で、iPad のキャッシュの番地にフォルトが来た時に、キャッシュの頭
 * (SIM_BASE の dyld_cache_header) から UUID を読んでホストに影を頼み、地図がキャッシュの mapping (__TEXT と __LINKEDIT) を
 * 全部貼っていれば、共有領域と同じ形 (place) で影を置く。後の扱い (切る、比べる、単位を置く) は共有領域と同じ口を通る。
 * __DATA_CONST は dyld_sim が自分で fixup を書くので影にしない (dc_checked が立たないので place が全部穴にする)。
 * ホストに組 (表のそろった写し) が無ければ shadow_open が -1 を返し、その UUID は以後試さない
 */
#define SIM_BASE 0x7FF800000000ull
#define SIM_SPAN 0x800000000ull /* 32 GB: iPad のキャッシュの帯の上限の見込み (12-11 で 0x7FFD8CA88000 まで) */
static int sh_sim = -1;
static volatile int sim_dead; /* ホストが影を作れないと答えた (この起動では試さない) */
static uint64_t sim_try_n, sim_placed_n, sim_notyet_n, sim_badhdr_n;
#define SIM_TRIES 32
#define SIM_REPLACE 8 /* 1 つの pmap に置く (やめた後に置き直す) 回数の上限 */
static struct {
	pmap_t volatile pmap;
	uint32_t tries;
} sim_tr[64];

static int
sim_on(void)
{
	if (sh_sim < 0) {
		uint32_t v = 0;
		(void)PE_parse_boot_argn("ydk_simshadow", &v, sizeof(v));
		sh_sim = v != 0;
		if (sh_sim) {
			kprintf("ydk: shadow: ydk_simshadow=1 (shared cache views for the iOS simulator's dyld_sim cache)\n");
		}
	}
	return sh_sim;
}

/*
 * この pmap で「まだ貼り終えていない」「頭が読めない」で断った回数。bump=0 は見るだけ (上限を超えていれば 1)、
 * bump=1 は数える。表は 64 欄で、一杯なら h の欄を上書きする (競っても数がずれるだけ)
 */
static int
sim_too_many(pmap_t pmap, int bump)
{
	uint32_t h = (uint32_t)(((uintptr_t)pmap >> 6) & 63);
	for (uint32_t k = 0; k < 64; k++) {
		uint32_t i = (h + k) & 63;
		if (sim_tr[i].pmap == pmap) {
			if (bump) {
				sim_tr[i].tries++;
			}
			return sim_tr[i].tries > SIM_TRIES;
		}
		if (sim_tr[i].pmap == NULL) {
			break;
		}
	}
	if (bump) {
		uint32_t i = h;
		for (uint32_t k = 0; k < 64; k++) {
			if (sim_tr[(h + k) & 63].pmap == NULL) {
				i = (h + k) & 63;
				break;
			}
		}
		sim_tr[i].pmap = pmap;
		sim_tr[i].tries = 1;
	}
	return 0;
}
/* ホストが影を作っている間 (sid 0) は、この時刻 (mach_absolute_time) まで全体で試さない */
static volatile uint64_t sim_wait_until;

/*
 * 影の mapping (__DATA_CONST を除く) の範囲を地図で見る: どこかが貼られていなければ 1 (まだ。後でまた試す)、
 * 読めるファイルの mapping (submap でない、object がファイルのものか私的な写し) でない所は bad に入れて 0、多すぎれば -1
 */
static int
sim_collect_bad(vm_map_t map, int sidx, struct sh_bad *bad, int *nbad, uint64_t *why)
{
	const struct ydk_shadow_desc *d = &sids[sidx].d;
	int n = 0, r = 0;
	vm_map_ilk_lock_shared(map);
	for (uint32_t i = 0; i < d->nmaps && r == 0; i++) {
		uint64_t a = d->maps[i].addr, e = a + d->maps[i].size;
		if (d->maps[i].flags & YDK_SHADOW_MAP_DC) {
			/*
			 * スライドを当てた __DATA_CONST の影は共有領域のもの。私的な mmap には使わない (macOS の UUID が slide 0 で
			 * 当たった時に、dc_checked 済みの影が乗らないように。advisor、12-11)
			 */
			if (n > 0 && bad[n - 1].hi == a) {
				bad[n - 1].hi = e;
			} else if (n == SH_MAX_BAD) {
				r = -1;
				*why = a;
			} else {
				bad[n].lo = a;
				bad[n].hi = e;
				n++;
			}
			continue;
		}
		for (uint64_t addr = a; addr < e && r == 0;) {
			vm_map_entry_t ent = VM_MAP_ENTRY_NULL;
			if (!vm_map_lookup_or_next(map, (vm_map_address_t)addr, &ent)) {
				r = 1; /* 貼っていない所がある: dyld_sim がまだ貼っている途中 */
				*why = addr;
				break;
			}
			uint64_t end = ent->vme_end < e ? ent->vme_end : e;
			vm_object_t o = ent->is_sub_map ? VM_OBJECT_NULL : VME_OBJECT(ent);
			/* 書ける mapping (YDK_SHADOW_MAP_RAW) は書けてもよい (ビューは読むだけ。書けばフォルトで私的な写しになり穴になる) */
			int wr_ok = (d->maps[i].flags & YDK_SHADOW_MAP_RAW) != 0;
			/*
			 * 影にしてよいのは、書き換えたページが PTE なしで残っていて影がそれを元の中身で隠すことが無い所: 項目の object が
			 * ファイルの object そのものか、私的な mmap の写しの object (internal) でその下がファイルの object、写しの object に
			 * ページが 1 枚も無く pager も無い (書き換えも追い出しも無い) 所。そのうえで、項目の保護が影の保護 (書くを除く) を
			 * 含む所だけ (保護を下げた所に実行できるビューを置かない。advisor、12-11)。object の数は錠なしで読む見 (競って
			 * 後から書かれたページは PTE があるので take が穴にする)
			 */
			uint32_t want = d->maps[i].prot & ~(uint32_t)YDK_PROT_WRITE;
			int clean = o != VM_OBJECT_NULL &&
			    (!o->internal || (o->shadow != VM_OBJECT_NULL && !o->shadow->internal && o->resident_page_count == 0 &&
			    !o->pager_created));
			int good = clean && (ent->protection & VM_PROT_READ) &&
			    (want & ~(uint32_t)(ent->protection & (VM_PROT_READ | VM_PROT_EXECUTE))) == 0 &&
			    (wr_ok || !(ent->protection & VM_PROT_WRITE));
			if (end <= addr) {
				r = -1;
				break;
			}
			if (!good) {
				if (n > 0 && bad[n - 1].hi == addr) {
					bad[n - 1].hi = end; /* 続きの合わない所はまとめる */
				} else if (n == SH_MAX_BAD) {
					r = -1;
					*why = addr;
					break;
				} else {
					bad[n].lo = addr;
					bad[n].hi = end;
					n++;
				}
			}
			addr = end;
		}
	}
	vm_map_ilk_unlock_shared(map);
	*nbad = n;
	return r;
}

/* pmap を消す時 (ydk_shadow_pmap_destroyed): 断った回数の欄を空ける (同じ番地の pmap が後で使い回されるので) */
static void
sim_forget(pmap_t pmap)
{
	for (uint32_t i = 0; i < 64; i++) {
		if (sim_tr[i].pmap == pmap) {
			sim_tr[i].tries = 0;
		}
	}
}

static void
sim_maybe_attach(pmap_t pmap, uint64_t va)
{
	if (va < SIM_BASE || va >= SIM_BASE + SIM_SPAN || !sim_on() || sim_dead) {
		return;
	}
	task_t task = current_task();
	vm_map_t map = current_map();
	if (task == TASK_NULL || map == VM_MAP_NULL || vm_map_pmap(map) != pmap) {
		return;
	}
	{
		/* 錠を取る前の軽い見: 影があってやめていなければ何もしない (macOS の process のフォルトごとに錠を取らない) */
		struct ydk_shadow_pm *s0 = ydk_shadow_of(pmap);
		if (s0 != NULL && !__atomic_load_n(&s0->dropped, __ATOMIC_RELAXED)) {
			return;
		}
	}
	ydk_pmap_sync_lock(pmap);
	struct ydk_shadow_pm *s = ydk_shadow_of(pmap);
	int need = (s == NULL || s->dropped) && (s == NULL || s->nsim < SIM_REPLACE);
	int32_t upid = s != NULL ? s->upid : 0;
	ydk_pmap_sync_unlock(pmap);
	if (!need) {
		return;
	}
	if (upid <= 0) {
		upid = ydk_upid_of(pmap);
		if (upid <= 0) {
			return;
		}
	}
	if (sim_too_many(pmap, 0)) {
		return;
	}
	/* キャッシュの頭の番地が submap (macOS の共有領域) なら、シミュレーターの process でない */
	vm_map_ilk_lock_shared(map);
	vm_map_entry_t ent = vm_map_lookup(map, (vm_map_address_t)SIM_BASE);
	int plain = ent != VM_MAP_ENTRY_NULL && !ent->is_sub_map;
	vm_map_ilk_unlock_shared(map);
	if (!plain) {
		/* 影の無い macOS の process (共有領域の submap がある): 回数を数え、上限で以後試さない */
		(void)sim_too_many(pmap, 1);
		return;
	}
	if (sim_too_many(pmap, 0) || mach_absolute_time() < sim_wait_until) {
		return;
	}
	__atomic_fetch_add(&sim_try_n, 1, __ATOMIC_RELAXED);
	uint8_t hdr[0x68];
	if (copyin((user_addr_t)SIM_BASE, (char *)hdr, sizeof(hdr)) != 0 || memcmp(hdr, "dyld_v1", 7) != 0) {
		__atomic_fetch_add(&sim_badhdr_n, 1, __ATOMIC_RELAXED);
		(void)sim_too_many(pmap, 1);
		return;
	}
	int sidx = sid_for(hdr + 0x58, 0);
	if (sidx < 0) {
		/* sids の欄が -1 (ホストに組が無い) なら以後試さない。0 (作っている) なら 50 ms 後にまた (この pmap の回数には数えない) */
		int building = 0;
		lck_mtx_lock(&ydk_shadow_mtx);
		for (int i = 0; i < nsids; i++) {
			if (memcmp(sids[i].uuid, hdr + 0x58, 16) == 0 && sids[i].slide == 0) {
				if (sids[i].sid < 0) {
					if (!sim_dead) {
						kprintf("ydk: shadow: simshadow: the host has no shadow for the simulator cache; not trying again\n");
					}
					sim_dead = 1;
				} else if (sids[i].sid == 0) {
					building = 1;
				}
			}
		}
		lck_mtx_unlock(&ydk_shadow_mtx);
		if (building) {
			uint64_t w = 0;
			nanoseconds_to_absolutetime(50 * NSEC_PER_MSEC, &w);
			sim_wait_until = mach_absolute_time() + w;
		}
		return;
	}
	struct sh_bad bad[SH_MAX_BAD];
	int nbad = 0;
	uint64_t why = 0;
	int r = sim_collect_bad(map, sidx, bad, &nbad, &why);
	if (r != 0) {
		uint64_t nn = __atomic_add_fetch(&sim_notyet_n, 1, __ATOMIC_RELAXED);
		(void)sim_too_many(pmap, 1);
		if (nn <= 16 || (nn & (nn - 1)) == 0) {
			char nm[24];
			proc_selfname(nm, sizeof(nm));
			kprintf("ydk: shadow: simshadow: not placed for %s (upid %d): %s at %#llx (%d bad ranges so far); %llu times\n", nm,
			    upid, r > 0 ? "not mapped yet" : "too many bad ranges", (unsigned long long)why, nbad, (unsigned long long)nn);
		}
		return;
	}
	place(pmap, upid, sidx, 0, bad, nbad);
	ydk_pmap_sync_lock(pmap);
	s = ydk_shadow_of(pmap);
	if (s != NULL && s->nsim < 255) {
		s->nsim++;
	}
	ydk_pmap_sync_unlock(pmap);
	uint64_t np = __atomic_add_fetch(&sim_placed_n, 1, __ATOMIC_RELAXED);
	char name[24];
	proc_selfname(name, sizeof(name));
	if (np <= 8 || (np & (np - 1)) == 0 || strcmp(name, "SpringBoard") == 0 || strcmp(name, "backboardd") == 0) {
		kprintf("ydk: shadow: simshadow: placed for %s (upid %d, %d bad ranges); %llu placed, %llu tries, %llu not yet, "
		    "%llu bad headers\n", name, upid, nbad, (unsigned long long)np, (unsigned long long)sim_try_n,
		    (unsigned long long)sim_notyet_n, (unsigned long long)sim_badhdr_n);
	}
}

/*
 * Phase 1a: shared page table の dry-run (起動の引数 ydk_sptab=1。既定 0。internal/todo/plan-sharedtable-2026-12-11.md)。
 * shared cache の範囲の read の page fault について、XNU に聞かずに答えられたか (table が当たったか) と、答えが XNU と同じかを数える。
 * map の挙動は変えない。table: shadow の sid ごとに、cache のスライド前の番地の 4KB ごとの物理ページ番号 (0 は無い)。入れるのは、
 * XNU が read fault を解いた後の page が「plain」(page の持ち主の object が外の pager (ファイルか shared region の pager) で、
 * private な COW の写しでない) の時だけ。判定は PTE の保護でなく、vm_map → object の連なり → vm_page で行う (fixup の後に r-- に
 * 戻した private page が read-only で入ってくるため)
 */
struct ydk_sp_tok {
	int sidx;
	uint64_t idx;
	uint32_t pred;
	int valid; /* この process で table の答えを使ってよいか (validity の dry-run の判定) */
};
static int sp_on_flag = -1;
extern int ydk_sp_measure; /* user_ydk.c: umap の時間を CPU ごとに足す */
/*
 * table は 1 GB の region ごと (cache の address の幅は macOS で約 26 GB、iPad で約 22 GB あり、1 本の配列だと大きい)。
 * region の table (262,144 個 × 4 バイト = 1 MB) は、その region で初めて read fault が来た時に作る
 */
#define SP_REG_SHIFT 30
#define SP_MAX_REG 32
static struct {
	uint32_t *reg[SP_MAX_REG];
	uint64_t lo, nreg;
	int ready;
	volatile uint64_t nregs_alloc;
	volatile uint64_t filled;
	volatile uint64_t faults, hit, same, priv, fail, padiff, unknown, miss, recorded, pa_changed;
	volatile uint64_t hit_ns, hit_umap_ns, hit_umap_ok, miss_ns, hit_umap_calls;
	/* validity の dry-run: hit ∧ 使える ∧ 同じ / hit ∧ 使える ∧ 違う (誤答。0 が合格の線) / hit ∧ 使えない ∧ 同じ (逃した) / hit ∧ 使えない ∧ 違う (避けた) */
	volatile uint64_t v_same, v_bad, iv_same, iv_bad;
} sptab[SH_MAX_SIDS];

static int
sp_on(void)
{
	if (sp_on_flag < 0) {
		uint32_t v = 0;
		(void)PE_parse_boot_argn("ydk_sptab", &v, sizeof(v));
		sp_on_flag = v != 0;
		if (sp_on_flag) {
			ydk_sp_measure = 1;
			kprintf("ydk: sptab: ydk_sptab=1 (dry-run of the shared page table; mappings are not changed)\n");
		}
	}
	return sp_on_flag;
}

#define SP_REG_PAGES (1u << (SP_REG_SHIFT - 12))

/* sid の範囲を決める (desc の mapping の一番下から一番上まで。DATA と __DATA_CONST はその間にある) */
static int
sp_range(int sidx)
{
	if (__atomic_load_n(&sptab[sidx].ready, __ATOMIC_ACQUIRE)) {
		return sptab[sidx].ready > 0;
	}
	const struct ydk_shadow_desc *d = &sids[sidx].d;
	uint64_t lo = UINT64_MAX, hi = 0;
	for (uint32_t i = 0; i < d->nmaps; i++) {
		lo = d->maps[i].addr < lo ? d->maps[i].addr : lo;
		hi = d->maps[i].addr + d->maps[i].size > hi ? d->maps[i].addr + d->maps[i].size : hi;
	}
	lo &= ~((1ull << SP_REG_SHIFT) - 1);
	uint64_t nreg = hi > lo ? (hi - lo + (1ull << SP_REG_SHIFT) - 1) >> SP_REG_SHIFT : 0;
	lck_mtx_lock(&ydk_shadow_mtx);
	if (!sptab[sidx].ready) {
		sptab[sidx].lo = lo;
		sptab[sidx].nreg = nreg <= SP_MAX_REG ? nreg : 0;
		__atomic_store_n(&sptab[sidx].ready, sptab[sidx].nreg ? 1 : -1, __ATOMIC_RELEASE);
		kprintf("ydk: sptab: sid %d range %#llx-%#llx (%llu regions of 1 GB)%s\n", sids[sidx].sid, (unsigned long long)lo,
		    (unsigned long long)hi, (unsigned long long)nreg, nreg <= SP_MAX_REG ? "" : " (too many; not tracked)");
	}
	lck_mtx_unlock(&ydk_shadow_mtx);
	return sptab[sidx].ready > 0;
}

/* region r の table (無ければ作る。錠なしの fault の入口から呼ぶ。Z_WAITOK) */
static uint32_t *
sp_reg(int sidx, uint64_t r)
{
	uint32_t *p = __atomic_load_n(&sptab[sidx].reg[r], __ATOMIC_ACQUIRE);
	if (p != NULL) {
		return p;
	}
	uint32_t *n = kalloc_data((vm_size_t)SP_REG_PAGES * sizeof(uint32_t), Z_WAITOK | Z_ZERO);
	if (n == NULL) {
		return NULL;
	}
	uint32_t *z = NULL;
	if (__atomic_compare_exchange_n(&sptab[sidx].reg[r], &z, n, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
		__atomic_fetch_add(&sptab[sidx].nregs_alloc, 1, __ATOMIC_RELAXED);
		return n;
	}
	kfree_data(n, (vm_size_t)SP_REG_PAGES * sizeof(uint32_t));
	return z;
}

/* t->idx の table の欄 (region は t->idx の上の bits) */
static inline uint32_t *
sp_slot(int sidx, uint64_t idx)
{
	uint32_t *p = __atomic_load_n(&sptab[sidx].reg[idx / SP_REG_PAGES], __ATOMIC_ACQUIRE);
	return p != NULL ? &p[idx % SP_REG_PAGES] : NULL;
}

/*
 * process ごとの使えない所 (validity の dry-run)。page index (sid の table の番号) の集合を open addressing で持つ。0 は空き、
 * 入れるのは index + 1。4 分の 3 を超えたら sp_all (全部使えない) にする。gran は 64KB の granule の数 (足す時に、同じ granule の
 * ほかの page がまだ無ければ 1 足す)
 */
#define SP_INV_CAP 4096u
struct sp_inv {
	volatile uint32_t n, gran;
	volatile uint32_t h[SP_INV_CAP];
};
static volatile uint64_t sp_procs, sp_procs_all, sp_inv_pages, sp_inv_grans, sp_inv_max, sp_ranges;
static volatile uint64_t sp_log_n;

static int
sp_inv_has(const struct sp_inv *v, uint32_t idx)
{
	uint32_t key = idx + 1, h = (idx * 2654435761u) & (SP_INV_CAP - 1);
	for (uint32_t k = 0; k < SP_INV_CAP; k++) {
		uint32_t x = __atomic_load_n(&v->h[(h + k) & (SP_INV_CAP - 1)], __ATOMIC_RELAXED);
		if (x == key) {
			return 1;
		}
		if (x == 0) {
			return 0;
		}
	}
	return 0;
}

/* 錠の外 (page fault の入口と出口) からだけ呼ぶ (kalloc するので) */
static void
sp_inv_add(struct ydk_shadow_pm *s, uint64_t idx64)
{
	if (s->sp_all || idx64 >= 0xfffffffeull) {
		s->sp_all = 1;
		return;
	}
	uint32_t idx = (uint32_t)idx64;
	struct sp_inv *v = __atomic_load_n(&s->sp_inv, __ATOMIC_ACQUIRE);
	if (v == NULL) {
		struct sp_inv *nv = kalloc_data(sizeof(*nv), Z_WAITOK | Z_ZERO);
		if (nv == NULL) {
			s->sp_all = 1;
			return;
		}
		struct sp_inv *z = NULL;
		if (__atomic_compare_exchange_n(&s->sp_inv, &z, nv, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
			v = nv;
		} else {
			kfree_data(nv, sizeof(*nv));
			v = z;
		}
	}
	if (sp_inv_has(v, idx)) {
		return;
	}
	if (v->n >= SP_INV_CAP * 3 / 4) {
		s->sp_all = 1;
		return;
	}
	int newgran = 1;
	for (uint32_t k = idx & ~15u; k < (idx & ~15u) + 16 && newgran; k++) {
		newgran = !sp_inv_has(v, k);
	}
	uint32_t key = idx + 1, h = (idx * 2654435761u) & (SP_INV_CAP - 1);
	for (uint32_t k = 0; k < SP_INV_CAP; k++) {
		uint32_t z = 0;
		volatile uint32_t *slot = &v->h[(h + k) & (SP_INV_CAP - 1)];
		if (__atomic_compare_exchange_n(slot, &z, key, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
			__atomic_fetch_add(&v->n, 1, __ATOMIC_RELAXED);
			if (newgran) {
				__atomic_fetch_add(&v->gran, 1, __ATOMIC_RELAXED);
			}
			return;
		}
		if (z == key) {
			return;
		}
	}
	s->sp_all = 1;
}

/* va (スライド後) を使ってよいか (validity の dry-run の判定) */
static int
sp_valid(const struct ydk_shadow_pm *s, uint64_t va, uint32_t idx)
{
	if (s->sp_all) {
		return 0;
	}
	uint64_t ua = va - s->slide;
	for (uint32_t i = 0; i < s->sp_nr && i < 8; i++) {
		if (ua >= s->sp_r[i].lo && ua < s->sp_r[i].hi) {
			return 0;
		}
	}
	const struct sp_inv *v = __atomic_load_n(&s->sp_inv, __ATOMIC_ACQUIRE);
	return v == NULL || !sp_inv_has(v, idx);
}

/* place から (sync の錠の中): 影を置き直したので印を新しく */
static void
sp_reset(struct ydk_shadow_pm *s)
{
	s->sp_all = 0;
	s->sp_nr = 0;
	struct sp_inv *v = s->sp_inv;
	if (v != NULL) {
		memset((void *)v, 0, sizeof(*v));
	}
}

/* ydk_pmap_range_cut の remove から (sync の錠の中): 外した範囲 (スライド前の番地) を覚える。8 個を超えたら全部使えない */
static void
sp_cut(struct ydk_shadow_pm *s, uint64_t start, uint64_t end)
{
	if (sp_on_flag <= 0 || end <= s->lo || start >= s->hi) {
		return;
	}
	uint64_t lo = (start > s->lo ? start : s->lo) - s->slide, hi = (end < s->hi ? end : s->hi) - s->slide;
	__atomic_fetch_add(&sp_ranges, 1, __ATOMIC_RELAXED);
	for (uint32_t i = 0; i < s->sp_nr; i++) {
		if (lo <= s->sp_r[i].hi && hi >= s->sp_r[i].lo) {
			s->sp_r[i].lo = lo < s->sp_r[i].lo ? lo : s->sp_r[i].lo;
			s->sp_r[i].hi = hi > s->sp_r[i].hi ? hi : s->sp_r[i].hi;
			return;
		}
	}
	if (s->sp_nr < 8) {
		s->sp_r[s->sp_nr].lo = lo;
		s->sp_r[s->sp_nr].hi = hi;
		s->sp_nr++;
	} else {
		s->sp_all = 1;
	}
}

/* ydk_shadow_pmap_destroyed から: この process の使えない所の数を足す */
static void
sp_destroyed(struct ydk_shadow_pm *s)
{
	if (sp_on_flag <= 0) {
		return;
	}
	const struct sp_inv *v = s->sp_inv;
	uint64_t n = v != NULL ? v->n : 0, g = v != NULL ? v->gran : 0;
	__atomic_fetch_add(&sp_procs, 1, __ATOMIC_RELAXED);
	if (s->sp_all) {
		__atomic_fetch_add(&sp_procs_all, 1, __ATOMIC_RELAXED);
	}
	__atomic_fetch_add(&sp_inv_pages, n, __ATOMIC_RELAXED);
	__atomic_fetch_add(&sp_inv_grans, g, __ATOMIC_RELAXED);
	uint64_t m = sp_inv_max;
	while (n > m && !__atomic_compare_exchange_n(&sp_inv_max, &m, n, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
	}
}

/* user_ydk.c のフォルトの入口 (user_trap の前、錠なし): read で対象なら 1 (t に予測と使えるか)。write は使えない印を付けて 0 */
int ydk_sptab_pre(pmap_t pmap, uint64_t va, uint64_t err, struct ydk_sp_tok *t);
int
ydk_sptab_pre(pmap_t pmap, uint64_t va, uint64_t err, struct ydk_sp_tok *t)
{
	if (!sp_on() || (err & 0x10)) { /* x86 の page fault の err: 0x2 書き、0x10 命令の取り出し */
		return 0;
	}
	struct ydk_shadow_pm *s = ydk_shadow_of(pmap);
	if (s == NULL || s->dead || s->dropped || va < s->lo || va >= s->hi) {
		return 0;
	}
	int sidx = s->sidx;
	uint64_t ua = va - s->slide;
	if (!sp_range(sidx) || ua < sptab[sidx].lo || ((ua - sptab[sidx].lo) >> SP_REG_SHIFT) >= sptab[sidx].nreg) {
		return 0;
	}
	uint64_t idx = (ua - sptab[sidx].lo) >> 12;
	if (err & 0x2) {
		/* 書き: この process のこの page は COW で private になる (なりうる)。以後この process では table の答えを使えない */
		sp_inv_add(s, idx);
		return 0;
	}
	t->sidx = sidx;
	t->idx = idx;
	uint32_t *p = sp_reg(sidx, idx / SP_REG_PAGES);
	if (p == NULL) {
		return 0;
	}
	t->pred = __atomic_load_n(&p[idx % SP_REG_PAGES], __ATOMIC_RELAXED);
	t->valid = sp_valid(s, va, (uint32_t)idx);
	return 1;
}

/* va の page の持ち主: 1 plain (外の pager の page で、物理ページ番号が ppn)、0 private (internal な object の page)、2 外の pager だが別のページ、-1 分からない */
static int
sp_plain(vm_map_t map, uint64_t va, uint32_t ppn)
{
	int r = -1;
	vm_map_t sub = VM_MAP_NULL;
	vm_map_ilk_lock_shared(map);
	vm_map_entry_t e = vm_map_lookup(map, (vm_map_address_t)va);
	uint64_t off = 0;
	if (e != VM_MAP_ENTRY_NULL && e->is_sub_map) {
		sub = VME_SUBMAP(e);
		uint64_t sva = va - e->vme_start + VME_OFFSET(e);
		vm_map_ilk_lock_shared(sub);
		e = vm_map_lookup(sub, (vm_map_address_t)sva);
		if (e != VM_MAP_ENTRY_NULL && !e->is_sub_map) {
			off = VME_OFFSET(e) + (sva - e->vme_start);
		} else {
			e = VM_MAP_ENTRY_NULL;
		}
	} else if (e != VM_MAP_ENTRY_NULL) {
		off = VME_OFFSET(e) + (va - e->vme_start);
	}
	vm_object_t o = e != VM_MAP_ENTRY_NULL ? VME_OBJECT(e) : VM_OBJECT_NULL;
	off &= ~(uint64_t)PAGE_MASK;
	for (int depth = 0; o != VM_OBJECT_NULL && depth < 16; depth++) {
		vm_object_lock_shared(o);
		vm_page_t m = vm_page_lookup(o, (vm_object_offset_t)off);
		if (m != VM_PAGE_NULL) {
			r = o->internal ? 0 : (VM_PAGE_GET_PHYS_PAGE(m) == ppn ? 1 : 2);
			vm_object_unlock(o);
			break;
		}
		vm_object_t nx = o->shadow;
		uint64_t so = o->vo_shadow_offset;
		vm_object_unlock(o);
		o = nx;
		off += so;
	}
	if (sub != VM_MAP_NULL) {
		vm_map_ilk_unlock_shared(sub);
	}
	vm_map_ilk_unlock_shared(map);
	return r;
}

/* user_ydk.c のフォルトの出口 (user_trap の後): XNU の答えと予測を比べ、plain なら table に入れる */
void ydk_sptab_post(pmap_t pmap, vm_map_t map, uint64_t va, const struct ydk_sp_tok *t, uint64_t ns_trap, uint64_t ns_umap,
    uint64_t n_umap, int umap_ok);
void
ydk_sptab_post(pmap_t pmap, vm_map_t map, uint64_t va, const struct ydk_sp_tok *t, uint64_t ns_trap, uint64_t ns_umap,
    uint64_t n_umap, int umap_ok)
{
	__typeof__(sptab[0]) *tb = &sptab[t->sidx];
	pt_entry_t *pte = pmap_pte(pmap, va & ~(uint64_t)PAGE_MASK);
	pt_entry_t pv = pte != NULL ? *pte : 0;
	uint32_t got = (pv & INTEL_PTE_VALID) ? (uint32_t)(pte_to_pa(pv) >> 12) : 0;
	int plain = got ? sp_plain(map, va, got) : -1;
	__atomic_fetch_add(&tb->faults, 1, __ATOMIC_RELAXED);
	if (t->pred) {
		__atomic_fetch_add(&tb->hit, 1, __ATOMIC_RELAXED);
		__atomic_fetch_add(&tb->hit_ns, ns_trap, __ATOMIC_RELAXED);
		if (umap_ok) {
			__atomic_fetch_add(&tb->hit_umap_ns, ns_umap, __ATOMIC_RELAXED);
			__atomic_fetch_add(&tb->hit_umap_calls, n_umap, __ATOMIC_RELAXED);
			__atomic_fetch_add(&tb->hit_umap_ok, 1, __ATOMIC_RELAXED);
		}
		int same = got && plain == 1 && got == t->pred;
		if (!got) {
			__atomic_fetch_add(&tb->fail, 1, __ATOMIC_RELAXED);
		} else if (plain == 0) {
			__atomic_fetch_add(&tb->priv, 1, __ATOMIC_RELAXED);
		} else if (plain < 0) {
			__atomic_fetch_add(&tb->unknown, 1, __ATOMIC_RELAXED);
		} else if (!same) {
			__atomic_fetch_add(&tb->padiff, 1, __ATOMIC_RELAXED);
		} else {
			__atomic_fetch_add(&tb->same, 1, __ATOMIC_RELAXED);
		}
		/* validity の dry-run の 4 つの組 */
		__atomic_fetch_add(t->valid ? (same ? &tb->v_same : &tb->v_bad) : (same ? &tb->iv_same : &tb->iv_bad), 1, __ATOMIC_RELAXED);
		if ((t->valid && !same) || (!got && __atomic_load_n(&sp_log_n, __ATOMIC_RELAXED) < 64)) {
			uint64_t ln = __atomic_add_fetch(&sp_log_n, 1, __ATOMIC_RELAXED);
			if (ln <= 64) {
				char nm[24];
				proc_selfname(nm, sizeof(nm));
				kprintf("ydk: sptab: %s: %s va %#llx (sid %d idx %llu) predicted %#x, XNU gave %#x, plain %d\n", nm,
				    t->valid ? "WRONG (valid but differs)" : "fault failed", (unsigned long long)va, sids[t->sidx].sid,
				    (unsigned long long)t->idx, t->pred, got, plain);
			}
		}
	} else {
		__atomic_fetch_add(&tb->miss, 1, __ATOMIC_RELAXED);
		__atomic_fetch_add(&tb->miss_ns, ns_trap, __ATOMIC_RELAXED);
	}
	if (got && plain != 1 && plain >= 0) {
		/* この process のこの page は private か別のもの: 以後この process では table の答えを使えない */
		struct ydk_shadow_pm *s = ydk_shadow_of(pmap);
		if (s != NULL && s->sidx == t->sidx) {
			sp_inv_add(s, t->idx);
		}
	}
	uint32_t *slot = sp_slot(t->sidx, t->idx);
	if (got && plain == 1 && slot != NULL) {
		uint32_t old = __atomic_exchange_n(slot, got, __ATOMIC_RELAXED);
		if (old == 0) {
			__atomic_fetch_add(&tb->filled, 1, __ATOMIC_RELAXED);
			__atomic_fetch_add(&tb->recorded, 1, __ATOMIC_RELAXED);
		} else if (old != got) {
			__atomic_fetch_add(&tb->pa_changed, 1, __ATOMIC_RELAXED);
		}
	}
}

/* システム終了の時 (ydk_shadow_prof_save から) */
static void
sp_dump(void)
{
	if (sp_on_flag <= 0) {
		return;
	}
	for (int i = 0; i < nsids; i++) {
		__typeof__(sptab[0]) *tb = &sptab[i];
		if (tb->ready <= 0) {
			continue;
		}
		kprintf("ydk: sptab: sid %d: read faults %llu, hit %llu (same %llu, private %llu, PA differs %llu, fault failed %llu, unknown %llu), "
		    "miss %llu; table %llu pages (%llu MB) in %llu regions, PA changed %llu; hit fault time %llu ms (umap %llu ms in %llu), "
		    "miss fault time %llu ms\n",
		    sids[i].sid, (unsigned long long)tb->faults, (unsigned long long)tb->hit, (unsigned long long)tb->same,
		    (unsigned long long)tb->priv, (unsigned long long)tb->padiff, (unsigned long long)tb->fail, (unsigned long long)tb->unknown,
		    (unsigned long long)tb->miss, (unsigned long long)tb->filled, (unsigned long long)(tb->filled * 4 / 1024),
		    (unsigned long long)tb->nregs_alloc, (unsigned long long)tb->pa_changed, (unsigned long long)(tb->hit_ns / 1000000), (unsigned long long)(tb->hit_umap_ns / 1000000),
		    (unsigned long long)tb->hit_umap_ok, (unsigned long long)(tb->miss_ns / 1000000));
		kprintf("ydk: sptab: sid %d: validity: valid+same %llu, valid+WRONG %llu (must be 0), invalid+same %llu (missed), invalid+differs %llu "
		    "(avoided); umap calls per hit fault %llu/%llu\n", sids[i].sid, (unsigned long long)tb->v_same, (unsigned long long)tb->v_bad,
		    (unsigned long long)tb->iv_same, (unsigned long long)tb->iv_bad, (unsigned long long)tb->hit_umap_calls,
		    (unsigned long long)tb->hit_umap_ok);
		/* run: table の index が続いて埋まっている並び (band に置けば 1 本の view になる所) */
		uint64_t runs = 0, b1 = 0, b2 = 0, b16 = 0, b128 = 0, b512 = 0, cur = 0;
		for (uint64_t r = 0; r < tb->nreg; r++) {
			const uint32_t *p = __atomic_load_n(&tb->reg[r], __ATOMIC_ACQUIRE);
			for (uint32_t k = 0; k <= SP_REG_PAGES; k++) {
				int on = p != NULL && k < SP_REG_PAGES && p[k] != 0;
				if (on) {
					cur++;
					continue;
				}
				if (cur) {
					runs++;
					if (cur == 1) {
						b1++;
					} else if (cur < 16) {
						b2++;
					} else if (cur < 128) {
						b16++;
					} else if (cur < 512) {
						b128++;
					} else {
						b512++;
					}
					cur = 0;
				}
			}
		}
		kprintf("ydk: sptab: sid %d: runs %llu (1 page %llu, 2-15 %llu, 16-127 %llu, 128-511 %llu, 512+ %llu)\n", sids[i].sid,
		    (unsigned long long)runs, (unsigned long long)b1, (unsigned long long)b2, (unsigned long long)b16, (unsigned long long)b128,
		    (unsigned long long)b512);
	}
	kprintf("ydk: sptab: processes ended %llu (all invalid %llu), invalid pages %llu in %llu granules of 64KB (max %llu per process), "
	    "removed ranges %llu\n", (unsigned long long)sp_procs, (unsigned long long)sp_procs_all, (unsigned long long)sp_inv_pages,
	    (unsigned long long)sp_inv_grans, (unsigned long long)sp_inv_max, (unsigned long long)sp_ranges);
}

/* 0021: pmap_remove_options / pmap_protect_options の頭 */
/*
 * __DATA_CONST を写しに替える所で影を外さない (起動の引数 ydk_dckeep=1。既定 0 で前の形。todo の safarislow)。
 * vm_map_protect(VM_PROT_COPY) は範囲を自分の copy-on-write の写しで置き直す (vm_map_remap。パッチ 0037 がその間を
 * ydk_prot_copy_mark で知らせる)。置き直しの中の pmap_remove で、前は __DATA_CONST の範囲全体を穴にしていた。
 * 置き直した直後の写しは前の中身と同じなので、穴でない粒の影はそのまま正しい。後で中身が変わるのは書き込みの
 * COW だけで、その時 XNU が入れる PTE は書ける (影の保護より広い) ので、ydk_shadow_take がその粒を穴にする。
 * dyld が共有キャッシュの中の dylib を上書きする dylib (Safari の更新の Cryptex の WebKit など) を読むと、
 * __DATA_CONST を写しに替えて少し直す。WebKit のプロセスはそれぞれ __DATA_CONST を 1 万 9 千回ほど 4KB ずつ
 * 読みのフォルトで写していた (書きのフォルトは全部で 300 回ほど)
 */
static int sh_dckeep = -1;
#define PC_SLOTS 64
static struct {
	thread_t volatile th;
	pmap_t pmap;
	uint64_t lo, hi;
} pc_slot[PC_SLOTS];
static uint64_t pc_kept, pc_events, pc_noslot;

static int
dckeep_on(void)
{
	if (sh_dckeep < 0) {
		uint32_t v = 0;
		(void)PE_parse_boot_argn("ydk_dckeep", &v, sizeof(v));
		sh_dckeep = v != 0;
		if (sh_dckeep) {
			kprintf("ydk: shadow: ydk_dckeep=1 (keep __DATA_CONST views across vm_protect(VM_PROT_COPY))\n");
		}
	}
	return sh_dckeep;
}

void ydk_prot_copy_mark(pmap_t pmap, uint64_t start, uint64_t end, int on);
void
ydk_prot_copy_mark(pmap_t pmap, uint64_t start, uint64_t end, int on)
{
	if (!dckeep_on()) {
		return;
	}
	thread_t th = current_thread();
	if (!on) {
		for (int i = 0; i < PC_SLOTS; i++) {
			if (pc_slot[i].th == th) {
				pc_slot[i].pmap = NULL;
				__atomic_store_n(&pc_slot[i].th, (thread_t)NULL, __ATOMIC_RELEASE);
			}
		}
		return;
	}
	for (int i = 0; i < PC_SLOTS; i++) {
		thread_t z = NULL;
		if (__atomic_compare_exchange_n(&pc_slot[i].th, &z, th, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
			pc_slot[i].pmap = pmap;
			pc_slot[i].lo = start;
			pc_slot[i].hi = end;
			return;
		}
	}
	__atomic_fetch_add(&pc_noslot, 1, __ATOMIC_RELAXED); /* 席が無い: 前の形 (穴にする) */
}

/* このスレッドが pmap の [start, end) を写しに置き直している最中か */
static bool
in_prot_copy(pmap_t pmap, uint64_t start, uint64_t end)
{
	thread_t th = current_thread();
	for (int i = 0; i < PC_SLOTS; i++) {
		if (pc_slot[i].th == th) {
			return pc_slot[i].pmap == pmap && start >= pc_slot[i].lo && end <= pc_slot[i].hi;
		}
	}
	return false;
}

/*
 * [start, end) を穴にする。ただし __DATA_CONST の mapping と、iPad の cache の書ける mapping (YDK_SHADOW_MAP_RAW。YDK_SIMSHADOW_RW=1 の
 * 時だけある) の所は穴にしない (写しに置き直す最中だけ呼ぶ)。12-11 の 220356 (ydk_simcut=1): simshadow の process で cache の範囲を外したのは
 * 4,650 回 4,796 万ページで、ほぼ全部が dyld_sim の vm_protect(VM_PROT_COPY) (vm_map_protect → vm_map_remap)。置き直した写しの中身は前と
 * 同じなので、書ける mapping の影も残してよい (書けば COW の PTE を take が見て、その粒を穴にする)
 */
static void
cut_keep_dc(struct ydk_shadow_pm *s, uint64_t start, uint64_t end)
{
	const struct ydk_shadow_desc *d = &sids[s->sidx].d;
	uint64_t kept = 0;
	for (uint32_t i = 0; i < d->nmaps; i++) {
		uint64_t a = d->maps[i].addr + s->slide, e = a + d->maps[i].size;
		if (end <= a || start >= e) {
			continue;
		}
		uint64_t c0 = start > a ? start : a, c1 = end < e ? end : e;
		if (d->maps[i].flags & (YDK_SHADOW_MAP_DC | YDK_SHADOW_MAP_RAW)) {
			kept += (((c1 + SH_GRAN - 1) & ~(SH_GRAN - 1)) - (c0 & ~(SH_GRAN - 1))) >> YDK_SHADOW_GRAN_SHIFT;
			continue;
		}
		cut(s, c0, c1);
	}
	uint64_t n = __atomic_add_fetch(&pc_events, 1, __ATOMIC_RELAXED);
	__atomic_fetch_add(&pc_kept, kept, __ATOMIC_RELAXED);
	if (kept && (n <= 20 || (n & (n - 1)) == 0)) {
		kprintf("ydk: shadow: dckeep: upid %d kept %llu __DATA_CONST granules (%#llx-%#llx); %llu times, %llu granules so far, "
		    "%llu without a slot\n", s->upid, (unsigned long long)kept, (unsigned long long)start, (unsigned long long)end,
		    (unsigned long long)n, (unsigned long long)pc_kept, (unsigned long long)pc_noslot);
	}
}

/*
 * 調べ (起動の引数 ydk_simcut=1。既定 0。12-11): simshadow を置いた process で cache の範囲を外した (pmap_remove) 呼び出しの鎖の
 * 上位と、外した大きさ。sptab の validity で iPad の cache の読みの 74% が「外した範囲」に入っていた (214931) ので、どこが外すかを見る
 */
#define SC_STK 9
#define SC_SIGS 24
static int sc_on = -1;
static struct {
	uint64_t ret[SC_STK], n, pages, maxpages;
} sc_sig[SC_SIGS];
static uint64_t sc_total, sc_pagesum, sc_other;
static LCK_SPIN_DECLARE(sc_lck, &ydk_shadow_lck_grp);

static void
sc_note(uint64_t start, uint64_t end)
{
	uint64_t r[SC_STK] = {0};
	thread_t th = current_thread();
	vm_offset_t kstack = th != THREAD_NULL ? th->kernel_stack : 0;
	uint64_t fp = ydk_xnu_addr((uint64_t)(uintptr_t)__builtin_frame_address(0));
	for (int i = 0; i < SC_STK && kstack; i++) {
		if (fp < kstack || fp > kstack + kernel_stack_size - 16 || (fp & 7)) {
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
	uint64_t pg = (end - start) >> PAGE_SHIFT;
	lck_spin_lock(&sc_lck);
	sc_total++;
	sc_pagesum += pg;
	int k, lo_k = 0;
	for (k = 0; k < SC_SIGS && memcmp(sc_sig[k].ret, r, sizeof(r)) != 0; k++) {
		if (sc_sig[k].n < sc_sig[lo_k].n) {
			lo_k = k;
		}
	}
	if (k == SC_SIGS) {
		k = lo_k;
		sc_other += sc_sig[k].n;
		memcpy(sc_sig[k].ret, r, sizeof(r));
		sc_sig[k].n = sc_sig[k].pages = sc_sig[k].maxpages = 0;
	}
	sc_sig[k].n++;
	sc_sig[k].pages += pg;
	if (pg > sc_sig[k].maxpages) {
		sc_sig[k].maxpages = pg;
	}
	lck_spin_unlock(&sc_lck);
}

static void
sc_dump(void)
{
	if (sc_on <= 0) {
		return;
	}
	kprintf("ydk: simcut: removes in simulator processes %llu (%llu pages); dropped signatures %llu\n", (unsigned long long)sc_total,
	    (unsigned long long)sc_pagesum, (unsigned long long)sc_other);
	bool used[SC_SIGS] = {false};
	for (int j = 0; j < 10; j++) {
		int b = -1;
		for (int k = 0; k < SC_SIGS; k++) {
			if (!used[k] && sc_sig[k].n && (b < 0 || sc_sig[k].n > sc_sig[b].n)) {
				b = k;
			}
		}
		if (b < 0) {
			break;
		}
		used[b] = true;
		char line[1024];
		int n = snprintf(line, sizeof(line), "ydk: simcut:   %llu times, %llu pages (max %llu):", (unsigned long long)sc_sig[b].n,
		    (unsigned long long)sc_sig[b].pages, (unsigned long long)sc_sig[b].maxpages);
		for (int i = 0; i < SC_STK && sc_sig[b].ret[i] && n < (int)sizeof(line) - 100; i++) {
			char sb[96];
			if (!ydk_host->addr2sym(ydk_host_addr(sc_sig[b].ret[i]), sb, sizeof(sb))) {
				snprintf(sb, sizeof(sb), "%#llx", (unsigned long long)sc_sig[b].ret[i]);
			}
			n += snprintf(line + n, sizeof(line) - (size_t)n, " %s", sb);
		}
		kprintf("%s\n", line);
	}
}

/*
 * pmap_protect_options (prot != VM_PROT_NONE) のヒント (12-14):
 * パッチ 0021 が pmap_protect_options の頭で ydk_pmap_range_cut(..., prot) を呼んだ直後に、
 * 同じスレッドが pmap_flush_tlbs -> ydk_user_pmap_sync を呼ぶ。uproc_protect 1 発で同期し、
 * 空領域への不要な uunmap とページ単位の umap hostcall を省く
 */
#define PH_SLOTS 32
static struct {
	thread_t volatile th;
	pmap_t pmap;
	uint64_t lo, hi;
	uint32_t keep_mask;
} prot_hints[PH_SLOTS];

void ydk_pmap_protect_clear(void);
void
ydk_pmap_protect_clear(void)
{
	thread_t th = current_thread();
	for (int i = 0; i < PH_SLOTS; i++) {
		if (__atomic_load_n(&prot_hints[i].th, __ATOMIC_ACQUIRE) == th) {
			prot_hints[i].pmap = NULL;
			__atomic_store_n(&prot_hints[i].th, (thread_t)NULL, __ATOMIC_RELEASE);
		}
	}
}

static void
prot_hint_set(pmap_t pmap, uint64_t start, uint64_t end, vm_prot_t prot)
{
	thread_t th = current_thread();
	uint32_t km = ((prot & VM_PROT_READ) ? YDK_PROT_READ : 0) |
	    ((prot & VM_PROT_WRITE) ? YDK_PROT_WRITE : 0) |
	    ((prot & VM_PROT_EXECUTE) ? YDK_PROT_EXEC : 0);
	int free_i = -1;
	for (int i = 0; i < PH_SLOTS; i++) {
		thread_t cur = __atomic_load_n(&prot_hints[i].th, __ATOMIC_ACQUIRE);
		if (cur == th) {
			prot_hints[i].pmap = pmap;
			prot_hints[i].lo = start;
			prot_hints[i].hi = end;
			prot_hints[i].keep_mask = km;
			return;
		}
		if (cur == NULL && free_i < 0) {
			free_i = i;
		}
	}
	if (free_i >= 0) {
		thread_t z = NULL;
		if (__atomic_compare_exchange_n(&prot_hints[free_i].th, &z, th, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
			prot_hints[free_i].pmap = pmap;
			prot_hints[free_i].lo = start;
			prot_hints[free_i].hi = end;
			prot_hints[free_i].keep_mask = km;
		}
	}
}

bool ydk_pmap_protect_consume(pmap_t pmap, uint64_t start, uint64_t end, uint32_t *keep_mask);
bool
ydk_pmap_protect_consume(pmap_t pmap, uint64_t start, uint64_t end, uint32_t *keep_mask)
{
	thread_t th = current_thread();
	for (int i = 0; i < PH_SLOTS; i++) {
		if (__atomic_load_n(&prot_hints[i].th, __ATOMIC_ACQUIRE) == th) {
			bool hit = (prot_hints[i].pmap == pmap && start >= prot_hints[i].lo && end <= prot_hints[i].hi);
			if (hit) {
				*keep_mask = prot_hints[i].keep_mask;
				if (end >= prot_hints[i].hi) {
					prot_hints[i].pmap = NULL;
					__atomic_store_n(&prot_hints[i].th, (thread_t)NULL, __ATOMIC_RELEASE);
				}
				return true;
			}
			prot_hints[i].pmap = NULL;
			__atomic_store_n(&prot_hints[i].th, (thread_t)NULL, __ATOMIC_RELEASE);
			return false;
		}
	}
	return false;
}

void ydk_pmap_range_cut(pmap_t pmap, uint64_t start, uint64_t end, vm_prot_t prot);
void
ydk_pmap_range_cut(pmap_t pmap, uint64_t start, uint64_t end, vm_prot_t prot)
{
	if (pmap != kernel_pmap) {
		if (prot == VM_PROT_NONE) {
			ydk_pmap_protect_clear();
		} else if (end - start > PAGE_SIZE) {
			prot_hint_set(pmap, start, end, prot);
		} else {
			ydk_pmap_protect_clear();
		}
	}
	if (sc_on < 0) {
		uint32_t v = 0;
		(void)PE_parse_boot_argn("ydk_simcut", &v, sizeof(v));
		sc_on = v != 0;
	}
	if (sc_on > 0 && prot == VM_PROT_NONE && end > SIM_BASE && start < SIM_BASE + SIM_SPAN && pmap != kernel_pmap) {
		struct ydk_shadow_pm *s0 = ydk_shadow_of(pmap);
		if (s0 != NULL && s0->nsim > 0 && !s0->dead) {
			sc_note(start, end);
		}
	}
	if (pmap != kernel_pmap) {
		extern void ydk_win_anon_cut(pmap_t pmap, uint64_t start, uint64_t end, vm_prot_t prot);
		ydk_win_anon_cut(pmap, start, end, prot);
	}
	if (sh_active == 0 || end <= sh_glo || start >= sh_ghi || pmap == kernel_pmap) {
		return;
	}
	ydk_pmap_sync_lock(pmap);
	struct ydk_shadow_pm *s = ydk_shadow_of(pmap);
	if (s == NULL || end <= s->lo || start >= s->hi) {
		ydk_pmap_sync_unlock(pmap);
		return;
	}
	if (s->dead) {
		sh_stats[ST_DEAD_SKIP]++;
		ydk_pmap_sync_unlock(pmap);
		return;
	}
	if (prot == VM_PROT_NONE) {
		sp_cut(s, start, end); /* Phase 1a: 外した範囲は shared page table の答えを使えない */
		sh_stats[ST_REMOVE]++;
		sh_cut_why = "remove";
		if (dckeep_on() && in_prot_copy(pmap, start, end)) {
			cut_keep_dc(s, start, end);
		} else {
			cut_ex(s, start, end, 1);
		}
	} else {
		/* 新しい保護が影の保護の一部を落とす mapping の所だけ穴に (上げるだけなら何もしない) */
		uint32_t keep = YDK_PROT_READ | ((prot & VM_PROT_WRITE) ? YDK_PROT_WRITE : 0) |
		    ((prot & VM_PROT_EXECUTE) ? YDK_PROT_EXEC : 0);
		const struct ydk_shadow_desc *d = &sids[s->sidx].d;
		sh_stats[ST_PROTECT]++;
		sh_cut_why = "protect";
		for (uint32_t i = 0; i < d->nmaps; i++) {
			uint64_t a = d->maps[i].addr + s->slide, e = a + d->maps[i].size;
			if (end <= a || start >= e || (d->maps[i].prot & ~keep) == 0) {
				continue;
			}
			sh_stats[ST_PROTECT_CUT]++;
			cut(s, start > a ? start : a, end < e ? end : e);
		}
	}
	ydk_pmap_sync_unlock(pmap);
}

/* 0021: 地図を壊す (もう誰もその地図で走らない)。影はそのまま、pmap と一緒に消える */
void ydk_pmap_terminating(pmap_t pmap);
void
ydk_pmap_terminating(pmap_t pmap)
{
	if (pmap == kernel_pmap) {
		return;
	}
	/* 共有領域のフォルトの記録を名前の表に入れる (replay_ydk.c) */
	extern void ydk_replay_pmap_gone(pmap_t pmap);
	ydk_replay_pmap_gone(pmap);
	/* ydkproc のページも外さない (user_ydk.c の upmap の dying) */
	extern void ydk_user_pmap_dying(pmap_t pmap);
	ydk_user_pmap_dying(pmap);
	if (sh_active == 0) {
		return;
	}
	ydk_pmap_sync_lock(pmap);
	struct ydk_shadow_pm *s = ydk_shadow_of(pmap);
	if (s != NULL) {
		s->dead = 1;
	}
	ydk_pmap_sync_unlock(pmap);
}

/* user_ydk.c の ydk_pmap_destroyed から (ydkproc を消す前に) */
void ydk_shadow_pmap_destroyed(pmap_t pmap);
void
ydk_shadow_pmap_destroyed(pmap_t pmap)
{
	if (sh_sim > 0) {
		sim_forget(pmap);
	}
	if (sh_active == 0) {
		return;
	}
	ydk_pmap_sync_lock(pmap);
	struct ydk_shadow_pm *s = ydk_shadow_of(pmap);
	if (s != NULL) {
		sp_destroyed(s); /* Phase 1a: この process の使えない所の数を足す */
		__atomic_store_n(&s->pmap, NULL, __ATOMIC_RELEASE);
		__atomic_store_n(&shkey[s - shpm], NULL, __ATOMIC_RELEASE);
		__atomic_fetch_sub(&sh_active, 1, __ATOMIC_SEQ_CST);
	}
	ydk_pmap_sync_unlock(pmap);
}

/* 0007 (user_ydk.c の ydk_shared_region_slide): スライドを 64KB の倍数にするか */
int ydk_shadow_slide_align(void);
int
ydk_shadow_slide_align(void)
{
	return enabled();
}
