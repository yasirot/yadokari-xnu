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
#include <ydk_xnu/host.h>
#include <ydk_xnu/window.h>
#include <pexpert/pexpert.h>
#include <kern/clock.h>

extern const struct ydk_host_ops *ydk_host;
extern void kprintf(const char *fmt, ...) __printflike(1, 2);
extern void ydk_pmap_sync_lock(pmap_t pmap);
extern void ydk_pmap_sync_unlock(pmap_t pmap);
/* user_ydk.c */
extern void ydk_user_sync_range(pmap_t pmap, int32_t upid, uint64_t start, uint64_t end);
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
	uint8_t holes[SH_MAX_GRAN / 8];
	uint8_t units[(SH_MAX_UNITS + 7) / 8]; /* ホストにビューを置いた単位 (1)。遅延の置き */
};
static struct ydk_shadow_pm shpm[SH_MAX_PM];
static volatile uint32_t sh_active; /* 使っている shpm の数 */
/*
 * shpm[i] の pmap だけを並べた表と、使ったことのある欄の上端 (上がるだけ)。ydk_shadow_of は umap のたびに呼ばれるので、
 * 1 個 8 KB を超える shpm をまたがず、ここを sh_hi まで探す。欄を取るのはここへの cmpxchg、外すのは NULL を書く
 */
static pmap_t volatile shkey[SH_MAX_PM];
static volatile uint32_t sh_hi;
static volatile uint64_t sh_glo = UINT64_MAX, sh_ghi; /* どの影の帯も含む範囲 (広がるだけ) */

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
			return (d->maps[i].flags & YDK_SHADOW_MAP_DC) != 0;
		}
	}
	return false;
}

static inline int
set_hole(struct ydk_shadow_pm *s, uint32_t g)
{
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
	uint32_t hi = __atomic_load_n(&sh_hi, __ATOMIC_ACQUIRE);
	for (uint32_t i = 0; i < hi; i++) {
		if (shkey[i] == pmap) {
			return &shpm[i];
		}
	}
	return NULL;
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

static void drop_all(struct ydk_shadow_pm *s);

/*
 * [lo, hi) に掛かる影の粒を穴にし、ホストに置き直させ、穴になった所の PTE のあるページ (影に任せていたもの) を
 * ydkproc に写す。同期の錠を持って呼ぶ
 */
static void
cut(struct ydk_shadow_pm *s, uint64_t lo, uint64_t hi)
{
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
			if (!(d->maps[i].flags & YDK_SHADOW_MAP_DC)) {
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
		drop_all(s);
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
	uint64_t t0 = mach_absolute_time();
	ydk_user_sync_range(s->pmap, s->upid, ulo, uhi);
	uint64_t ns = 0;
	absolutetime_to_nanoseconds(mach_absolute_time() - t0, &ns);
	sh_stats[ST_RESYNC]++;
	sh_stats[ST_RESYNC_NS] += ns;
}

/* この pmap の影をやめる: 全部を穴にし、ビューを外し、PTE のあるページを写す */
static void
drop_all(struct ydk_shadow_pm *s)
{
	sh_stats[ST_DROPPED]++;
	const struct ydk_shadow_desc *d = &sids[s->sidx].d;
	for (uint32_t g = 0; g < d->ngran; g++) {
		(void)set_hole(s, g);
	}
	kprintf("ydk: shadow: too many holes in upid %d (%u granules, %u cuts); dropping its shared cache views\n", s->upid,
	    s->nholes, s->ncuts);
	(void)ydk_host->ushadow_sync(s->upid, sids[s->sidx].sid, s->slide, s->lo, s->hi - s->lo, s->holes);
	ydk_user_sync_range(s->pmap, s->upid, s->lo, s->hi);
}

/*
 * user_ydk.c の同期から: PTE のある va のページ。影に任せる (ホストに置かない) なら 1、ふつうに置くなら 0。
 * 違っていて穴を開けた (va を含む粒は写し終えた) なら 2 で、*next に続きの番地を返す
 */
int ydk_shadow_take(struct ydk_shadow_pm *s, uint64_t va, uint64_t pte, uint64_t *next);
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
	if ((pte_prot_bits(pte) & ~prot) == 0 &&
	    ydk_host->shadow_same(sids[s->sidx].sid, va - s->slide, YDK_PHYSMAP_BASE + pa) == 1 && !inject_hit()) {
		sh_stats[ST_SAME]++;
		return 1;
	}
	sh_stats[ST_DIFF]++;
	uint64_t glo = va & ~(SH_GRAN - 1);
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
#define SH_PROF 1024 /* 12-06: 256 では足りなかった (起動からシステム終了までに名前は 460 ほど) */
struct sh_prof {
	uint64_t key; /* 名前のハッシュと共有キャッシュの UUID (0 は空き) */
	uint8_t bits[(SH_MAX_UNITS + 7) / 8];
};
/*
 * 表はシステム終了の時にホストへ残し (host ops 版 35 の blob_put、rtpatch の blob-shprof.bin)、次の起動で初めて引く時に読む。
 * 単位の大きさと数が違えば読まない
 */
#define SH_PROF_MAGIC "YDKSHPF1"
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
		}
	}
	__atomic_store_n(&sh_prof_loaded, 2, __ATOMIC_RELEASE);
}

/* システム終了の時に (replay_ydk.c の ydk_replay_dump から) */
void ydk_shadow_prof_save(void);
void
ydk_shadow_prof_save(void)
{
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
	return NULL;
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
			int32_t r = ydk_host->ushadow_sync(s->upid, e->sid, s->slide, ulo, uhi - ulo, s->holes);
			if (r != 0) {
				if (r < 0) {
					cut(s, ulo, uhi);
				} else {
					resync_unit(s, ulo, uhi);
				}
			}
			sh_stats[ST_UNIT_HOT]++; /* 先に置いた数に入れる (ホストの数えの欄は増やさない) */
			sh_prof_placed++;
		}
	}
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
int ydk_shadow_fault(pmap_t pmap, uint64_t va);
int
ydk_shadow_fault(pmap_t pmap, uint64_t va)
{
	if (sh_active == 0 || va < sh_glo || va >= sh_ghi || pmap == kernel_pmap || sh_lazy == 0) {
		return 0;
	}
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
			int32_t r = ydk_host->ushadow_sync(s->upid, e->sid, s->slide, ulo, uhi - ulo, s->holes);
			if (r != 0) {
				/* 穴が足された (か失敗した): その単位の PTE のあるページを写す。失敗なら単位を穴にする */
				if (r < 0) {
					cut(s, ulo, uhi);
				} else {
					resync_unit(s, ulo, uhi);
				}
			}
			sh_stats[ST_UNIT_HOT]++;
		}
	}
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
	s->nholes = s->ncuts = 0;
	memset(s->holes, 0, sizeof(s->holes));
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
	/* 既にあるページ (update_task の copyin が入れたキャッシュの頭など) */
	for (uint32_t i = 0; i < d->nmaps; i++) {
		uint64_t a = d->maps[i].addr + slide, e = a + d->maps[i].size;
		for (uint64_t va = a; va < e;) {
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
			for (; va < nx && va < e; va += PAGE_SIZE) {
				pt_entry_t *pte = pmap_pte(pmap, va);
				if (pte == NULL || !(*pte & INTEL_PTE_VALID)) {
					continue;
				}
				uint32_t g = d->maps[i].gbase + (uint32_t)((va - a) >> YDK_SHADOW_GRAN_SHIFT);
				if (hole(s, g)) {
					continue;
				}
				if ((pte_prot_bits(*pte) & ~d->maps[i].prot) == 0 &&
				    ydk_host->shadow_same(sids[sidx].sid, va - slide, YDK_PHYSMAP_BASE + pte_to_pa(*pte)) == 1 &&
				    !inject_hit()) {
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
			ydk_user_sync_range(pmap, upid, a, a + d->maps[i].size);
		}
	} else {
		hot_place(s);
	}
	sh_stats[ST_PLACED]++;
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

/* [start, end) を穴にする。ただし __DATA_CONST の mapping の所は穴にしない (写しに置き直す最中だけ呼ぶ) */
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
		if (d->maps[i].flags & YDK_SHADOW_MAP_DC) {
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

void ydk_pmap_range_cut(pmap_t pmap, uint64_t start, uint64_t end, vm_prot_t prot);
void
ydk_pmap_range_cut(pmap_t pmap, uint64_t start, uint64_t end, vm_prot_t prot)
{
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
		sh_stats[ST_REMOVE]++;
		if (dckeep_on() && in_prot_copy(pmap, start, end)) {
			cut_keep_dc(s, start, end);
		} else {
			cut(s, start, end);
		}
	} else {
		/* 新しい保護が影の保護の一部を落とす mapping の所だけ穴に (上げるだけなら何もしない) */
		uint32_t keep = YDK_PROT_READ | ((prot & VM_PROT_WRITE) ? YDK_PROT_WRITE : 0) |
		    ((prot & VM_PROT_EXECUTE) ? YDK_PROT_EXEC : 0);
		const struct ydk_shadow_desc *d = &sids[s->sidx].d;
		sh_stats[ST_PROTECT]++;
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
	if (sh_active == 0) {
		return;
	}
	ydk_pmap_sync_lock(pmap);
	struct ydk_shadow_pm *s = ydk_shadow_of(pmap);
	if (s != NULL) {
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
