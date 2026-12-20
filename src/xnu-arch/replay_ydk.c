/*
 * SPDX-License-Identifier: MIT
 *
 * yadokari-xnu の arch 層: exec の直後の共有領域のフォルトを、前回の同じプログラムの記録から先に解く (記録と再生)。
 *
 * フォルト 1 回はトラップの往復 (デバッガーの口、Windows が例外を届けて戻すまで) だけで 15 µs ほどかかる
 * (internal/design/perf-3.md の 15)。posix_spawn 1 回の子は約 290 回フォルトし、うち約 120 回は共有領域 (共有キャッシュの
 * __DATA の読みと COW の書き込み、影の穴の読み) で、同じプログラムなら毎回ほぼ同じページを同じ順に触る。共有領域の
 * スライドは起動中のすべてのプロセスで同じなので、番地をそのまま覚えられる。
 *
 * - 記録するのは共有キャッシュの mapping (user_ydk.c の ydk_sr_kind) の中だけ。共有領域の番地の範囲には、プロセスごとに
 *   番地の違う割り当ても入る (ubench では 0x7ffe87xxxxxx の帯。覚えても次のプロセスでは当たらない)
 * - 記録: dyld が共有領域につないだ時 (パッチ 0021 の ydk_shared_region_attached。exec したプロセスだけ。fork の子は
 *   共有領域を受け継ぐので来ない) から 2 秒の間、XNU に渡した (影で済まなかった) 共有領域のフォルトの番地と種類
 *   (読み、書き、実行) を、最大 RP_CAP 件。プロセスが終わるか、いっぱいか、2 秒を過ぎたら、名前 (p_comm) ごとの表に入れる
 * - 先に解いたページが使われたかは分からない (ホストのページの表の accessed は見えない)。なので同じ名前の RP_PROBE 回に
 *   1 回 (と初めての回) は先置きをせず、起きたフォルトで表を入れ替える (確かめの回)。ほかの回は先置きをして、残った
 *   フォルトを表に足す (RP_CAP まで)。前の形 (先に解いたページを引き継ぐ) は、同じ名前の別の使われ方 (ubench の親と子)
 *   の記録で表が埋まり、要らないページを毎回先に解いた
 * - 再生: つないだ時に、同じ名前の記録の番地を vm_fault で先に解く (XNU のフォルトの処理と同じことを、トラップ
 *   無しで)。もう置いてあるページ (PTE があり、書き込みなら書ける) は飛ばす。書き込みは COW の写しを作るので、使わずに
 *   終わるページの分だけメモリが増える (前回に書いたページだけ。1 プロセス RP_CAP 枚まで)
 * - 起動の引数 ydk_srreplay=0 で使わない
 *
 * ファイルのページ (起動の引数 ydk_srreplay_file=1 の時だけ。既定は 0 で、上の共有領域の道は変えない):
 * - spawn の子のフォルト約 200 回のうち 92 回は、ディスクの dyld (/usr/lib/dyld。共有キャッシュの dyld に乗り換える前に
 *   走る) のテキストの実行と、自分を直す __DATA の読み・書き。本体のページも少し。どれも ASLR で番地がずれるので、
 *   番地ではなく (vnode、vid、領域の長さ、領域の頭からの位置) で覚える (osfmk/vm/bsd_vm.c の task_find_region_details)
 * - 記録: exec したプロセス (P_EXEC。fork の子は受け継がない) が初めて走る時 (user_ydk.c の ydkproc を作った所。
 *   ydk_replay_exec) から 2 秒の間、共有領域より下のファイルの領域へのフォルトを、最大 FP_CAP 件。表、スロット、確かめの
 *   回は共有領域と別に持つ (同じ名前でも数を取り合わない)
 * - 再生: 同じ時 (exec の後の初めての走り。dyld はまだ 1 命令も走っていない) に、ファイルの領域を並べて、記録と
 *   (vnode、vid、長さ) が合う領域の同じ位置を vm_fault で先に解く。書き込みで解けなければ読みでもう一度。どの領域にも
 *   合わなかった記録も数える (領域が切られたり合わさったりして鍵が外れていないかを見るため)
 * - 無名のメモリ (スタック、dyld と malloc の割り当て) は、子ごとに番地がずれて合わないので覚えない
 *
 * fork の子 (起動の引数 ydk_srreplay_fork=1 の時だけ。既定 0):
 * - fork の子の地図は fork した時の親の地図の写しなので、同じ親から fork した子は同じ番地を触る。ubench の fork_exit は
 *   1 回 7.5 ms (Mac 0.41 ms) で、子の初めの走りのフォルト (atfork の処理などが親のページの写しに書く) が多い
 * - 鍵は (親の pid、名前)。exec していない地図が初めて走る時 (ydk_replay_exec と同じ所) から 2 秒の間、子のフォルトの
 *   番地と種類を全部 (共有領域も無名も) 覚え、次の同じ鍵の子の同じ時に vm_fault で先に解く。親が地図を変えた後の子では
 *   番地が外れることがあるが、外れても地図の中を正しく解くだけ (書き込みなら写しが 1 枚増える)
 */
#include <stdint.h>
#include <string.h>
#include <kern/kalloc.h>
#include <kern/locks.h>
#include <kern/task.h>
#include <kern/clock.h>
#include <i386/pmap.h>
#include <i386/pmap_internal.h>
#include <mach/shared_region.h>
#include <vm/vm_fault.h>
#include <vm/vm_map.h>
#include <vm/vm_map_xnu.h>
#include <vm/vm_map_internal.h>
#include <vm/vm_map_lock_internal.h>
#include <vm/vm_object_internal.h>
#include <pexpert/pexpert.h>
#include <ydk_xnu/host.h>

extern void kprintf(const char *fmt, ...) __printflike(1, 2);
extern void proc_selfname(char *buf, int size);
extern int ydk_sr_kind(uint64_t va); /* user_ydk.c: 共有キャッシュの mapping の中なら 0〜3 */
extern int ydk_proc_did_exec(void *p); /* threadname_ydk.c: p_flag の P_EXEC */
extern int ydk_proc_ppid(void *p);     /* threadname_ydk.c: p_ppid */
extern int ydk_replay_sync_begin(pmap_t pmap);
extern void ydk_replay_sync_flush(int slot, pmap_t pmap, uint64_t *vas, uint32_t n);
extern void ydk_replay_sync_flush_ex(int slot, pmap_t pmap, uint64_t *vas, uint32_t n, int prefetch);
extern int32_t ydk_replay_pipe_upid(pmap_t pmap);
extern void ydk_replay_pipe_add(pmap_t pmap, int32_t upid, uint64_t va, struct ydk_umap_ent *buf, uint32_t *nbuf, uint32_t thresh, int *pushed);
extern void ydk_replay_pipe_finish(int slot, pmap_t pmap, int32_t upid, struct ydk_umap_ent *buf, uint32_t nbuf, int pushed, int prefetch);
extern void ydk_shadow_covers_batch(pmap_t pmap, const uint64_t *va_fl, uint32_t n, uint8_t *out);
extern void ydk_tl_note(char kind, uint64_t a, uint64_t b); /* user_ydk.c: 調べの時系列 (ydk_tl の時だけ) */
extern int ydk_tl_active(void);
extern bool ydk_a64_self(void);
extern int ydk_a64_fast_on(void);

#define RP_CAP 384          /* 1 プロセスで覚えるフォルト */
#define RP_SLOTS 64         /* 同時に記録するプロセス */
#define RP_NAMES 128        /* 名前ごとの表 */
#define RP_REC_NS (2ull * NSEC_PER_SEC)
#define RP_LO 0x00007FF800000000ull /* 共有領域 (commpage の手前まで) */
#define RP_HI 0x00007FFFFFE00000ull
#define RP_W 1ull                   /* 番地の下の印: 書き込み */
#define RP_X 2ull                   /* 実行 */
#define RP_PROBE 8                  /* 確かめの回の間隔 (既定。起動の引数 ydk_srreplay_probe で変える) */
#define FP_CAP 512                  /* ファイルのページ: 1 プロセスで覚えるフォルト */
#define FP_REGIONS 1024             /* 再生で並べる領域の上限 (止まらないように) */

struct rp_slot {
	pmap_t pmap;          /* NULL は空き */
	char name[17];
	uint64_t t0;          /* つないだ時刻 (mach_absolute_time) */
	volatile uint32_t n;  /* 書いた数 (RP_CAP を超えることがある。超えた分は捨てる) */
	volatile uint32_t closed;
	uint32_t merge;       /* 1: 表に足す (先置きをした回)、0: 表を入れ替える (確かめの回) */
	uint64_t va[RP_CAP];
};

/* 確かめの回の間隔 (起動の引数 ydk_srreplay_grow。下の probe_due) */
struct rp_probe_st {
	uint32_t ival, next;
};

struct rp_name {
	char name[17];
	uint32_t n;
	uint32_t runs; /* つないだ回数 (確かめの回を決める) */
	struct rp_probe_st pb;
	uint64_t used; /* 入れ替えの順 (大きいほど新しい) */
	uint64_t va[RP_CAP];
};

/* ファイルのページの記録 1 件: 領域 (vnode、vid、長さ) と、その頭からの位置 (下の 12 ビットに RP_W / RP_X) */
#define FP_BSS_BIT 0x80000000u
struct fp_ent {
	uint64_t vp;
	uint64_t rel;
	uint32_t vid;
	uint32_t npg; /* 領域の長さ (ページ)。FP_BSS_BIT が立つ時は先頭イメージからの無名 BSS 相対位置 */
};

struct fp_img {
	uint64_t vp;
	uint64_t start;
	uint32_t vid;
	uint32_t npg;
};

struct fp_slot {
	pmap_t pmap;          /* NULL は空き */
	char name[17];
	uint64_t t0;          /* exec の後の初めての走りの時刻 */
	volatile uint32_t n;
	volatile uint32_t closed;
	uint32_t merge;
	uint32_t nimgs;
	struct fp_img imgs[4];
	struct fp_ent ent[FP_CAP];
};

struct fp_name {
	char name[17];
	uint32_t n;
	uint32_t runs;
	struct rp_probe_st pb;
	uint64_t used;
	struct fp_ent ent[FP_CAP];
};

/* fork の子: 番地 | 印 (共有領域と同じ形)。鍵は (親の pid、名前) */
struct kp_slot {
	pmap_t pmap;
	char name[17];
	int32_t ppid;
	uint64_t t0;
	volatile uint32_t n;
	volatile uint32_t closed;
	uint32_t merge;
	uint64_t va[RP_CAP];
};

struct kp_name {
	char name[17];
	int32_t ppid;
	uint32_t n;
	uint32_t runs;
	struct rp_probe_st pb;
	uint64_t used;
	uint64_t va[RP_CAP];
};

static struct rp_slot slots[RP_SLOTS];
static struct rp_name names[RP_NAMES];
static struct fp_slot fslots[RP_SLOTS];
static struct fp_name fnames[RP_NAMES];
static struct kp_slot kslots[RP_SLOTS];
static struct kp_name knames[RP_NAMES];
static uint64_t name_clock, fname_clock, kname_clock;
static int rp_on = -1;
static int fp_on = -1; /* 起動の引数 ydk_srreplay_file (既定 0) */
static int kp_on = -1; /* 起動の引数 ydk_srreplay_fork (既定 0) */
static uint32_t rp_probe = RP_PROBE; /* 確かめの回の間隔 (起動の引数 ydk_srreplay_probe) */
/*
 * 起動の引数 ydk_srreplay_grow=1 (既定 0。12-16): 確かめの回 (先に解かず、踏んだページを覚え直す) は 1 回 約 2.9 ms 余計にかかり、32 回に
 * 1 回でも posix_spawn の平均を約 90 µs 上げていた。確かめの後に表がほとんど縮まなければ (使われないページが溜まっていない)
 * 間隔を倍にし (RP_GROW_MAX 倍まで)、4 分の 1 を超えて縮むか表が一杯なら元の間隔に戻す。新しく踏んだページは毎回足される
 * ので、中身が入れ替わった時も表は先に大きくなっていて、確かめで縮む
 */
#define RP_GROW_MAX 16
static int rp_grow;
static int rp_pipe; /* 起動の引数 ydk_fork_pipe (既定 0): 1 で fork_start、2 で attach も vm_fault と umap_batch を並列化 */
static uint64_t rec_abs;

static bool
probe_due(uint32_t *runs, struct rp_probe_st *pb)
{
	uint32_t r = (*runs)++;
	if (rp_grow <= 0) {
		return r % rp_probe == 0;
	}
	if (pb->ival == 0) {
		pb->ival = rp_probe;
		pb->next = rp_probe;
	}
	if (r < pb->next) {
		return false;
	}
	pb->next = r + pb->ival;
	return true;
}

/* 確かめの回の記録を表に入れた時: 前の件数、新しい件数、表の大きさ */
static void
probe_done(uint32_t runs, struct rp_probe_st *pb, uint32_t was, uint32_t now, uint32_t cap)
{
	if (rp_grow <= 0 || pb->ival == 0) {
		return;
	}
	if (was > 0 && now < cap && was < cap && now >= was - was / 4) {
		pb->ival = pb->ival < rp_probe * RP_GROW_MAX ? pb->ival * 2 : pb->ival;
	} else {
		pb->ival = rp_probe;
	}
	pb->next = runs + pb->ival;
}
static LCK_GRP_DECLARE(ydk_replay_lck_grp, "ydk_replay");
static LCK_MTX_DECLARE(ydk_replay_mtx, &ydk_replay_lck_grp);

static struct {
	uint64_t attach, hit, pages, skipped, failed, recorded, commits, noslot, probes;
	/* ファイルのページ: exec の後の口に来た、記録が当たった、先に解いた (うち読みでやり直した)、置いてあって飛ばした、
	 * 失敗、どの領域にも合わなかった記録、記録した、ファイルでない (無名) フォルト、表に入れた、スロットが無い、確かめの回 */
	uint64_t fexec, fhit, fpages, fretry, fskipped, ffailed, funmatched, frecorded, fanon, fcommits, fnoslot, fprobes;
	/* fork の子: 来た、記録が当たった、先に解いた、置いてあって飛ばした、失敗、記録した、表に入れた、スロットが無い、確かめの回 */
	uint64_t kfork, khit, kpages, kskipped, kfailed, krecorded, kcommits, knoslot, kprobes;
} st;
/* 調べるため: 起動の引数 ydk_srreplay_dbg=N で、N 番目につないだプロセスの先置きと、その後のフォルトを出す */
static uint32_t dbg_nth;
static pmap_t dbg_pmap;
/*
 * 調べるため: 起動の引数 ydk_pfkind=<名前> で、その名前 (p_comm) のプロセスが XNU に渡したフォルトを種類ごとに数え、
 * システム終了の時に出す (ydk_replay_dump)。種類は 共有キャッシュの mapping / 共有領域のほか (プロセスごとの割り当て) /
 * 下のファイルの領域 / 下の無名のメモリ、それぞれ 読み / 書き / 実行。アプリを開く時のフォルト (Safari は 1 回 約 14,000) の
 * 回数を消す手を選ぶため (internal/todo/decisions-2026-12-04.md の「アプリを開く時間」)。先置きの記録の上限は 384 + 512 件
 */
static char pfk_name[17];
static int pfk_on = -1;
static uint64_t pfk_n[4][3];
/*
 * 同じ名前のプロセスの、置かれていないページへの書きのフォルト (先置きの入口に来たもの) の並び方: 同じスレッドの続きの数
 * (0 = 続きでない、1 = 2 枚目、2 = 3 枚目から = 先置きが始まる) ごとの回数と、続きが 0 か 1 の回のうち、前のページ / 次の
 * ページがもう置いてあった回数。スレッドごとに「最後の 1 ページ」しか覚えないので、2 つの伸びる領域を交互に触ると続きに
 * ならない。前のページが置いてあるかで続きを見分ければ拾える回数を見る (ページのロードの WebContent は書きが 3 万回)
 */
static uint64_t pfk_seq[3], pfk_prev, pfk_next, pfk_both;

int ydk_pfkind_self(void);
int
ydk_pfkind_self(void)
{
	if (pfk_on < 0) {
		pfk_on = PE_parse_boot_argn("ydk_pfkind", pfk_name, sizeof(pfk_name)) && pfk_name[0] != 0;
	}
	if (pfk_on <= 0) {
		return 0;
	}
	char name[17] = "";
	proc_selfname(name, sizeof(name));
	return strncmp(name, pfk_name, sizeof(name)) == 0;
}

void ydk_pfkind_seq(uint32_t seq, int prev, int next);
void
ydk_pfkind_seq(uint32_t seq, int prev, int next)
{
	__atomic_fetch_add(&pfk_seq[seq > 2 ? 2 : seq], 1, __ATOMIC_RELAXED);
	if (seq < 2) {
		if (prev) {
			__atomic_fetch_add(&pfk_prev, 1, __ATOMIC_RELAXED);
		}
		if (next) {
			__atomic_fetch_add(&pfk_next, 1, __ATOMIC_RELAXED);
		}
		if (prev && next) {
			__atomic_fetch_add(&pfk_both, 1, __ATOMIC_RELAXED);
		}
	}
}

static bool
enabled(void)
{
	if (rp_on < 0) {
		int v = 1;
		(void)PE_parse_boot_argn("ydk_srreplay", &v, sizeof(v));
		nanoseconds_to_absolutetime(RP_REC_NS, &rec_abs);
		(void)PE_parse_boot_argn("ydk_srreplay_dbg", &dbg_nth, sizeof(dbg_nth));
		int f = 0;
		(void)PE_parse_boot_argn("ydk_srreplay_file", &f, sizeof(f));
		fp_on = v > 0 && f > 0;
		int k = 0;
		(void)PE_parse_boot_argn("ydk_srreplay_fork", &k, sizeof(k));
		kp_on = v > 0 && k > 0;
		uint32_t pr = RP_PROBE;
		(void)PE_parse_boot_argn("ydk_srreplay_probe", &pr, sizeof(pr));
		rp_probe = pr > 0 ? pr : RP_PROBE;
		(void)PE_parse_boot_argn("ydk_srreplay_grow", &rp_grow, sizeof(rp_grow));
		(void)PE_parse_boot_argn("ydk_fork_pipe", &rp_pipe, sizeof(rp_pipe));
		rp_on = v;
	}
	return rp_on > 0;
}

int ydk_replay_pipe_on(void);
int
ydk_replay_pipe_on(void)
{
	if (rp_on < 0) {
		(void)enabled();
	}
	return rp_pipe;
}

/* 錠の中で: スロットの記録を名前の表に入れ、スロットを空ける */
static void
commit_locked(struct rp_slot *s)
{
	__atomic_store_n(&s->closed, 1, __ATOMIC_SEQ_CST);
	uint32_t n = __atomic_load_n(&s->n, __ATOMIC_SEQ_CST);
	if (n > RP_CAP) {
		n = RP_CAP;
	}
	if (n > 0 || !s->merge) {
		struct rp_name *e = NULL, *old = &names[0];
		for (int i = 0; i < RP_NAMES; i++) {
			if (names[i].name[0] && strncmp(names[i].name, s->name, sizeof(names[i].name)) == 0) {
				e = &names[i];
				break;
			}
			if (names[i].used < old->used) {
				old = &names[i];
			}
		}
		if (e == NULL) {
			e = old;
			strlcpy(e->name, s->name, sizeof(e->name));
			e->n = 0;
			e->runs = 1;
			e->pb = (struct rp_probe_st){0, 0};
		}
		/* 同じページは 1 件にまとめる (印は合わせる)。足す回は今の表の後ろに、入れ替える回は空から */
		uint32_t m = s->merge ? e->n : 0;
		for (uint32_t i = 0; i < n; i++) {
			uint64_t pg = s->va[i] & ~(uint64_t)PAGE_MASK;
			uint32_t j = 0;
			while (j < m && (e->va[j] & ~(uint64_t)PAGE_MASK) != pg) {
				j++;
			}
			if (j < m) {
				e->va[j] |= s->va[i] & PAGE_MASK;
			} else if (m < RP_CAP) {
				e->va[m++] = s->va[i];
			}
		}
		if (!s->merge) {
			probe_done(e->runs, &e->pb, e->n, m, RP_CAP);
		}
		e->n = m;
		e->used = ++name_clock;
		st.commits++;
	}
	__atomic_store_n(&s->pmap, NULL, __ATOMIC_RELEASE);
}

/* 錠の中で: 2 秒を過ぎた記録を入れて空ける */
static void
reap_locked(uint64_t now)
{
	for (int i = 0; i < RP_SLOTS; i++) {
		if (slots[i].pmap != NULL && now - slots[i].t0 > rec_abs) {
			commit_locked(&slots[i]);
		}
	}
}

/* 書き込みなら書ける、実行なら実行できる PTE があるか */
static bool
mapped_enough(pmap_t pmap, uint64_t va, uint64_t fl)
{
	pt_entry_t *pte = pmap_pte(pmap, va);
	if (pte == NULL) {
		return false;
	}
	pt_entry_t v = *pte;
	if (!(v & INTEL_PTE_VALID)) {
		return false;
	}
	if ((fl & RP_W) && !(v & INTEL_PTE_WRITE)) {
		return false;
	}
	if ((fl & RP_X) && (v & INTEL_PTE_NX)) {
		return false;
	}
	return true;
}

/* shadow_ydk.c の ydk_shared_region_attached から (dyld が共有領域につないだ時。task は今のタスク) */
void ydk_replay_attach(task_t task);
void
ydk_replay_attach(task_t task)
{
	if (!enabled() || task != current_task() || task->map == VM_MAP_NULL) {
		return;
	}
	vm_map_t map = task->map;
	pmap_t pmap = vm_map_pmap(map);
	char name[17] = "";
	proc_selfname(name, sizeof(name));
	if (name[0] == 0) {
		return;
	}
	uint64_t now = mach_absolute_time();
	uint64_t va[RP_CAP];
	uint32_t n = 0, merge = 0;
	lck_mtx_lock(&ydk_replay_mtx);
	st.attach++;
	reap_locked(now);
	for (int i = 0; i < RP_NAMES; i++) {
		if (names[i].name[0] && strncmp(names[i].name, name, sizeof(names[i].name)) == 0) {
			names[i].used = ++name_clock;
			if (!probe_due(&names[i].runs, &names[i].pb)) {
				n = names[i].n;
				memcpy(va, names[i].va, n * sizeof(uint64_t));
				merge = 1;
			} else {
				st.probes++;
			}
			break;
		}
	}
	/* 記録のスロット (同じ pmap がもうあれば入れ直す: 同じタスクがつなぎ直した) */
	struct rp_slot *s = NULL;
	for (int i = 0; i < RP_SLOTS; i++) {
		if (slots[i].pmap == pmap) {
			commit_locked(&slots[i]);
		}
	}
	for (int i = 0; i < RP_SLOTS; i++) {
		if (slots[i].pmap == NULL) {
			s = &slots[i];
			break;
		}
	}
	if (s != NULL) {
		strlcpy(s->name, name, sizeof(s->name));
		s->t0 = now;
		s->n = 0;
		s->merge = merge;
		s->closed = 0;
		__atomic_store_n(&s->pmap, pmap, __ATOMIC_RELEASE);
	} else {
		st.noslot++;
	}
	lck_mtx_unlock(&ydk_replay_mtx);
	if (n > 0) {
		__atomic_fetch_add(&st.hit, 1, __ATOMIC_RELAXED);
	}
	bool dbg = dbg_nth && st.attach == dbg_nth;
	if (dbg) {
		dbg_pmap = pmap;
		kprintf("ydk_replay_dbg: %s pmap %p 先置き %u 件\n", name, pmap, n);
		for (uint32_t i = 0; i < n; i++) {
			kprintf("ydk_replay_dbg:   R %#llx\n", (unsigned long long)va[i]);
		}
	}
	uint8_t sh_cov[RP_CAP];
	if (n > 0) {
		ydk_shadow_covers_batch(pmap, va, n, sh_cov);
		uint32_t n_cov = 0;
		for (uint32_t i = 0; i < n; i++) {
			if (sh_cov[i]) {
				n_cov++;
			}
		}
		if (n_cov > 0) {
			/*
			 * 影が開く前 (最初のプロセス等) に記録された影カバー済み RO/RX 項目が RP_CAP を埋めたまま
			 * 次の probe まで残り、__DATA / __DATA_CONST の新規記録を弾くのを防ぐため名前の表から取り除く
			 */
			lck_mtx_lock(&ydk_replay_mtx);
			for (int idx = 0; idx < RP_NAMES; idx++) {
				if (names[idx].name[0] && strncmp(names[idx].name, name, sizeof(names[idx].name)) == 0) {
					uint32_t w = 0;
					for (uint32_t j = 0; j < names[idx].n; j++) {
						bool drop = false;
						for (uint32_t k = 0; k < n; k++) {
							if (sh_cov[k] && names[idx].va[j] == va[k]) {
								drop = true;
								break;
							}
						}
						if (!drop) {
							names[idx].va[w++] = names[idx].va[j];
						}
					}
					names[idx].n = w;
					break;
				}
			}
			lck_mtx_unlock(&ydk_replay_mtx);
		}
	}
	int dslot = ydk_replay_sync_begin(pmap);
	int use_pipe = rp_pipe >= 2 && dslot >= 0;
	int32_t pipe_upid = use_pipe ? ydk_replay_pipe_upid(pmap) : 0;
	if (pipe_upid <= 0) {
		use_pipe = 0;
	}
	struct ydk_umap_ent pbuf[16];
	uint32_t pnbuf = 0;
	int ppushed = 0;
	uint64_t done[RP_CAP + 3];
	uint32_t ndone = 0;
	for (uint32_t i = 0; i < n; i++) {
		uint64_t a = va[i] & ~(uint64_t)PAGE_MASK, fl = va[i] & PAGE_MASK;
		if (a < RP_LO || a >= RP_HI || ydk_sr_kind(a) < 0) {
			continue;
		}
		if (sh_cov[i]) {
			__atomic_fetch_add(&st.skipped, 1, __ATOMIC_RELAXED);
			continue;
		}
		if (mapped_enough(pmap, a, fl)) {
			__atomic_fetch_add(&st.skipped, 1, __ATOMIC_RELAXED);
			continue;
		}
		vm_prot_t prot = VM_PROT_READ | ((fl & RP_W) ? VM_PROT_WRITE : 0) | ((fl & RP_X) ? VM_PROT_EXECUTE : 0);
		if (vm_fault(map, a, prot, FALSE, VM_KERN_MEMORY_NONE, THREAD_UNINT, NULL, 0) == KERN_SUCCESS) {
			__atomic_fetch_add(&st.pages, 1, __ATOMIC_RELAXED);
			if (use_pipe) {
				ydk_replay_pipe_add(pmap, pipe_upid, a, pbuf, &pnbuf, 4, &ppushed);
			} else if (ndone < RP_CAP) {
				done[ndone++] = a;
			}
		} else {
			__atomic_fetch_add(&st.failed, 1, __ATOMIC_RELAXED);
		}
	}
	/* commpage (0x7fffffe00000) も同じ一括同期に乗せる (12-14) */
	if (!mapped_enough(pmap, 0x00007FFFFFE00000ull, 0) &&
	    vm_fault(map, 0x00007FFFFFE00000ull, VM_PROT_READ, FALSE, VM_KERN_MEMORY_NONE, THREAD_UNINT, NULL, 0) == KERN_SUCCESS) {
		if (use_pipe) {
			ydk_replay_pipe_add(pmap, pipe_upid, 0x00007FFFFFE00000ull, pbuf, &pnbuf, 16, &ppushed);
		} else {
			done[ndone++] = 0x00007FFFFFE00000ull;
		}
	}
	if (use_pipe) {
		ydk_replay_pipe_finish(dslot, pmap, pipe_upid, pbuf, pnbuf, ppushed, 1);
	} else {
		ydk_replay_sync_flush_ex(dslot, pmap, done, ndone, 1);
	}
}

/* --- ファイルのページ (ydk_srreplay_file=1) --- */

static bool
fent_same(const struct fp_ent *a, const struct fp_ent *b)
{
	return a->vp == b->vp && a->vid == b->vid && a->npg == b->npg &&
	       (a->rel & ~(uint64_t)PAGE_MASK) == (b->rel & ~(uint64_t)PAGE_MASK);
}

/* 錠の中で: スロットの記録を名前の表に入れ、スロットを空ける (commit_locked と同じ形) */
static void
fcommit_locked(struct fp_slot *s)
{
	__atomic_store_n(&s->closed, 1, __ATOMIC_SEQ_CST);
	uint32_t n = __atomic_load_n(&s->n, __ATOMIC_SEQ_CST);
	if (n > FP_CAP) {
		n = FP_CAP;
	}
	if (n > 0 || !s->merge) {
		struct fp_name *e = NULL, *old = &fnames[0];
		for (int i = 0; i < RP_NAMES; i++) {
			if (fnames[i].name[0] && strncmp(fnames[i].name, s->name, sizeof(fnames[i].name)) == 0) {
				e = &fnames[i];
				break;
			}
			if (fnames[i].used < old->used) {
				old = &fnames[i];
			}
		}
		if (e == NULL) {
			e = old;
			strlcpy(e->name, s->name, sizeof(e->name));
			e->n = 0;
			e->runs = 1;
			e->pb = (struct rp_probe_st){0, 0};
		}
		uint32_t m = s->merge ? e->n : 0;
		for (uint32_t i = 0; i < n; i++) {
			const struct fp_ent *r = &s->ent[i];
			if (r->vp == 0) {
				continue; /* まだ書かれていない (記録の途中で閉じた) */
			}
			uint32_t j = 0;
			while (j < m && !fent_same(&e->ent[j], r)) {
				j++;
			}
			if (j < m) {
				e->ent[j].rel |= r->rel & PAGE_MASK;
			} else if (m < FP_CAP) {
				e->ent[m++] = *r;
			}
		}
		if (!s->merge) {
			probe_done(e->runs, &e->pb, e->n, m, FP_CAP);
		}
		e->n = m;
		e->used = ++fname_clock;
		st.fcommits++;
	}
	__atomic_store_n(&s->pmap, NULL, __ATOMIC_RELEASE);
}

static void
freap_locked(uint64_t now)
{
	for (int i = 0; i < RP_SLOTS; i++) {
		if (fslots[i].pmap != NULL && now - fslots[i].t0 > rec_abs) {
			fcommit_locked(&fslots[i]);
		}
	}
}

/*
 * 記録した位置を、今の地図のファイルの領域に照らして先に解く。領域は task_find_region_details (オプション 0: offset
 * から後ろの、ファイルを写した最初の領域) で頭から順に並べる
 */
static void
file_replay(task_t task, vm_map_t map, const struct fp_ent *pl, uint32_t n, bool dbg)
{
	pmap_t pmap = vm_map_pmap(map);
	uint8_t hit[FP_CAP];
	memset(hit, 0, sizeof(hit));
	extern int ydk_execband_pa(uint64_t pa);
	int dslot = ydk_replay_sync_begin(pmap);
	uint64_t done[FP_CAP + 514];
	uint32_t ndone = 0;
	uint64_t off = 0;
	for (int r = 0; r < FP_REGIONS; r++) {
		uintptr_t vp = 0;
		uint32_t vid = 0;
		bool sh = false;
		uint64_t start = 0, len = 0;
		if (!task_find_region_details(task, off, 0, &vp, &vid, &sh, &start, &len) || vp == 0 || len == 0 ||
		    start + len <= off) {
			break;
		}
		uint32_t npg = (uint32_t)(len >> PAGE_SHIFT);
		if (dbg) {
			kprintf("ydk_replay_dbg:   領域 %#llx +%#llx vp %#lx vid %u\n", (unsigned long long)start,
			    (unsigned long long)len, (unsigned long)vp, vid);
		}
		uint32_t reg_hits = 0;
		for (uint32_t i = 0; i < n; i++) {
			if (pl[i].vp != (uint64_t)vp || pl[i].vid != vid) {
				continue;
			}
			bool is_bss = (pl[i].npg == (npg | FP_BSS_BIT));
			if (!is_bss && pl[i].npg != npg) {
				continue;
			}
			uint64_t rel = pl[i].rel & ~(uint64_t)PAGE_MASK, fl = pl[i].rel & PAGE_MASK;
			if (!is_bss ? (rel >= len) : (rel >= 0x400000ull || start + rel >= RP_LO)) {
				continue;
			}
			hit[i] = 1;
			if (!is_bss) {
				reg_hits++;
			}
			uint64_t a = start + rel;
			if (mapped_enough(pmap, a, fl)) {
				__atomic_fetch_add(&st.fskipped, 1, __ATOMIC_RELAXED);
				continue;
			}
			vm_prot_t prot = VM_PROT_READ | ((fl & RP_W) ? VM_PROT_WRITE : 0) | ((fl & RP_X) ? VM_PROT_EXECUTE : 0);
			if (is_bss && !vm_map_check_protection(map, a, a + PAGE_SIZE, prot, VM_SANITIZE_CALLER_USERACC)) {
				continue;
			}
			kern_return_t kr = vm_fault(map, a, prot, FALSE, VM_KERN_MEMORY_NONE, THREAD_UNINT, NULL, 0);
			if (kr != KERN_SUCCESS && prot != VM_PROT_READ) {
				/* 書けない時もある (dyld が後で mach_vm_protect で書けるようにするページ): 読みだけでも置く */
				kr = vm_fault(map, a, VM_PROT_READ, FALSE, VM_KERN_MEMORY_NONE, THREAD_UNINT, NULL, 0);
				if (kr == KERN_SUCCESS) {
					__atomic_fetch_add(&st.fretry, 1, __ATOMIC_RELAXED);
				}
			}
			if (kr == KERN_SUCCESS) {
				__atomic_fetch_add(&st.fpages, 1, __ATOMIC_RELAXED);
				if (ndone < FP_CAP + 511) {
					done[ndone++] = a;
				}
			} else {
				__atomic_fetch_add(&st.ffailed, 1, __ATOMIC_RELAXED);
			}
		}
		/*
		 * eband 連続物理ファイル補完 (12-14): 読み取り専用領域内の 64KB 境界塊で 2 枚以上が eband 上に
		 * 物理連続で入っていれば残りのページも先に解いて 64KB/大ビュー 1 発で map & munmap させる
		 */
		if (reg_hits >= 2 && len >= 0x10000ull && start < 0x7FF800000000ull) {
			uint64_t c0 = (start + 0xffffull) & ~0xffffull;
			for (uint64_t blk = c0; blk + 0x10000ull <= start + len && blk + 0x10000ull <= 0x7FF800000000ull;
			    blk += 0x10000ull) {
				pd_entry_t *pde = pmap_pde(pmap, blk);
				if (pde == NULL || !(*pde & INTEL_PTE_VALID) || (*pde & INTEL_PTE_PS)) {
					continue;
				}
				pt_entry_t *pt = pmap_pte(pmap, blk);
				if (pt == NULL) {
					continue;
				}
				uint32_t cnt = 0;
				uint64_t diff = 0, nx = 0;
				int ok = 1;
				for (uint32_t pi = 0; pi < 16; pi++) {
					pt_entry_t v = pt[pi];
					if (!(v & INTEL_PTE_VALID)) {
						continue;
					}
					if (v & INTEL_PTE_WRITE) {
						ok = 0;
						break;
					}
					uint64_t pa = pte_to_pa(v);
					if (!ydk_execband_pa(pa)) {
						ok = 0;
						break;
					}
					uint64_t va = blk + (uint64_t)pi * PAGE_SIZE;
					if (cnt == 0) {
						diff = pa - va;
						nx = v & INTEL_PTE_NX;
					} else if (pa - va != diff || (v & INTEL_PTE_NX) != nx) {
						ok = 0;
						break;
					}
					cnt++;
				}
				if (!ok || cnt < 2 || cnt == 16) {
					continue;
				}
				vm_prot_t cprot = VM_PROT_READ | (!nx ? VM_PROT_EXECUTE : 0);
				for (uint32_t pi = 0; pi < 16; pi++) {
					if (pt[pi] & INTEL_PTE_VALID) {
						continue;
					}
					uint64_t va = blk + (uint64_t)pi * PAGE_SIZE;
					if (vm_fault(map, va, cprot, FALSE, VM_KERN_MEMORY_NONE, THREAD_UNINT, NULL, 0) == KERN_SUCCESS) {
						if (ndone < FP_CAP + 511) {
							done[ndone++] = va;
						}
					}
				}
			}
		}
		off = start + len;
	}
	uint64_t un = 0;
	for (uint32_t i = 0; i < n; i++) {
		un += !hit[i];
	}
	__atomic_fetch_add(&st.funmatched, un, __ATOMIC_RELAXED);
	/* commpage (0x7fffffe00000) は全プロセスが初めに必ず読むので先に置く (12-14) */
	if (!mapped_enough(pmap, 0x00007FFFFFE00000ull, 0) &&
	    vm_fault(map, 0x00007FFFFFE00000ull, VM_PROT_READ, FALSE, VM_KERN_MEMORY_NONE, THREAD_UNINT, NULL, 0) == KERN_SUCCESS) {
		done[ndone++] = 0x00007FFFFFE00000ull;
	}
	if (ydk_a64_fast_on() && ydk_a64_self()) {
		static const uint64_t a64_cp[2] = { 0x0000000FFFFFC000ull, 0x0000000FFFFF4000ull };
		for (int ci = 0; ci < 2; ci++) {
			if (!mapped_enough(pmap, a64_cp[ci], 0) &&
			    vm_fault(map, a64_cp[ci], VM_PROT_READ, FALSE, VM_KERN_MEMORY_NONE, THREAD_UNINT, NULL, 0) == KERN_SUCCESS) {
				done[ndone++] = a64_cp[ci];
			}
		}
	}
	ydk_replay_sync_flush_ex(dslot, pmap, done, ndone, 0);
}

/* exec したプロセスの初めての走り: ファイルのページの記録を始め、前の同じ名前の記録を先に解く */
static void
file_exec(task_t task)
{
	vm_map_t map = task->map;
	pmap_t pmap = vm_map_pmap(map);
	char name[17] = "";
	proc_selfname(name, sizeof(name));
	if (name[0] == 0) {
		return;
	}
	uint64_t now = mach_absolute_time();
	/* exec 直後の Mach-O 先頭イメージ (本体と /usr/lib/dyld) を控え、無名 BSS も相対位置で記録・再生する (12-14) */
	struct fp_img imgs[4];
	uint32_t nimgs = 0;
	uint64_t ioff = 0;
	for (int r = 0; r < 16 && nimgs < 4; r++) {
		uintptr_t ivp = 0;
		uint32_t ivid = 0;
		bool ish = false;
		uint64_t ist = 0, ilen = 0;
		if (!task_find_region_details(task, ioff, 0, &ivp, &ivid, &ish, &ist, &ilen) || ivp == 0 || ilen == 0 ||
		    ist >= RP_LO || ist + ilen <= ioff) {
			break;
		}
		bool dup = false;
		for (uint32_t k = 0; k < nimgs; k++) {
			if (imgs[k].vp == (uint64_t)ivp && imgs[k].vid == ivid) {
				dup = true;
				break;
			}
		}
		if (!dup) {
			imgs[nimgs].vp = (uint64_t)ivp;
			imgs[nimgs].start = ist;
			imgs[nimgs].vid = ivid;
			imgs[nimgs].npg = (uint32_t)(ilen >> PAGE_SHIFT);
			nimgs++;
		}
		ioff = ist + ilen;
	}
	struct fp_ent *pl = kalloc_data(FP_CAP * sizeof(struct fp_ent), Z_WAITOK);
	uint32_t n = 0, merge = 0;
	lck_mtx_lock(&ydk_replay_mtx);
	st.fexec++;
	freap_locked(now);
	if (pl != NULL) {
		for (int i = 0; i < RP_NAMES; i++) {
			if (fnames[i].name[0] && strncmp(fnames[i].name, name, sizeof(fnames[i].name)) == 0) {
				fnames[i].used = ++fname_clock;
				if (!probe_due(&fnames[i].runs, &fnames[i].pb)) {
					n = fnames[i].n;
					memcpy(pl, fnames[i].ent, n * sizeof(struct fp_ent));
					merge = 1;
				} else {
					st.fprobes++;
				}
				break;
			}
		}
	}
	struct fp_slot *s = NULL;
	for (int i = 0; i < RP_SLOTS; i++) {
		if (fslots[i].pmap == pmap) {
			fcommit_locked(&fslots[i]);
		}
	}
	for (int i = 0; i < RP_SLOTS; i++) {
		if (fslots[i].pmap == NULL) {
			s = &fslots[i];
			break;
		}
	}
	if (s != NULL) {
		strlcpy(s->name, name, sizeof(s->name));
		s->t0 = now;
		s->merge = merge;
		s->closed = 0;
		s->nimgs = nimgs;
		if (nimgs > 0) {
			memcpy(s->imgs, imgs, nimgs * sizeof(imgs[0]));
		}
		memset(s->ent, 0, sizeof(s->ent));
		s->n = 0;
		__atomic_store_n(&s->pmap, pmap, __ATOMIC_RELEASE);
	} else {
		st.fnoslot++;
	}
	bool dbg = dbg_nth && st.fexec == dbg_nth;
	lck_mtx_unlock(&ydk_replay_mtx);
	if (pl == NULL) {
		return;
	}
	if (n > 0) {
		__atomic_fetch_add(&st.fhit, 1, __ATOMIC_RELAXED);
	}
	if (dbg) {
		kprintf("ydk_replay_dbg: %s pmap %p ファイルの先置き %u 件\n", name, pmap, n);
	}
	if (n > 0) {
		file_replay(task, map, pl, n, dbg);
	}
	kfree_data(pl, FP_CAP * sizeof(struct fp_ent));
}

/* --- fork の子 (ydk_srreplay_fork=1) --- */

/* 錠の中で: fork の子のスロットの記録を (親の pid、名前) の表に入れ、スロットを空ける (commit_locked と同じ形) */
static void
kcommit_locked(struct kp_slot *s)
{
	__atomic_store_n(&s->closed, 1, __ATOMIC_SEQ_CST);
	uint32_t n = __atomic_load_n(&s->n, __ATOMIC_SEQ_CST);
	if (n > RP_CAP) {
		n = RP_CAP;
	}
	if (n > 0 || !s->merge) {
		struct kp_name *e = NULL, *old = &knames[0];
		for (int i = 0; i < RP_NAMES; i++) {
			if (knames[i].name[0] && knames[i].ppid == s->ppid &&
			    strncmp(knames[i].name, s->name, sizeof(knames[i].name)) == 0) {
				e = &knames[i];
				break;
			}
			if (knames[i].used < old->used) {
				old = &knames[i];
			}
		}
		if (e == NULL) {
			e = old;
			strlcpy(e->name, s->name, sizeof(e->name));
			e->ppid = s->ppid;
			e->n = 0;
			e->runs = 1;
			e->pb = (struct rp_probe_st){0, 0};
		}
		uint32_t m = s->merge ? e->n : 0;
		for (uint32_t i = 0; i < n; i++) {
			if (s->va[i] == 0) {
				continue;
			}
			uint64_t pg = s->va[i] & ~(uint64_t)PAGE_MASK;
			uint32_t j = 0;
			while (j < m && (e->va[j] & ~(uint64_t)PAGE_MASK) != pg) {
				j++;
			}
			if (j < m) {
				e->va[j] |= s->va[i] & PAGE_MASK;
			} else if (m < RP_CAP) {
				e->va[m++] = s->va[i];
			}
		}
		if (!s->merge) {
			probe_done(e->runs, &e->pb, e->n, m, RP_CAP);
		}
		e->n = m;
		e->used = ++kname_clock;
		st.kcommits++;
	}
	__atomic_store_n(&s->pmap, NULL, __ATOMIC_RELEASE);
}

static void
kreap_locked(uint64_t now)
{
	for (int i = 0; i < RP_SLOTS; i++) {
		if (kslots[i].pmap != NULL && now - kslots[i].t0 > rec_abs) {
			kcommit_locked(&kslots[i]);
		}
	}
}

/* exec していない地図 (fork の子) の初めての走り: 記録を始め、前の同じ (親の pid、名前) の子の記録を先に解く */
static void
fork_start(task_t task, int32_t ppid)
{
	vm_map_t map = task->map;
	pmap_t pmap = vm_map_pmap(map);
	char name[17] = "";
	proc_selfname(name, sizeof(name));
	if (name[0] == 0 || ppid <= 0) {
		return;
	}
	uint64_t now = mach_absolute_time();
	uint64_t va[RP_CAP];
	uint32_t n = 0, merge = 0;
	lck_mtx_lock(&ydk_replay_mtx);
	st.kfork++;
	kreap_locked(now);
	for (int i = 0; i < RP_NAMES; i++) {
		if (knames[i].name[0] && knames[i].ppid == ppid && strncmp(knames[i].name, name, sizeof(knames[i].name)) == 0) {
			knames[i].used = ++kname_clock;
			if (!probe_due(&knames[i].runs, &knames[i].pb)) {
				n = knames[i].n;
				memcpy(va, knames[i].va, n * sizeof(uint64_t));
				merge = 1;
			} else {
				st.kprobes++;
			}
			break;
		}
	}
	struct kp_slot *s = NULL;
	for (int i = 0; i < RP_SLOTS; i++) {
		if (kslots[i].pmap == pmap) {
			kcommit_locked(&kslots[i]);
		}
	}
	for (int i = 0; i < RP_SLOTS; i++) {
		if (kslots[i].pmap == NULL) {
			s = &kslots[i];
			break;
		}
	}
	if (s != NULL) {
		strlcpy(s->name, name, sizeof(s->name));
		s->ppid = ppid;
		s->t0 = now;
		s->merge = merge;
		s->closed = 0;
		memset(s->va, 0, sizeof(s->va));
		s->n = 0;
		__atomic_store_n(&s->pmap, pmap, __ATOMIC_RELEASE);
	} else {
		st.knoslot++;
	}
	lck_mtx_unlock(&ydk_replay_mtx);
	if (n > 0) {
		__atomic_fetch_add(&st.khit, 1, __ATOMIC_RELAXED);
	}
	/* 昇順に並べて、vm_map_ilk_lock_shared の走査を同じ地図の項目で 1 回にまとめる */
	for (uint32_t i = 1; i < n; i++) {
		uint64_t v = va[i];
		uint32_t j = i;
		while (j > 0 && va[j - 1] > v) {
			va[j] = va[j - 1];
			j--;
		}
		va[j] = v;
	}
	uint8_t sh_cov[RP_CAP];
	if (n > 0) {
		ydk_shadow_covers_batch(pmap, va, n, sh_cov);
	}
	int dslot = ydk_replay_sync_begin(pmap);
	int use_pipe = rp_pipe >= 1 && dslot >= 0;
	int32_t pipe_upid = use_pipe ? ydk_replay_pipe_upid(pmap) : 0;
	if (pipe_upid <= 0) {
		use_pipe = 0;
	}
	struct ydk_umap_ent pbuf[16];
	uint32_t pnbuf = 0;
	int ppushed = 0;
	uint64_t done[RP_CAP + 3];
	uint32_t ndone = 0;
	ydk_tl_note('j', n, 0); /* 調べの時系列: vm_fault の前 (tlfork.py の X → j → k → x) */
	uint64_t vme_lo = 0, vme_hi = 0;
	int vme_shfile = 0;
	for (uint32_t i = 0; i < n; i++) {
		uint64_t a = va[i] & ~(uint64_t)PAGE_MASK, fl = va[i] & PAGE_MASK;
		if (a == 0 || a >= RP_HI || sh_cov[i]) {
			if (a != 0 && a < RP_HI && sh_cov[i]) {
				__atomic_fetch_add(&st.kskipped, 1, __ATOMIC_RELAXED);
			}
			continue;
		}
		if ((fl & RP_W) && a < RP_LO) {
			if (a < vme_lo || a >= vme_hi) {
				/* 親から受け継いだ共有ファイル (MAP_SHARED) を書かない子で汚さないようエントリ単位で確認 */
				vm_map_entry_t ent = VM_MAP_ENTRY_NULL;
				vme_lo = vme_hi = 0;
				vme_shfile = 0;
				vm_map_ilk_lock_shared(map);
				if (vm_map_lookup_or_next(map, (vm_map_address_t)a, &ent) && !ent->is_sub_map) {
					vme_lo = ent->vme_start;
					vme_hi = ent->vme_end;
					vm_object_t o = VME_OBJECT(ent);
					if (o != VM_OBJECT_NULL && !o->internal && !ent->needs_copy) {
						vme_shfile = 1;
					}
				}
				vm_map_ilk_unlock_shared(map);
			}
			if (vme_shfile) {
				fl &= ~RP_W;
			}
		}
		if (mapped_enough(pmap, a, fl)) {
			__atomic_fetch_add(&st.kskipped, 1, __ATOMIC_RELAXED);
			continue;
		}
		vm_prot_t prot = VM_PROT_READ | ((fl & RP_W) ? VM_PROT_WRITE : 0) | ((fl & RP_X) ? VM_PROT_EXECUTE : 0);
		kern_return_t kr = vm_fault(map, a, prot, FALSE, VM_KERN_MEMORY_NONE, THREAD_UNINT, NULL, 0);
		if (kr != KERN_SUCCESS && prot != VM_PROT_READ) {
			kr = vm_fault(map, a, VM_PROT_READ, FALSE, VM_KERN_MEMORY_NONE, THREAD_UNINT, NULL, 0);
		}
		if (kr == KERN_SUCCESS) {
			__atomic_fetch_add(&st.kpages, 1, __ATOMIC_RELAXED);
			if (use_pipe) {
				ydk_replay_pipe_add(pmap, pipe_upid, a, pbuf, &pnbuf, 4, &ppushed);
			}
			if (ndone < RP_CAP) {
				done[ndone++] = a;
			}
		} else {
			__atomic_fetch_add(&st.kfailed, 1, __ATOMIC_RELAXED);
		}
	}
	/* fork の子も commpage (0x7fffffe00000) を必ず読むので先に置く (12-14) */
	if (!mapped_enough(pmap, 0x00007FFFFFE00000ull, 0) &&
	    vm_fault(map, 0x00007FFFFFE00000ull, VM_PROT_READ, FALSE, VM_KERN_MEMORY_NONE, THREAD_UNINT, NULL, 0) == KERN_SUCCESS) {
		if (use_pipe) {
			ydk_replay_pipe_add(pmap, pipe_upid, 0x00007FFFFFE00000ull, pbuf, &pnbuf, 16, &ppushed);
		}
		done[ndone++] = 0x00007FFFFFE00000ull;
	}
	if (ydk_a64_fast_on() && ydk_a64_self()) {
		static const uint64_t a64_cp[2] = { 0x0000000FFFFFC000ull, 0x0000000FFFFF4000ull };
		for (int ci = 0; ci < 2; ci++) {
			if (!mapped_enough(pmap, a64_cp[ci], 0) &&
			    vm_fault(map, a64_cp[ci], VM_PROT_READ, FALSE, VM_KERN_MEMORY_NONE, THREAD_UNINT, NULL, 0) == KERN_SUCCESS) {
				if (use_pipe) {
					ydk_replay_pipe_add(pmap, pipe_upid, a64_cp[ci], pbuf, &pnbuf, 16, &ppushed);
				}
				done[ndone++] = a64_cp[ci];
			}
		}
	}
	/*
	 * 調べの時系列: vm_fault を終えてホストへまとめて置く前。b = 書きで解いたページ << 32 | 64KB の塊の数
	 * (物理ページを続けて取り 64KB のビューで置けば MapViewOfFile3 がどれだけ減るかの見積もり。調べの時だけ数える)
	 */
	uint64_t kinfo = 0;
	if (ydk_tl_active()) {
		uint32_t nw = 0, nblk = 0;
		for (uint32_t i = 0; i < n; i++) {
			if ((va[i] & RP_W) && (va[i] & ~(uint64_t)PAGE_MASK) < RP_HI) {
				nw++;
			}
		}
		for (uint32_t i = 0; i < ndone; i++) {
			uint32_t j = 0;
			while (j < i && (done[j] >> 16) != (done[i] >> 16)) {
				j++;
			}
			if (j == i) {
				nblk++;
			}
		}
		kinfo = ((uint64_t)nw << 32) | nblk;
	}
	ydk_tl_note('k', ndone, kinfo);
	if (use_pipe) {
		ydk_replay_pipe_finish(dslot, pmap, pipe_upid, pbuf, pnbuf, ppushed, 1);
	} else {
		ydk_replay_sync_flush_ex(dslot, pmap, done, ndone, 1);
	}
}

/* フォルトの道から: 記録中の fork の子のフォルト (番地を全部)。記録中の子なら 1 */
static int
kp_note(pmap_t pmap, uint64_t va, uint64_t err)
{
	for (int i = 0; i < RP_SLOTS; i++) {
		struct kp_slot *s = &kslots[i];
		if (__atomic_load_n(&s->pmap, __ATOMIC_ACQUIRE) != pmap) {
			continue;
		}
		if (__atomic_load_n(&s->closed, __ATOMIC_ACQUIRE)) {
			return 1;
		}
		uint64_t now = mach_absolute_time();
		uint32_t k = __atomic_fetch_add(&s->n, 1, __ATOMIC_RELAXED);
		if (k < RP_CAP && now - s->t0 <= rec_abs) {
			s->va[k] = (va & ~(uint64_t)PAGE_MASK) | ((err & 2) ? RP_W : 0) | ((err & 0x10) ? RP_X : 0);
			__atomic_fetch_add(&st.krecorded, 1, __ATOMIC_RELAXED);
			return 1;
		}
		lck_mtx_lock(&ydk_replay_mtx);
		if (s->pmap == pmap && !s->closed) {
			kcommit_locked(s);
		}
		lck_mtx_unlock(&ydk_replay_mtx);
		return 1;
	}
	return 0;
}

/*
 * user_ydk.c から: タスクの新しい地図が初めて走る時 (ydkproc を作った後。割り込みを許して)。exec したプロセスなら
 * ファイルのページ (ydk_srreplay_file=1)、exec していない地図 (fork の子) なら fork の子の先置き (ydk_srreplay_fork=1)
 */
void ydk_replay_exec(task_t task);
void
ydk_replay_exec(task_t task)
{
	if (!enabled() || (fp_on <= 0 && kp_on <= 0) || task != current_task() || task->map == VM_MAP_NULL) {
		return;
	}
	void *p = get_bsdtask_info(task);
	if (ydk_proc_did_exec(p)) {
		if (fp_on > 0) {
			file_exec(task);
		}
	} else if (kp_on > 0) {
		fork_start(task, ydk_proc_ppid(p));
	}
}

/* フォルトの道から: 記録中の exec したプロセスの、共有領域より下のファイルの領域へのフォルト */
static void
file_note(pmap_t pmap, uint64_t va, uint64_t err)
{
	for (int i = 0; i < RP_SLOTS; i++) {
		struct fp_slot *s = &fslots[i];
		if (__atomic_load_n(&s->pmap, __ATOMIC_ACQUIRE) != pmap) {
			continue;
		}
		if (__atomic_load_n(&s->closed, __ATOMIC_ACQUIRE)) {
			return;
		}
		uint64_t now = mach_absolute_time();
		if (__atomic_load_n(&s->n, __ATOMIC_RELAXED) >= FP_CAP || now - s->t0 > rec_abs) {
			lck_mtx_lock(&ydk_replay_mtx);
			if (s->pmap == pmap && !s->closed) {
				fcommit_locked(s);
			}
			lck_mtx_unlock(&ydk_replay_mtx);
			return;
		}
		uintptr_t vp = 0;
		uint32_t vid = 0;
		bool sh = false;
		uint64_t start = 0, len = 0;
		/* AT_OFFSET: va を含む領域だけ (vnode の参照は取らない) */
		if (!task_find_region_details(current_task(), va, 1, &vp, &vid, &sh, &start, &len) || vp == 0 || len == 0) {
			/* exec 時の本体 / dyld に付随する無名 BSS (tag 0, 先頭から 4MB 以内) も相対位置で覚える (12-14) */
			uint64_t pg = va & ~(uint64_t)PAGE_MASK;
			int bi = -1;
			for (uint32_t j = 0; j < s->nimgs; j++) {
				if (pg >= s->imgs[j].start && pg < s->imgs[j].start + 0x400000ull) {
					if (bi < 0 || s->imgs[j].start > s->imgs[bi].start) {
						bi = (int)j;
					}
				}
			}
			if (bi >= 0) {
				bool is_tag0_anon = false;
				vm_map_t map = current_map();
				vm_map_entry_t ent = VM_MAP_ENTRY_NULL;
				vm_map_ilk_lock_shared(map);
				if (vm_map_lookup_or_next(map, (vm_map_address_t)pg, &ent) && !ent->is_sub_map &&
				    ((int)VME_ALIAS(ent) & 0xff) == 0) {
					vm_object_t o = VME_OBJECT(ent);
					if (o == VM_OBJECT_NULL || o->internal) {
						is_tag0_anon = true;
					}
				}
				vm_map_ilk_unlock_shared(map);
				if (is_tag0_anon) {
					uint32_t k = __atomic_fetch_add(&s->n, 1, __ATOMIC_RELAXED);
					if (k < FP_CAP) {
						struct fp_ent r = {
							.vp = s->imgs[bi].vp,
							.rel = (pg - s->imgs[bi].start) | ((err & 2) ? RP_W : 0) | ((err & 0x10) ? RP_X : 0),
							.vid = s->imgs[bi].vid,
							.npg = s->imgs[bi].npg | FP_BSS_BIT,
						};
						s->ent[k] = r;
						__atomic_fetch_add(&st.frecorded, 1, __ATOMIC_RELAXED);
					}
					return;
				}
			}
			__atomic_fetch_add(&st.fanon, 1, __ATOMIC_RELAXED);
			return;
		}
		uint32_t k = __atomic_fetch_add(&s->n, 1, __ATOMIC_RELAXED);
		if (k < FP_CAP) {
			struct fp_ent r = {
				.vp = (uint64_t)vp,
				.rel = ((va & ~(uint64_t)PAGE_MASK) - start) | ((err & 2) ? RP_W : 0) | ((err & 0x10) ? RP_X : 0),
				.vid = vid,
				.npg = (uint32_t)(len >> PAGE_SHIFT),
			};
			s->ent[k] = r;
			__atomic_fetch_add(&st.frecorded, 1, __ATOMIC_RELAXED);
		}
		return;
	}
}

/*
 * ydk_pfkind=* (速さの記録。ランチャーの「速さの記録」が付ける。12-06): 全部のプロセスの名前ごとに、同じ 4 種類 × 読み / 書き /
 * 実行を数え、システム終了の時に多い順に出す (exp/stage3/perfname-top.py が読む)。ファイルか無名かは、task_find_region_details
 * (1 回 9 µs ほど) ではなく地図の項目の object で見分ける (内側の object は無名、外側はファイル)
 */
#define PFK_ALL 512
static struct {
	uint64_t key; /* 名前のハッシュ (0 は空き) */
	char name[17];
	uint64_t n[4][3];
} pfk_all[PFK_ALL];
static int pfk_star;

static int
pfk_kind_fast(uint64_t va)
{
	vm_map_t map = current_map();
	vm_map_entry_t e = VM_MAP_ENTRY_NULL;
	int kind = 3;
	vm_map_ilk_lock_shared(map);
	if (vm_map_lookup_or_next(map, (vm_map_address_t)va, &e) && !e->is_sub_map) {
		vm_object_t o = VME_OBJECT(e);
		/* 写したファイル: object が外側か、写しの影の後ろにファイルがある (needs_copy で中身はまだファイル) */
		if (o != VM_OBJECT_NULL && (!o->internal || (o->shadow != VM_OBJECT_NULL && !o->shadow->internal))) {
			kind = 2;
		}
	}
	vm_map_ilk_unlock_shared(map);
	return kind;
}

static void
pfk_all_note(int kind, int rwx)
{
	char name[17] = "";
	proc_selfname(name, sizeof(name));
	uint64_t h = 0xcbf29ce484222325ull;
	for (int i = 0; i < 16 && name[i]; i++) {
		h = (h ^ (uint8_t)name[i]) * 0x100000001b3ull;
	}
	h |= 1;
	for (uint32_t k = 0; k < PFK_ALL; k++) {
		uint32_t at = (uint32_t)((h >> 7) + k) & (PFK_ALL - 1);
		uint64_t cur = __atomic_load_n(&pfk_all[at].key, __ATOMIC_ACQUIRE);
		if (cur == 0) {
			uint64_t z = 0;
			if (__atomic_compare_exchange_n(&pfk_all[at].key, &z, h, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
				memcpy(pfk_all[at].name, name, sizeof(name));
				cur = h;
			} else {
				cur = z;
			}
		}
		if (cur == h) {
			__atomic_fetch_add(&pfk_all[at].n[kind][rwx], 1, __ATOMIC_RELAXED);
			return;
		}
	}
}

static void
pfk_all_dump(void)
{
	static const char *const kn[4] = {"共有キャッシュ", "共有領域のほか", "ファイル", "無名"};
	(void)kn;
	for (int shown = 0; shown < 40; shown++) {
		int best = -1;
		uint64_t bt = 0;
		for (int i = 0; i < PFK_ALL; i++) {
			if (pfk_all[i].key == 0 || pfk_all[i].key == 1) {
				continue;
			}
			uint64_t t = 0;
			for (int a = 0; a < 4; a++) {
				for (int b = 0; b < 3; b++) {
					t += pfk_all[i].n[a][b];
				}
			}
			if (t > bt) {
				bt = t;
				best = i;
			}
		}
		if (best < 0) {
			break;
		}
		uint64_t (*n)[3] = pfk_all[best].n;
		kprintf("ydk_pfkind_all: %s\t%llu/%llu/%llu\t%llu/%llu/%llu\t%llu/%llu/%llu\t%llu/%llu/%llu\n", pfk_all[best].name,
		    (unsigned long long)n[0][0], (unsigned long long)n[0][1], (unsigned long long)n[0][2], (unsigned long long)n[1][0],
		    (unsigned long long)n[1][1], (unsigned long long)n[1][2], (unsigned long long)n[2][0], (unsigned long long)n[2][1],
		    (unsigned long long)n[2][2], (unsigned long long)n[3][0], (unsigned long long)n[3][1], (unsigned long long)n[3][2]);
		pfk_all[best].key = 1; /* 出した印 (もう数えない時なので書き換えてよい) */
	}
}

/*
 * 調べ (起動の引数 ydk_pftag=<名前>。12-12): その名前の process の無名のメモリの fault を、地図の項目の VM の tag (VME_ALIAS。malloc の
 * nano / tiny / small、スタックなど) ごとに、読み / 書き × PTE なし / あり で数え、同じ 64KB の塊で初めての fault の数も数える (塊ごとに
 * まとめて置けば、回数がどれだけ減るかの見込み)。システム終了の時に出す
 */
extern int proc_selfpid(void);
static char pft_name[17];
static int pft_on = -1;
static uint64_t pft_n[256][5]; /* [tag][読み PTE なし、書き PTE なし、読み PTE あり、書き PTE あり、塊で初めて] */
#define PFT_SET (1u << 16)
static uint64_t pft_blk[PFT_SET]; /* 触った 64KB の塊 (番地 >> 16 | 1)。pid が変わったら消す */
static int pft_pid = -1;
static LCK_GRP_DECLARE(pft_grp, "ydk_pftag");
static LCK_SPIN_DECLARE(pft_lck, &pft_grp);

static void
pft_note(uint64_t va, uint64_t err)
{
	vm_map_t map = current_map();
	vm_map_entry_t e = VM_MAP_ENTRY_NULL;
	int tag = -1;
	vm_map_ilk_lock_shared(map);
	if (vm_map_lookup_or_next(map, (vm_map_address_t)va, &e) && !e->is_sub_map && e->vme_start <= va) {
		vm_object_t o = VME_OBJECT(e);
		if (!(o != VM_OBJECT_NULL && (!o->internal || (o->shadow != VM_OBJECT_NULL && !o->shadow->internal)))) {
			tag = (int)VME_ALIAS(e) & 0xff;
		}
	}
	vm_map_ilk_unlock_shared(map);
	if (tag < 0) {
		return;
	}
	int pid = proc_selfpid();
	uint64_t key = ((va >> 16) << 1) | 1;
	lck_spin_lock(&pft_lck);
	if (pid != pft_pid) {
		memset(pft_blk, 0, sizeof(pft_blk));
		pft_pid = pid;
	}
	pft_n[tag][((err & 2) ? 1 : 0) + ((err & 1) ? 2 : 0)]++;
	uint32_t h = (uint32_t)((key * 0x9E3779B97F4A7C15ull) >> 48);
	for (uint32_t k = 0; k < 64; k++) {
		uint64_t *s = &pft_blk[(h + k) & (PFT_SET - 1)];
		if (*s == key) {
			break;
		}
		if (*s == 0) {
			*s = key;
			pft_n[tag][4]++;
			break;
		}
	}
	lck_spin_unlock(&pft_lck);
}

static void
pft_dump(void)
{
	if (pft_on <= 0) {
		return;
	}
	kprintf("ydk_pftag: %s の無名のメモリの fault (tag: 読み PTE なし / 書き PTE なし / 読み PTE あり / 書き PTE あり、64KB の塊で初めて)\n", pft_name);
	for (int t = 0; t < 256; t++) {
		uint64_t s = pft_n[t][0] + pft_n[t][1] + pft_n[t][2] + pft_n[t][3];
		if (s) {
			kprintf("ydk_pftag:   tag %3d: %llu / %llu / %llu / %llu、塊 %llu\n", t, (unsigned long long)pft_n[t][0],
			    (unsigned long long)pft_n[t][1], (unsigned long long)pft_n[t][2], (unsigned long long)pft_n[t][3], (unsigned long long)pft_n[t][4]);
		}
	}
}

/* user_ydk.c のフォルトの道から (XNU に渡す前。影で済んだものは来ない) */
void ydk_replay_note(pmap_t pmap, uint64_t va, uint64_t err);
void
ydk_replay_note(pmap_t pmap, uint64_t va, uint64_t err)
{
	if (pft_on < 0) {
		pft_on = PE_parse_boot_argn("ydk_pftag", pft_name, sizeof(pft_name)) && pft_name[0] != 0;
	}
	if (pft_on > 0 && !(err & 0x10) && !(va >= RP_LO && va < RP_HI)) {
		char nm[17] = "";
		proc_selfname(nm, sizeof(nm));
		if (strncmp(nm, pft_name, sizeof(nm)) == 0) {
			pft_note(va, err);
		}
	}
	if (pfk_on < 0) {
		pfk_on = PE_parse_boot_argn("ydk_pfkind", pfk_name, sizeof(pfk_name)) && pfk_name[0] != 0;
	}
	if (pfk_on > 0 && pfk_name[0] == '*' && pfk_name[1] == 0) {
		pfk_star = 1;
		int kind = (va >= RP_LO && va < RP_HI) ? (ydk_sr_kind(va) >= 0 ? 0 : 1) : pfk_kind_fast(va);
		pfk_all_note(kind, (err & 0x10) ? 2 : (err & 2) ? 1 : 0);
	} else if (pfk_on > 0) {
		char name[17] = "";
		proc_selfname(name, sizeof(name));
		if (strncmp(name, pfk_name, sizeof(name)) == 0) {
			int kind;
			if (va >= RP_LO && va < RP_HI) {
				kind = ydk_sr_kind(va) >= 0 ? 0 : 1;
			} else {
				uintptr_t vp = 0;
				uint32_t vid = 0;
				bool sh = false;
				uint64_t start = 0, len = 0;
				kind = (task_find_region_details(current_task(), va, 1, &vp, &vid, &sh, &start, &len) && vp != 0 && len != 0) ? 2 : 3;
			}
			__atomic_fetch_add(&pfk_n[kind][(err & 0x10) ? 2 : (err & 2) ? 1 : 0], 1, __ATOMIC_RELAXED);
		}
	}
	if (kp_on > 0 && kp_note(pmap, va, err)) {
		return;
	}
	if (fp_on > 0 && va < RP_LO) {
		file_note(pmap, va, err);
		return;
	}
	if (rp_on <= 0 || va < RP_LO || va >= RP_HI || ydk_sr_kind(va) < 0) {
		return;
	}
	/* 既に影ビューで覆われる RO/RX ページを RP_CAP 枠に溜めて __DATA 記録を圧迫するのを防ぐ (12-14) */
	if (!(err & 2)) {
		extern bool ydk_shadow_covers(pmap_t pmap, uint64_t va, uint32_t need_prot);
		uint32_t need = YDK_PROT_READ | ((err & 0x10) ? YDK_PROT_EXEC : 0);
		if (ydk_shadow_covers(pmap, va & ~(uint64_t)PAGE_MASK, need)) {
			return;
		}
	}
	for (int i = 0; i < RP_SLOTS; i++) {
		struct rp_slot *s = &slots[i];
		if (__atomic_load_n(&s->pmap, __ATOMIC_ACQUIRE) != pmap) {
			continue;
		}
		if (__atomic_load_n(&s->closed, __ATOMIC_ACQUIRE)) {
			return;
		}
		uint64_t now = mach_absolute_time();
		if (pmap == dbg_pmap) {
			pt_entry_t *pte = pmap_pte(pmap, va & ~(uint64_t)PAGE_MASK);
			kprintf("ydk_replay_dbg:   F %#llx err %#llx pte %#llx\n", (unsigned long long)va, (unsigned long long)err,
			    (unsigned long long)(pte ? *pte : 0));
		}
		uint32_t k = __atomic_fetch_add(&s->n, 1, __ATOMIC_RELAXED);
		if (k < RP_CAP && now - s->t0 <= rec_abs) {
			s->va[k] = (va & ~(uint64_t)PAGE_MASK) | ((err & 2) ? RP_W : 0) | ((err & 0x10) ? RP_X : 0);
			__atomic_fetch_add(&st.recorded, 1, __ATOMIC_RELAXED);
			return;
		}
		/* いっぱいか 2 秒を過ぎた: 入れて空ける */
		lck_mtx_lock(&ydk_replay_mtx);
		if (s->pmap == pmap && !s->closed) {
			if (k >= RP_CAP || now - s->t0 > rec_abs) {
				commit_locked(s);
			}
		}
		lck_mtx_unlock(&ydk_replay_mtx);
		return;
	}
}

/* shadow_ydk.c の ydk_pmap_terminating から (地図を壊し始めた) */
void ydk_replay_pmap_gone(pmap_t pmap);
void
ydk_replay_pmap_gone(pmap_t pmap)
{
	extern void ydk_a64_replay_gone(pmap_t pmap);
	ydk_a64_replay_gone(pmap);
	if (rp_on <= 0) {
		return;
	}
	for (int i = 0; kp_on > 0 && i < RP_SLOTS; i++) {
		if (__atomic_load_n(&kslots[i].pmap, __ATOMIC_ACQUIRE) == pmap) {
			lck_mtx_lock(&ydk_replay_mtx);
			if (kslots[i].pmap == pmap) {
				kcommit_locked(&kslots[i]);
			}
			lck_mtx_unlock(&ydk_replay_mtx);
			break;
		}
	}
	for (int i = 0; fp_on > 0 && i < RP_SLOTS; i++) {
		if (__atomic_load_n(&fslots[i].pmap, __ATOMIC_ACQUIRE) == pmap) {
			lck_mtx_lock(&ydk_replay_mtx);
			if (fslots[i].pmap == pmap) {
				fcommit_locked(&fslots[i]);
			}
			lck_mtx_unlock(&ydk_replay_mtx);
			break;
		}
	}
	for (int i = 0; i < RP_SLOTS; i++) {
		if (__atomic_load_n(&slots[i].pmap, __ATOMIC_ACQUIRE) == pmap) {
			lck_mtx_lock(&ydk_replay_mtx);
			if (slots[i].pmap == pmap) {
				commit_locked(&slots[i]);
			}
			lck_mtx_unlock(&ydk_replay_mtx);
			return;
		}
	}
}

/* user_ydk.c から (pid 1 の exit の時) */
void ydk_replay_dump(void);
void
ydk_replay_dump(void)
{
	extern void ydk_a64_replay_dump(void);
	ydk_a64_replay_dump();
	{
		extern void ydk_shadow_prof_save(void);
		ydk_shadow_prof_save(); /* 名前ごとの単位の表を残す (shadow_ydk.c) */
	}
	pft_dump(); /* ydk_pftag=<名前> の時だけ */
	if (pfk_star) {
		pfk_all_dump();
	} else if (pfk_on > 0) {
		static const char *const kn[4] = {"共有キャッシュ", "共有領域のほか", "ファイル", "無名"};
		for (int i = 0; i < 4; i++) {
			kprintf("ydk_pfkind: %s %s: 読み %llu、書き %llu、実行 %llu\n", pfk_name, kn[i], (unsigned long long)pfk_n[i][0],
			    (unsigned long long)pfk_n[i][1], (unsigned long long)pfk_n[i][2]);
		}
		kprintf("ydk_pfkind: %s 書きの並び: 続きでない %llu、2 枚目 %llu、3 枚目から %llu。続きが 0 か 1 の回のうち、前のページが"
		    "置いてある %llu、次のページが置いてある %llu、両方 %llu\n", pfk_name, (unsigned long long)pfk_seq[0],
		    (unsigned long long)pfk_seq[1], (unsigned long long)pfk_seq[2], (unsigned long long)pfk_prev,
		    (unsigned long long)pfk_next, (unsigned long long)pfk_both);
	}
	if (rp_on <= 0) {
		return;
	}
	kprintf("ydk_replay: つないだ %llu、記録が当たった %llu、先に解いた %llu 枚 (置いてあって飛ばした %llu、失敗 %llu)、"
	    "記録した %llu、表に入れた %llu、スロットが無かった %llu、確かめの回 %llu\n",
	    (unsigned long long)st.attach, (unsigned long long)st.hit, (unsigned long long)st.pages,
	    (unsigned long long)st.skipped, (unsigned long long)st.failed, (unsigned long long)st.recorded,
	    (unsigned long long)st.commits, (unsigned long long)st.noslot, (unsigned long long)st.probes);
	if (fp_on > 0) {
		kprintf("ydk_replay: ファイル: exec の後 %llu、記録が当たった %llu、先に解いた %llu 枚 (読みでやり直した %llu。置いてあって"
		    "飛ばした %llu、失敗 %llu)、領域に合わなかった記録 %llu、記録した %llu、ファイルでないフォルト %llu、表に入れた %llu、"
		    "スロットが無かった %llu、確かめの回 %llu\n",
		    (unsigned long long)st.fexec, (unsigned long long)st.fhit, (unsigned long long)st.fpages,
		    (unsigned long long)st.fretry, (unsigned long long)st.fskipped, (unsigned long long)st.ffailed,
		    (unsigned long long)st.funmatched, (unsigned long long)st.frecorded, (unsigned long long)st.fanon,
		    (unsigned long long)st.fcommits, (unsigned long long)st.fnoslot, (unsigned long long)st.fprobes);
	}
	if (kp_on > 0) {
		kprintf("ydk_replay: fork の子: 来た %llu、記録が当たった %llu、先に解いた %llu 枚 (置いてあって飛ばした %llu、失敗 %llu)、"
		    "記録した %llu、表に入れた %llu、スロットが無かった %llu、確かめの回 %llu\n",
		    (unsigned long long)st.kfork, (unsigned long long)st.khit, (unsigned long long)st.kpages,
		    (unsigned long long)st.kskipped, (unsigned long long)st.kfailed, (unsigned long long)st.krecorded,
		    (unsigned long long)st.kcommits, (unsigned long long)st.knoslot, (unsigned long long)st.kprobes);
	}
}
