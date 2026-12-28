/*
 * SPDX-License-Identifier: MIT
 *
 * yadokari-xnu の arch 層: arm64 の kext を x86_64 の XNU で動かす (internal/design/arm64.md の「arm64 だけの kext」、段 K1)。
 *
 * tools/a64kext.py が arm64e の kext を x86_64 の外枠 (MH_OBJECT) に包む。外枠の中身は arm64 の image、ポインタの直しの表、
 * 取り込む記号の x86_64 の欄 (kxld が埋める)、kmod_info と x86_64 の入口 4 つ。入口はここへ、その kext の記述 (desc) を添えて来る:
 *   ydk_a64k_init (C++ の初期化。OSRuntimeInitializeCPP から、start の前)、ydk_a64k_start、ydk_a64k_stop、ydk_a64k_fini
 * arm64 のコードはインタプリタ (a64k_interp.c) で動かす。pc が arm64 の image の外へ出たら、その番地を x86_64 の関数として呼ぶ:
 * - 引数: x0〜x5 を rdi〜r9、x6 と x7 をスタックの 1、2 語目、arm64 のスタックの 8 語をその後に。戻り値は rax を x0、rdx を x1
 * - 可変長の関数 (IOLog など。名前の表で見分ける): Apple の arm64 は可変長の部分を全部スタックに積む。決まった引数の後に、
 *   arm64 のスタックの語を並べて渡す。va_list を受ける関数 (IOLogv など) には、x86_64 の va_list を作って渡す
 *   (gp_offset 48 と fp_offset 176 で全部をスタックの側から読ませ、そこを arm64 の va_list の番地にする)
 * - 見ていないこと: 構造体を返す関数 (arm64 は x8、x86_64 は隠れた第 1 引数)、浮動小数点の引数、bool を返す関数の上位ビット
 * ydk_a64=1 の時だけ受け付ける (そうでなければ start が失敗し、kext は読み込まれない)
 */
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <mach/kern_return.h>
#include <kern/kalloc.h>
#include <kern/locks.h>
#include <kern/debug.h>
#include <kern/cpu_data.h>
#include <i386/machine_routines.h>
#include <i386/tsc.h>
#include <pexpert/pexpert.h>
#include <i386/pmap.h>
#include <i386/pmap_internal.h>
#include <ydk_xnu/window.h>
#include "../a64/a64.h"

extern void kprintf(const char *fmt, ...) __printflike(1, 2);
extern bool ydk_a64_on(void);
extern int ydk_a64_fast_on(void);
extern void ydk_pmap_sync(pmap_t pmap, vm_map_offset_t start, vm_map_offset_t end);

#define A64K_MAGIC 0x4B343641u /* 'A64K' */
#define A64K_VERSION 2u
#define A64K_FIX_REBASE 0u
#define A64K_FIX_BIND 1u
#define A64K_FIX_BIND_ALT 2u
#define A64K_NONE (~0ull)
#define A64K_RET 4ull           /* arm64 から戻る印 (lr に置く。arm64 のコードにも x86_64 のコードにも無い番地) */
#define A64K_STACK (64u * 1024)
#define A64K_IMAGES 32
/*
 * ポインタ → 整数。案 A のパス (WinPass) はポインタを整数にすると本物の形 (上位 20 ビットが 1) にするので、窓の形 (ホストの番地) に
 * そろえる。arm64 のコードが見る値 (インタプリタの番地) と、x86_64 のコードが読む vtable のポインタは、どちらも窓の形でなければならない
 */
#define A64K_VA(p) ydk_host_addr((uint64_t)(uintptr_t)(p))

/* tools/a64kext.py の外枠の __DATA,__data の記述と同じ並び (192 バイト) */
struct a64k_desc {
	uint32_t magic, version;
	uint64_t img, img_size;
	uint64_t *imp;
	const char *names;
	const struct a64k_fix *fix;
	const uint64_t *ent; /* 初期化 (ninit 個)、後始末 (nterm 個) の image の中の位置 */
	uint32_t nimp, nfix, ninit, nterm, unres, vt_size;
	uint64_t start, stop;
	uint64_t state; /* 0 まだ、1 動く、2 断った */
	uint64_t rt[2];
	const uint8_t *vt; /* C++ の vtable の表 (tools/a64kext.py の build_vt)。C の kext では NULL */
	char name[64];
};
_Static_assert(sizeof(struct a64k_desc) == 192, "a64k_desc");

/*
 * 先に訳した x86_64 のコード (tools/a64kaot.py。desc のすぐ後ろに置く。無い外枠では、そこは image の前のページの余りの 0)。
 * run は c->pc から、訳した所を出るか訳せない命令に来るまで動かして、c->pc を次に置いて戻る。起動の引数 ydk_a64k_aot=0 で使わない
 */
struct a64k_aot_ops {
	enum a64_stop (*simd)(struct a64_cpu *c, uint32_t i);
	void (*bad_addr)(uint64_t va);
};
typedef void (*a64k_aot_run)(struct a64_cpu *c, uint64_t img, const struct a64k_aot_ops *o);
struct a64k_aot {
	uint64_t magic, run, size;
};
#define A64K_AOT_MAGIC 0x31544F414B343641ull

struct a64k_fix {
	uint32_t off, kind, idx, pad;
	int64_t val;
};

/* 読み込んだ arm64 の image の範囲。pc がこの中なら arm64 のコード */
static struct {
	uint64_t lo, hi;
	struct a64k_desc *d;
	a64k_aot_run aot;
} a64k_imgs[A64K_IMAGES];
/* ホスト (ydkd-xnu) が読む同じ範囲 ([lo, hi) の組)。この中の実行のフォルトだけをカーネルに渡す (trap_ydk.c が入口へ回す) */
__attribute__((visibility("default"), used)) volatile uint64_t ydk_a64k_ranges[2 * A64K_IMAGES];
static LCK_GRP_DECLARE(a64k_grp, "ydk_a64k");
static LCK_MTX_DECLARE(a64k_mtx, &a64k_grp);

/* 可変長の関数と、va_list を受ける関数 (取り込む記号の名前で見分ける) */
static const struct {
	const char *name;
	int8_t fixed;  /* 可変長なら決まった引数の数 */
	int8_t valist; /* va_list を受けるなら、その引数の位置 */
} a64k_known[] = {
	{"_IOLog", 1, -1}, {"_printf", 1, -1}, {"_kprintf", 1, -1}, {"_snprintf", 3, -1}, {"_scnprintf", 3, -1},
	{"_sprintf", 2, -1}, {"_panic", 1, -1}, {"_sscanf", 2, -1}, {"__os_log_internal", 4, -1}, {"_sbuf_printf", 2, -1},
	{"_IOLogv", -1, 1}, {"_vprintf", -1, 1}, {"_vsnprintf", -1, 3}, {"_vscnprintf", -1, 3}, {"_os_log_with_args", -1, 3},
};
/*
 * x86_64 の関数ごとの呼び方 (番地で引く表。開番地法)。flags: ビット 0 = this を返す (C++ のコンストラクタとデストラクタ)、
 * ビット 4〜7 = 戻り値の渡し方 (tools/a64kext.py の RET_KIND: 1 u8、2 s8、3 u16、4 s16、5 構造体を隠れたポインタで、6 浮動小数点)
 */
#define A64K_RK_U8 1
#define A64K_RK_S8 2
#define A64K_RK_U16 3
#define A64K_RK_S16 4
#define A64K_RK_SRET 5
#define A64K_RK_FP 6
#define A64K_CALLS 16384
static struct a64k_call {
	uint64_t fn;
	int8_t fixed, valist;
	uint8_t flags;
} a64k_calls[A64K_CALLS];
static int a64k_ncalls;

static struct a64k_call *
a64k_call_find(uint64_t fn, bool add)
{
	uint64_t h = (fn >> 2) * 0x9E3779B97F4A7C15ull;
	for (uint32_t i = 0; i < A64K_CALLS; i++) {
		struct a64k_call *e = &a64k_calls[(h + i) & (A64K_CALLS - 1)];
		if (e->fn == fn)
			return e;
		if (e->fn == 0) {
			if (!add || a64k_ncalls >= A64K_CALLS * 3 / 4)
				return NULL;
			e->fixed = e->valist = -1;
			e->flags = 0;
			__atomic_store_n(&e->fn, fn, __ATOMIC_RELEASE);
			a64k_ncalls++;
			return e;
		}
	}
	return NULL;
}

/* 錠を持って呼ぶ。fixed と valist は -1 なら変えない。flags は足す */
static void
a64k_call_set(uint64_t fn, int fixed, int valist, unsigned flags)
{
	if (fn == 0)
		return;
	struct a64k_call *e = a64k_call_find(fn, true);
	if (e == NULL)
		return;
	if (fixed >= 0)
		e->fixed = (int8_t)fixed;
	if (valist >= 0)
		e->valist = (int8_t)valist;
	e->flags |= (uint8_t)flags;
}
static bool
a64k_in_arm(uint64_t pc, struct a64k_desc **dp)
{
	for (int i = 0; i < A64K_IMAGES; i++) {
		if (pc >= a64k_imgs[i].lo && pc < a64k_imgs[i].hi) {
			if (dp)
				*dp = a64k_imgs[i].d;
			return true;
		}
	}
	return false;
}

/* pc を先に訳したもので動かす。1 命令も進まなければ false (呼ぶ側がインタプリタで 1 命令解く) */
void a64k_bad_addr(uint64_t va);
static bool
a64k_aot_go(struct a64_cpu *c)
{
	static struct a64k_aot_ops ops;
	uint64_t pc = c->pc;
	for (int i = 0; i < A64K_IMAGES; i++) {
		if (pc < a64k_imgs[i].lo || pc >= a64k_imgs[i].hi)
			continue;
		if (a64k_imgs[i].aot == NULL)
			return false;
		ops.simd = a64_simd;
		ops.bad_addr = a64k_bad_addr;
		a64k_imgs[i].aot(c, a64k_imgs[i].lo, &ops);
		return c->pc != pc;
	}
	return false;
}

static const char *
a64k_import_name(const struct a64k_desc *d, uint32_t idx)
{
	const char *p = d->names;
	for (uint32_t i = 0; i < idx; i++)
		p += strlen(p) + 1;
	return p;
}

/* x86_64 の va_list の 1 要素 (System V の __va_list_tag) */
struct a64k_valist {
	uint32_t gp_offset, fp_offset;
	void *overflow_arg_area, *reg_save_area;
};

typedef __uint128_t (*a64k_xfn)(uint64_t, ...);

/* arm64 から x86_64 の関数 fn を呼ぶ */
static void
a64k_call_x86(struct a64_cpu *c, uint64_t fn)
{
	const struct a64k_call *e = a64k_call_find(fn, false);
	int fixed = e ? e->fixed : -1, valist = e ? e->valist : -1, retthis = e ? (e->flags & 1) : 0, rk = e ? e->flags >> 4 : 0;
	if (rk == A64K_RK_FP)
		panic("ydk_a64k: 浮動小数点を返す x86_64 の関数 %#llx を arm64 から呼んだ (まだ扱えない)", fn);	const uint64_t *s = (const uint64_t *)(uintptr_t)c->sp;
	uint64_t a[16];
	if (fixed >= 0) {
		for (int i = 0; i < 16; i++)
			a[i] = i < fixed ? c->x[i] : s[i - fixed];
	} else if (rk == A64K_RK_SRET) {
		/* 構造体を隠れたポインタで返す: arm64 は x8、x86_64 は第 1 引数 (ほかの引数は 1 つずつずれる) */
		a[0] = c->x[8];
		for (int i = 1; i < 16; i++)
			a[i] = i < 9 ? c->x[i - 1] : s[i - 9];
	} else {
		for (int i = 0; i < 16; i++)
			a[i] = i < 8 ? c->x[i] : s[i - 8];
	}
	struct a64k_valist va;
	if (valist >= 0) {
		va.gp_offset = 48;  /* 汎用のレジスタの分は使い切った */
		va.fp_offset = 176; /* 浮動小数点の分も */
		va.overflow_arg_area = (void *)(uintptr_t)a[valist];
		va.reg_save_area = NULL;
		a[valist] = A64K_VA(&va);
	}
	__uint128_t r = ((a64k_xfn)(uintptr_t)fn)(a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7], a[8], a[9], a[10], a[11],
	    a[12], a[13], a[14], a[15]);
	/* arm64 の Apple の ABI では、コンストラクタとデストラクタ (C1/C2/D1/D2) は this を返す。x86_64 のものは返さない */
	uint64_t r0 = (uint64_t)r;
	/* arm64 の呼ぶ側は、狭い戻り値が 32 ビットまで広がっていると思う。x86_64 の呼ばれた側は下のバイトしか決めない */
	switch (rk) {
	case A64K_RK_U8: r0 = (uint8_t)r0; break;
	case A64K_RK_S8: r0 = (uint32_t)(int32_t)(int8_t)r0; break;
	case A64K_RK_U16: r0 = (uint16_t)r0; break;
	case A64K_RK_S16: r0 = (uint32_t)(int32_t)(int16_t)r0; break;
	case A64K_RK_SRET: r0 = c->x[8]; break;
	}
	c->x[0] = retthis ? a[0] : r0;
	c->x[1] = (uint64_t)(r >> 64);
}

static void
a64k_stopped(struct a64_cpu *c, enum a64_stop r)
{
	struct a64k_desc *d = NULL;
	(void)a64k_in_arm(c->pc, &d);
	kprintf("ydk_a64k: %s の arm64 のコードが止まった (理由 %d、pc %#llx = image+%#llx、命令 %#x、lr %#llx、sp %#llx)\n",
	    d ? d->name : "?", (int)r, c->pc, d ? c->pc - d->img : 0ull, c->insn, c->x[30], c->sp);
}

static uint64_t a64k_pac(struct a64_cpu *c, unsigned op, uint64_t v, uint64_t mod);

/* CPU ごとの、いま動かしている arm64 の状態 (0 の近くに触った時に名指しする) */
static struct a64_cpu *a64k_cur[64];
/* 割り込みの中などで使う arm64 のスタックの控え (確保できない所のため。読み込みの時に作る) */
#define A64K_POOL 32
#define A64K_POOL_WAIT 24 /* ydk_a64_fast=1: 通常呼び出しも 0..23 を使い回し、24..31 の 8 枠を割り込み用に残す */
#define A64K_RUNSZ (sizeof(struct a64_cpu) + A64K_STACK)
static uint8_t *a64k_pool[A64K_POOL];
static uint32_t a64k_pool_used;
/*
 * 解けなかった取り込み (x86_64 のカーネルにも依存の kext にも無い記号) には、記号ごとに別の「無い印」の番地を結ぶ:
 * 4 GB + (image の番号 << 16) + 取り込みの番号 * 4。呼ばれたり読み書きされたりしたら、その記号の名前を言って止める
 */
#define A64K_MISS_BASE 0x100000000ull
#define A64K_MISS_END 0x101000000ull
static const char *a64k_import_name(const struct a64k_desc *d, uint32_t idx);
static void
a64k_missing(uint64_t va, const char *how)
{
	unsigned slot = (unsigned)((va - A64K_MISS_BASE) >> 16) & 0xff, idx = (unsigned)((va - A64K_MISS_BASE) & 0xffff) / 4;
	struct a64k_desc *d = slot < A64K_IMAGES ? a64k_imgs[slot].d : NULL;
	panic("ydk_a64k: %s の arm64 のコードが、解けなかった記号 %s を%s", d ? d->name : "?",
	    d && idx < d->nimp ? a64k_import_name(d, idx) : "?", how);
}

void a64k_bad_addr(uint64_t va);
void
a64k_bad_addr(uint64_t va)
{
	if (va >= A64K_MISS_BASE && va < A64K_MISS_END)
		a64k_missing(va, "読み書きした");
	struct a64_cpu *c = a64k_cur[cpu_number() & 63];
	struct a64k_desc *d = NULL;
	if (c != NULL)
		(void)a64k_in_arm(c->pc, &d);
	panic("ydk_a64k: arm64 のコードが番地 %#llx に触った (%s の image+%#llx、命令 %#x、lr %#llx、x0 %#llx x1 %#llx x8 %#llx)", va,
	    d ? d->name : "?", c && d ? c->pc - d->img : 0ull, c ? c->insn : 0u, c ? c->x[30] : 0ull, c ? c->x[0] : 0ull,
	    c ? c->x[1] : 0ull, c ? c->x[8] : 0ull);
}

/*
 * 測り (起動の引数 ydk_a64k_stat=1 の時だけ): x86_64 から呼ばれた arm64 の関数ごとに、回数、解いた命令、かかった時間 (TSC)、
 * うち x86_64 の関数へ出ていた時間。kern.ydk_a64k_stat (a64k_sysctl_ydk.c) で読むと、多い順に出して 0 に戻す
 */
#define A64K_STATS 128
static struct a64k_stat {
	uint64_t pc, n, insn, tsc, xn, xtsc;
} a64k_stats[A64K_STATS];
static int a64k_stat_on = -1;
/* ydk_a64k_stat=2: 解いた命令の場所ごとの数も (最初に読み込んだ image を 64 バイトずつ) */
#define A64K_HOT (0x200000 / 64)
static uint32_t a64k_hot[A64K_HOT];
static inline uint64_t
a64k_tsc(void)
{
	uint32_t lo, hi;
	__asm__ volatile ("rdtsc" : "=a" (lo), "=d" (hi));
	return ((uint64_t)hi << 32) | lo;
}
static void
a64k_stat_add(uint64_t pc, uint64_t insn, uint64_t tsc, uint64_t xn, uint64_t xtsc)
{
	for (uint32_t i = 0, h = (uint32_t)(pc >> 2) * 0x9E3779B1u >> 25; i < A64K_STATS; i++) {
		struct a64k_stat *s = &a64k_stats[(h + i) % A64K_STATS];
		uint64_t old = 0;
		if (s->pc != pc && !__atomic_compare_exchange_n(&s->pc, &old, pc, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED) && old != pc)
			continue;
		__atomic_fetch_add(&s->n, 1, __ATOMIC_RELAXED);
		__atomic_fetch_add(&s->insn, insn, __ATOMIC_RELAXED);
		__atomic_fetch_add(&s->tsc, tsc, __ATOMIC_RELAXED);
		__atomic_fetch_add(&s->xn, xn, __ATOMIC_RELAXED);
		__atomic_fetch_add(&s->xtsc, xtsc, __ATOMIC_RELAXED);
		return;
	}
}
int ydk_a64k_stat_dump(void);
int
ydk_a64k_stat_dump(void)
{
	uint64_t mhz = tscFreq / 1000000, tn = 0, ti = 0, tt = 0, tx = 0;
	if (a64k_stat_on <= 0 || mhz == 0)
		return 0;
	for (int k = 0; a64k_stat_on == 2 && k < 40; k++) {
		uint32_t m = 0;
		for (uint32_t i = 1; i < A64K_HOT; i++)
			m = a64k_hot[i] > a64k_hot[m] ? i : m;
		if (a64k_hot[m] == 0)
			break;
		kprintf("ydk_a64k_hot: image+%#x %u\n", m * 64, a64k_hot[m]);
		a64k_hot[m] = 0;
	}
	memset(a64k_hot, 0, sizeof a64k_hot);
	for (int k = 0; k < A64K_STATS; k++) {
		struct a64k_stat *b = NULL;
		for (int i = 0; i < A64K_STATS; i++) {
			if (a64k_stats[i].n != 0 && (b == NULL || a64k_stats[i].tsc > b->tsc))
				b = &a64k_stats[i];
		}
		if (b == NULL)
			break;
		struct a64k_desc *d = NULL;
		(void)a64k_in_arm(b->pc, &d);
		if (k < 24)
			kprintf("ydk_a64k_stat: image+%#llx 回数 %llu、1 回あたり 命令 %llu、%llu ns (うち x86_64 の関数 %llu 回 %llu ns)\n",
			    d ? b->pc - d->img : b->pc, b->n, b->insn / b->n, b->tsc * 1000 / mhz / b->n, b->xn / b->n, b->xtsc * 1000 / mhz / b->n);
		tn += b->n, ti += b->insn, tt += b->tsc, tx += b->xtsc;
		b->n = b->insn = b->tsc = b->xn = b->xtsc = 0;
	}
	kprintf("ydk_a64k_stat: 合計 回数 %llu、命令 %llu、%llu us (うち x86_64 の関数 %llu us)\n", tn, ti, tt / mhz, tx / mhz);
	return 1;
}

/*
 * x86_64 から arm64 の関数 pc を呼ぶ。引数は args (x0〜x7 に) と、stk (9 番目からの引数。arm64 のスタックの頭に並べる)。
 * 戻り値は x0 と x1。止まったら false
 */
static bool
a64k_run2(uint64_t pc, const uint64_t *args, int nargs, const uint64_t *stk, int nstk, uint64_t *ret, uint64_t *ret1)
{
	size_t sz = A64K_RUNSZ;
	if (a64k_stat_on < 0) {
		int v = 0;
		a64k_stat_on = PE_parse_boot_argn("ydk_a64k_stat", &v, sizeof(v)) && v > 0 ? v : 0;
	}
	const int stat = a64k_stat_on;
	uint64_t t0 = stat ? a64k_tsc() : 0, ninsn = 0, xn = 0, xtsc = 0;
	/*
	 * 割り込みの中や先取りを止めた所 (割り込みの filter、タイマーなどのコールバック) からも来る。そこでは確保できないので、
	 * 読み込みの時に用意した控えから取る
	 */
	bool wait = ml_get_interrupts_enabled() && get_preemption_level() == 0;
	int slot = -1;
	uint8_t *mem = NULL;
	/* 先に訳したコードなら、作業の場所の用意のほうが高くつく: 控えを使い回し、確保する時も arm64 のスタックは 0 にしない */
	bool aot = false;
	for (int i = 0; i < A64K_IMAGES && !aot; i++)
		aot = pc >= a64k_imgs[i].lo && pc < a64k_imgs[i].hi && a64k_imgs[i].aot != NULL;
	int fast = aot || ydk_a64_fast_on();
	if (!wait || fast) {
		int lim = wait ? A64K_POOL_WAIT : A64K_POOL;
		for (int i = 0; i < lim && mem == NULL; i++) {
			uint32_t old = __atomic_load_n(&a64k_pool_used, __ATOMIC_RELAXED);
			if ((old & (1u << i)) == 0 && a64k_pool[i] != NULL &&
			    __atomic_compare_exchange_n(&a64k_pool_used, &old, old | (1u << i), false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
				slot = i;
				mem = a64k_pool[i];
				memset(mem, 0, sizeof(struct a64_cpu));
			}
		}
	}
	if (mem == NULL && wait) {
		mem = kalloc_data(sz, fast ? Z_WAITOK : (Z_WAITOK | Z_ZERO));
		if (mem != NULL && fast)
			memset(mem, 0, sizeof(struct a64_cpu));
	}
	if (mem == NULL) {
		kprintf("ydk_a64k: arm64 のスタックを取れない (%s)\n", wait ? "待って" : "待たずに。控えが全部使われている");
		return false;
	}
	struct a64_cpu *prev = a64k_cur[cpu_number() & 63];
	struct a64_cpu *c = (struct a64_cpu *)(void *)mem;
	a64_init(c);
	c->pac_hook = a64k_pac;
	/* 上に 256 バイト空ける: x86_64 を呼ぶ時、arm64 のスタックの 8〜16 語を引数として読む */
	c->sp = (A64K_VA((mem + sz)) - 256) & ~15ull;
	for (int i = 0; i < nargs && i < 8; i++)
		c->x[i] = args[i];
	if (nstk > 0) {
		c->sp -= ((uint64_t)nstk * 8 + 15) & ~15ull;
		memcpy((void *)(uintptr_t)c->sp, stk, (size_t)nstk * 8);
	}
	c->x[30] = A64K_RET;
	c->pc = pc;
	bool ok = true;
	for (;;) {
		if (c->pc == A64K_RET)
			break;
		if (c->pc < 0x10000) {
			struct a64k_desc *ld = NULL;
			(void)a64k_in_arm(c->x[30], &ld);
			panic("ydk_a64k: arm64 のコードが番地 %#llx を呼んだ (lr %#llx = %s の image+%#llx)", c->pc, c->x[30], ld ? ld->name : "?",
			    ld ? c->x[30] - ld->img : 0ull);
		}
		if (c->pc >= A64K_MISS_BASE && c->pc < A64K_MISS_END)
			a64k_missing(c->pc, "呼んだ");
		if (!a64k_in_arm(c->pc, NULL)) {
			uint64_t fn = c->pc;
			uint64_t x0 = stat ? a64k_tsc() : 0;
			a64k_call_x86(c, fn);
			if (stat)
				xn++, xtsc += a64k_tsc() - x0;
			c->pc = c->x[30];
			continue;
		}
		a64k_cur[cpu_number() & 63] = c;
		if (stat != 2 && a64k_aot_go(c)) /* 数えるのはインタプリタで解いた命令だけになる */
			continue;
		ninsn++;
		if (__builtin_expect(stat == 2, 0) && a64k_imgs[0].lo <= c->pc && c->pc - a64k_imgs[0].lo < A64K_HOT * 64)
			a64k_hot[(c->pc - a64k_imgs[0].lo) / 64]++;
		enum a64_stop r = a64_step(c);
		if (r != A64_OK) {
			a64k_stopped(c, r);
			ok = false;
			break;
		}
	}
	*ret = c->x[0];
	if (ret1)
		*ret1 = c->x[1];
	a64k_cur[cpu_number() & 63] = prev;
	if (slot >= 0)
		__atomic_fetch_and(&a64k_pool_used, ~(1u << slot), __ATOMIC_RELEASE);
	else
		kfree_data(mem, sz);
	if (stat)
		a64k_stat_add(pc, ninsn, a64k_tsc() - t0, xn, xtsc);
	return ok;
}

static bool
a64k_run(uint64_t pc, const uint64_t *args, int nargs, uint64_t *ret)
{
	return a64k_run2(pc, args, nargs, NULL, 0, ret, NULL);
}

bool ydk_a64k_is_arm(uint64_t pc);
bool
ydk_a64k_is_arm(uint64_t pc)
{
	return a64k_in_arm(pc, NULL);
}

/*
 * macOS 27 (26C62+) の IOMobileFramebuffer.framework は IOMFBSwapRec が 0x830 バイトに拡張されている
 * (0x98 の先に +0x40、0x2cc の先に +0x20、0x51e の先に +0x10 バイト挿入)。macOS 26 の
 * IOMobileGraphicsFamily.kext (0x588 バイト前提) と組み合わせる時、IOMobileFramebufferUserClient::externalMethod
 * (selector=5, structureInputSize=0x830) 入口で 0x588 バイト形へ変換し、戻り時に元のポインタ・長さを復元する。
 */
static void
a64k_iomfb27_swap_convert(uint8_t dst[0x588], const uint8_t *src)
{
	memset(dst, 0, 0x588);
	memcpy(dst + 0x000, src + 0x000, 0x098);
	memcpy(dst + 0x098, src + 0x0d8, 0x234);
	memcpy(dst + 0x2cc, src + 0x32c, 0x252);
	memcpy(dst + 0x51e, src + 0x58e, 0x06a);
}

/*
 * x86_64 から arm64 の関数への入口 (trap_ydk.c が、実行のフォルトから回す)。呼ばれた時のままのレジスタとスタックで来る:
 * rdi〜r9 が引数の 1〜6、[rsp] が戻り先、[rsp+8] から 7 番目からの引数、r11 が呼ばれた arm64 の番地
 */
__attribute__((used)) __uint128_t a64k_from_x86(const uint64_t *regs, const uint64_t *stk, uint64_t target);
__attribute__((used)) __uint128_t
a64k_from_x86(const uint64_t *regs, const uint64_t *stk, uint64_t target)
{
	uint64_t a[8] = {regs[0], regs[1], regs[2], regs[3], regs[4], regs[5], stk[0], stk[1]}, r0 = 0, r1 = 0;
	struct a64k_desc *d = NULL;
	(void)a64k_in_arm(target, &d);
	if (d != NULL && d->rt[1] < 8) {
		d->rt[1]++;
		kprintf("ydk_a64k: x86_64 から %s の image+%#llx を呼んだ\n", d->name, target - d->img);
	}
	extern bool ydk_ios_on(void);
	if (ydk_ios_on() && d != NULL && strcmp(d->name, "ai.aneesiqbal.ReimsGraphics") == 0 &&
	    target - d->img == 0x177e4 && a[3] == 1) {
		static int rgfx_t1_logged;
		if (rgfx_t1_logged < 8) {
			rgfx_t1_logged++;
			kprintf("ydk_ios: RgfxAccelerator::newUserClient type 1 -> 5 (IOGPUDevice)\n");
		}
		a[3] = 5;
	}
	uint8_t *iomfb_args = NULL;
	uint64_t orig_in_ptr = 0;
	uint32_t orig_in_sz = 0;
	uint8_t swap26[0x588];
	if (d != NULL && a[1] == 5 && strcmp(d->name, "com.apple.iokit.IOMobileGraphicsFamily") == 0) {
		uint64_t ap = ydk_host_addr(a[2]);
		if (YDK_KADDR_IN_HOST_KERNEL(ap)) {
			uint8_t *p = (uint8_t *)(uintptr_t)ap;
			uint32_t ver = 0, sel = 0, sz = 0;
			uint64_t sp = 0;
			memcpy(&ver, p + 0x00, 4);
			memcpy(&sel, p + 0x04, 4);
			memcpy(&sp, p + 0x30, 8);
			memcpy(&sz, p + 0x38, 4);
			uint64_t shp = ydk_host_addr(sp);
			if (ver == 2 && sel == 5 && sz == 0x830 && YDK_KADDR_IN_HOST_KERNEL(shp)) {
				static int logged;
				if (!logged) {
					logged = 1;
					kprintf("ydk_a64k: IOMFBSwapRec 27→26 変換 (0x830→0x588) を有効化\n");
				}
				a64k_iomfb27_swap_convert(swap26, (const uint8_t *)(uintptr_t)shp);
				iomfb_args = p;
				orig_in_ptr = sp;
				orig_in_sz = sz;
				uint64_t new_ptr = A64K_VA(swap26);
				uint32_t new_sz = 0x588;
				memcpy(p + 0x30, &new_ptr, 8);
				memcpy(p + 0x38, &new_sz, 4);
			}
		}
	}
	/* 9 番目からの引数 (x86_64 の 7 番目から 2 つは x6、x7 にした)。何個あるかは分からないので 8 語を写す */
	int ok = a64k_run2(target, a, 8, stk + 2, 8, &r0, &r1);
	if (iomfb_args != NULL) {
		memcpy(iomfb_args + 0x30, &orig_in_ptr, 8);
		memcpy(iomfb_args + 0x38, &orig_in_sz, 4);
	}
	if (!ok)
		panic("ydk_a64k: x86_64 から呼んだ arm64 の関数 %#llx が止まった", target);
	return ((__uint128_t)r1 << 64) | r0;
}

__attribute__((naked, used)) void ydk_a64k_x86_entry(void);
__attribute__((naked, used)) void
ydk_a64k_x86_entry(void)
{
	__asm__ volatile (
                "pushq %rbp\n\t"
                "movq %rsp, %rbp\n\t"
                "subq $48, %rsp\n\t"
                "movq %rdi, 0(%rsp)\n\t"
                "movq %rsi, 8(%rsp)\n\t"
                "movq %rdx, 16(%rsp)\n\t"
                "movq %rcx, 24(%rsp)\n\t"
                "movq %r8, 32(%rsp)\n\t"
                "movq %r9, 40(%rsp)\n\t"
                "movq %rsp, %rdi\n\t"
                "leaq 16(%rbp), %rsi\n\t"
                "movq %r11, %rdx\n\t"
                "callq _a64k_from_x86\n\t"
                "leave\n\t"
                "retq\n\t");
}

/*
 * 直通の入口: x86_64 が何度も呼ぶ arm64 の関数 (MAC のフック) を、実行のフォルト (1 回 1〜2 µs) を通らずに呼べるようにする。
 * カーネルの中に決まった数の小さな入口を並べておき、番号で行き先の表を引いて ydk_a64k_x86_entry へ飛ぶ
 */
#define A64K_THUNKS 1024
__attribute__((used)) uint64_t a64k_thunk_to[A64K_THUNKS];
static uint32_t a64k_nthunk;
extern char a64k_thunks[];
__asm__ (".text\n\t.p2align 4\n\t.globl _a64k_thunks\n_a64k_thunks:\n\t.set Lydk_thunk_i, 0\n\t.rept 1024\n\t.p2align 4, 0xcc\n\t"
    "movl $Lydk_thunk_i, %r11d\n\tjmp _a64k_thunk_go\n\t.set Lydk_thunk_i, Lydk_thunk_i + 1\n\t.endr\n\t"
    ".p2align 4\n\t.globl _a64k_thunk_go\n_a64k_thunk_go:\n\tleaq _a64k_thunk_to(%rip), %r10\n\t"
    "movq (%r10,%r11,8), %r11\n\tjmp _ydk_a64k_x86_entry\n\t");

/* arm64 の関数 fn の直通の入口。もう無ければ fn のまま (フォルトで入る) */
static uint64_t
a64k_thunk(uint64_t fn)
{
	uint32_t n = __atomic_load_n(&a64k_nthunk, __ATOMIC_RELAXED);
	for (uint32_t i = 0; i < n && i < A64K_THUNKS; i++) {
		if (a64k_thunk_to[i] == fn)
			return A64K_VA(a64k_thunks) + 16ull * i;
	}
	n = __atomic_fetch_add(&a64k_nthunk, 1, __ATOMIC_RELAXED);
	if (n >= A64K_THUNKS)
		return fn;
	a64k_thunk_to[n] = fn;
	return A64K_VA(a64k_thunks) + 16ull * n;
}

/* arm64 の関数なら直通の入口、違えばそのまま。登録の関数は a64k_sysctl_ydk.c (BSD の見出しが要る) */
uint64_t ydk_a64k_thunk_for(uint64_t fn);
uint64_t
ydk_a64k_thunk_for(uint64_t fn)
{
	return fn != 0 && a64k_in_arm(fn, NULL) ? a64k_thunk(fn) : fn;
}
extern int ydk_a64k_mac_policy_register(void *mpc, void *handlep, void *xd);

/*
 * ---------- C++ の vtable (段 K3) ----------
 * arm64 と x86_64 では vtable の並びが違う (OSMetaClassBase の予約の枠が arm64 で 4 つ多い、x86_64 だけで使う枠がある、など)。
 * メモリの中のオブジェクトはいつも x86_64 の並びの vtable を持つ (x86_64 のカーネルが仮想関数を呼べるように)。arm64 のコードが
 * vtable のポインタを書く (PACDA) / 読む (AUTDA) 所で取り替える。Apple の arm64e の kext は、vtable のポインタをオブジェクトの番地と
 * 0xcda1 で署名するので、その区別の値の時だけ見る:
 * - PACDA: kext のクラスの arm64 の vtable → その x86_64 の並びの写し
 * - AUTDA: kext のクラスの写し → arm64 の vtable。カーネルのクラスの x86_64 の vtable → arm64 の並びの写し (表に無いクラスは、
 *   metaclass を親へたどって表にあるクラスの並びで作る)
 * 並びの対応は tools/a64kext.py が KDK の arm64e のカーネルと xnu.dylib の vtable から作り、外枠に入れて渡す
 */
#define A64K_VT_DISC 0xcda1ull
#define A64K_KC_MAX 512
#define A64K_KX_MAX 256
#define A64K_DYN_MAX 512

struct a64k_vt_hdr {
	uint32_t magic, nkc, nkx, getmeta, strs, flags; /* flags: 取り込む関数ごとの印 (1 = this を返す) の位置 */
};
struct a64k_vt_kc {
	uint32_t key;
	int32_t imp;
	uint32_t narm, map, rk; /* rk: arm64 の枠ごとの戻り値の渡し方 (A64K_RK_*。1 バイトずつ) */
};
struct a64k_vt_kx {
	uint32_t vt_off, kc, n, recipe, narm, name, names; /* names: arm64 の枠の名前の並び (別の kext の道具が親を探すのに使う) */
};

/* カーネルのクラス: x86_64 の本物の vtable と、それを arm64 の並びにした写し (どの kext からも同じものを使う) */
static struct a64k_kc {
	char key[64];    /* マングルしたクラスの名前 (9IOService) */
	uint64_t x86vt;  /* 番地点 (__ZTV の 16 バイト後) */
	uint64_t *armsh; /* 写し (先頭の 2 語を含む) */
	int16_t *map;    /* arm64 の枠 → x86_64 の枠 (-1 は arm64 にしか無い枠) */
	uint8_t *rk;     /* arm64 の枠ごとの戻り値の渡し方 */
	uint32_t narm;
} a64k_kc[A64K_KC_MAX];
static int a64k_nkc;
/* kext のクラス: arm64 の vtable と、その x86_64 の並びの写し */
static struct {
	uint64_t armvt, x86vt;
	uint64_t *x86sh;
	uint32_t n;
	struct a64k_desc *d;
} a64k_kx[A64K_KX_MAX];
static int a64k_nkx;
/* 表に無いカーネルのクラス (IOResources など) の写し。表にある祖先の並びで作る */
static struct {
	uint64_t x86vt;
	uint64_t *armsh;
	uint32_t n;
} a64k_dyn[A64K_DYN_MAX];
static int a64k_ndyn;
static uint32_t a64k_getmeta_slot = ~0u; /* x86_64 の OSObject の vtable の getMetaClass の枠 */

extern const char *a64k_class_name(const void *meta) __asm__("__ZNK11OSMetaClass12getClassNameEv");
extern const void *a64k_super_class(const void *meta) __asm__("__ZNK11OSMetaClass13getSuperClassEv");
extern int snprintf(char *buf, size_t size, const char *fmt, ...) __printflike(3, 4);
extern uint32_t ydk_aesaccel_armvt_slots(const char *class_name);
extern void ydk_aesaccel_patch_armvt(uint64_t *slots, uint32_t nslots);

/* arm64 にしか無い仮想関数 (予約の枠など) の代わり */
static void
a64k_missing_slot(void)
{
	panic("ydk_a64k: arm64 にしか無い仮想関数が呼ばれた (x86_64 のカーネルのクラスに対応する枠が無い)");
}

static struct a64k_kc *
a64k_kc_find(const char *key)
{
	for (int i = 0; i < a64k_nkc; i++) {
		if (strncmp(a64k_kc[i].key, key, sizeof a64k_kc[i].key) == 0)
			return &a64k_kc[i];
	}
	return NULL;
}

/* arm64 の並びの写しを、x86_64 の vtable (番地点) x と、arm64 の枠 → x86_64 の枠の表から作る */
static uint64_t *
a64k_armsh_make_ext(const uint64_t *x, const int16_t *map, uint32_t ncopy, uint32_t ntotal, zalloc_flags_t fl)
{
	uint64_t *s = kalloc_data((2 + (size_t)ntotal) * 8, fl | Z_ZERO);
	if (s == NULL)
		return NULL;
	s[0] = x[-2];
	s[1] = x[-1];
	for (uint32_t k = 0; k < ntotal; k++)
		s[2 + k] = (k < ncopy && map[k] >= 0) ? x[map[k]] : A64K_VA(a64k_missing_slot);
	return s;
}

static uint64_t *
a64k_armsh_make(const uint64_t *x, const int16_t *map, uint32_t narm, zalloc_flags_t fl)
{
	return a64k_armsh_make_ext(x, map, narm, narm, fl);
}

/* 錠を持って呼ぶ。x86_64 の vtable x の各枠の関数に、戻り値の渡し方を覚えさせる (arm64 から仮想関数で呼ぶ時に使う) */
static void
a64k_reg_kinds(const uint64_t *x, const int16_t *map, const uint8_t *rk, uint32_t narm)
{
	for (uint32_t k = 0; rk != NULL && k < narm; k++) {
		if (rk[k] != 0 && map[k] >= 0)
			a64k_call_set(x[map[k]], -1, -1, (unsigned)rk[k] << 4);
	}
}

/* 錠を持って呼ぶ。カーネルのクラスを表に入れる (もうあれば、それを返す) */
static struct a64k_kc *
a64k_kc_add(const char *key, uint64_t x86sym, const int16_t *map, const uint8_t *rk, uint32_t narm)
{
	struct a64k_kc *k = a64k_kc_find(key);
	if (k != NULL || x86sym == 0 || a64k_nkc >= A64K_KC_MAX)
		return k;
	int16_t *m = kalloc_data((size_t)narm * 2, Z_WAITOK);
	uint8_t *r = kalloc_data(narm ? narm : 1, Z_WAITOK);
	uint64_t *s = a64k_armsh_make((const uint64_t *)(uintptr_t)(x86sym + 16), map, narm, Z_WAITOK);
	if (m == NULL || s == NULL || r == NULL)
		panic("ydk_a64k: カーネルのクラス %s の写しを作れない", key);
	memcpy(m, map, (size_t)narm * 2);
	memcpy(r, rk, narm);
	k = &a64k_kc[a64k_nkc];
	strlcpy(k->key, key, sizeof k->key);
	k->map = m;
	k->rk = r;
	a64k_reg_kinds((const uint64_t *)(uintptr_t)(x86sym + 16), m, r, narm);
	k->narm = narm;
	k->x86vt = x86sym + 16;
	k->armsh = s;
	a64k_nkc++;
	return k;
}

/* x86_64 の vtable (番地点) v を持つオブジェクト obj のための、arm64 の並びの vtable (番地点) */
static uint64_t
a64k_arm_for_x86(uint64_t v, uint64_t obj)
{
	for (int i = 0; i < a64k_nkx; i++) {
		if (a64k_kx[i].x86vt == v)
			return a64k_kx[i].armvt;
	}
	for (int i = 0; i < a64k_nkc; i++) {
		if (a64k_kc[i].x86vt == v)
			return A64K_VA((a64k_kc[i].armsh + 2));
	}
	for (int i = 0; i < a64k_ndyn; i++) {
		if (a64k_dyn[i].x86vt == v)
			return A64K_VA((a64k_dyn[i].armsh + 2));
	}
	if (a64k_getmeta_slot == ~0u)
		panic("ydk_a64k: vtable %#llx のクラスが分からない (表が無い)", v);
	/* 表に無いクラス: そのオブジェクトの metaclass から、表にある祖先を探す */
	const uint64_t *x = (const uint64_t *)(uintptr_t)v;
	const void *meta = ((const void *(*)(uint64_t))(uintptr_t)x[a64k_getmeta_slot])(obj);
	const char *first = meta ? a64k_class_name(meta) : "?";
	for (const void *m = meta; m != NULL; m = a64k_super_class(m)) {
		const char *nm = a64k_class_name(m);
		char key[64];
		snprintf(key, sizeof key, "%lu%s", (unsigned long)strlen(nm), nm);
		struct a64k_kc *k = a64k_kc_find(key);
		if (k == NULL)
			continue;
		bool wait = ml_get_interrupts_enabled() && get_preemption_level() == 0;
		uint32_t ext_n = ydk_aesaccel_armvt_slots(first);
		uint32_t ntot = ext_n > k->narm ? ext_n : k->narm;
		uint64_t *s = a64k_armsh_make_ext(x, k->map, k->narm, ntot, wait ? Z_WAITOK : Z_NOWAIT);
		if (s != NULL && ext_n != 0) {
			ydk_aesaccel_patch_armvt(s + 2, ntot);
			for (uint32_t j = k->narm; j < ntot; j++)
				s[2 + j] = ydk_host_addr(s[2 + j]);
		}
		lck_mtx_lock(&a64k_mtx);
		if (s == NULL || a64k_ndyn >= A64K_DYN_MAX)
			panic("ydk_a64k: クラス %s の arm64 の並びの写しを作れない", first);
		a64k_dyn[a64k_ndyn].x86vt = v;
		a64k_dyn[a64k_ndyn].armsh = s;
		a64k_dyn[a64k_ndyn].n = ntot;
		a64k_ndyn++;
		a64k_reg_kinds(x, k->map, k->rk, k->narm);
		lck_mtx_unlock(&a64k_mtx);
		kprintf("ydk_a64k: カーネルのクラス %s を、祖先 %s の arm64 の並びで見せる%s\n", first, nm,
		    ext_n != 0 ? " (仮想 IOAESAccelerator 枠あり)" : "");
		return A64K_VA((s + 2));
	}
	panic("ydk_a64k: クラス %s の arm64 の並びが分からない (祖先が表に無い)", first);
}

static uint64_t
a64k_pac(struct a64_cpu *c, unsigned op, uint64_t v, uint64_t mod)
{
	(void)c;
	if ((mod >> 48) != A64K_VT_DISC || v == 0)
		return v;
	v &= 0x00000FFFFFFFFFFFull; /* 窓の形で比べる */
	if (op == 2) { /* PACDA: arm64 の vtable を書く */
		for (int i = 0; i < a64k_nkx; i++) {
			if (a64k_kx[i].armvt == v)
				return a64k_kx[i].x86vt;
		}
		static int logged;
		if (logged++ < 8)
			kprintf("ydk_a64k: PACDA %#llx (オブジェクト %#llx) は kext のクラスの vtable ではない (%d 個と比べた)\n", v,
			    mod & 0x0000FFFFFFFFFFFFull, a64k_nkx);
		return v;
	}
	/* AUTDA: オブジェクトの vtable を読む。もう arm64 の並び (image の中か、写し) なら、そのまま */
	if (a64k_in_arm(v, NULL))
		return v;
	for (int i = 0; i < a64k_nkc; i++) {
		if (v == A64K_VA((a64k_kc[i].armsh + 2)))
			return v;
	}
	return a64k_arm_for_x86(v, mod & 0x0000FFFFFFFFFFFFull);
}

static bool
a64k_valid(const struct a64k_desc *d)
{
	if (d->magic != A64K_MAGIC || d->version != A64K_VERSION) {
		kprintf("ydk_a64k: 外枠の記述の版が違う (%#x %u。tools/a64kext.py で作り直す)\n", d->magic, d->version);
		return false;
	}
	return true;
}

/*
 * 取り込む記号のうち、x86_64 のカーネルに無く、変換器が代わりを出すもの (名前で選ぶ):
 * - ___cxa_atexit と ___dso_handle: arm64 の C++ の静的なオブジェクトの後始末の登録 (x86_64 の kext は __mod_term_func を使う)。
 *   覚えておき、外す時 (ydk_a64k_fini) に逆の順で呼ぶ。___dso_handle はその kext の記述の番地にする
 */
#define A64K_ATEXIT 256
static struct {
	struct a64k_desc *d;
	uint64_t fn, arg;
} a64k_atexit[A64K_ATEXIT];
static int a64k_natexit;

static int
a64k_cxa_atexit(uint64_t fn, uint64_t arg, uint64_t dso)
{
	lck_mtx_lock(&a64k_mtx);
	int ok = a64k_natexit < A64K_ATEXIT;
	if (ok) {
		a64k_atexit[a64k_natexit].d = (struct a64k_desc *)(uintptr_t)dso;
		a64k_atexit[a64k_natexit].fn = fn;
		a64k_atexit[a64k_natexit].arg = arg;
		a64k_natexit++;
	}
	lck_mtx_unlock(&a64k_mtx);
	return ok ? 0 : -1;
}

/* どのオブジェクトも属さない metaclass (OSString の。kext の provider や IOService の子は OSString ではない) を指す変数 */
extern char a64k_osstring_meta[] __asm__("__ZN8OSString10gMetaClassE");
static uint64_t a64k_never_meta;

/* arm64 にしか無い記号の代わり (a64k_shims が名前で結ぶ) */
static const int a64k_page_shift = 12; /* PAGE_SHIFT_CONST: arm64 の kext はページの大きさをこれで決める。x86_64 は 4 KB */

/*
 * OSMetaClassBase::_ptmf2ptf(self, func): メンバー関数のポインタ (arm64: ptr と adj。adj の下のビットが 1 なら仮想で、ptr は
 * vtable の中のずれ) を、関数のポインタにする (x86_64 には無い。x86_64 の kext は見出しの中の版を使う)。オブジェクトの vtable は
 * x86_64 の並びなので、arm64 の並びのもの (kext のクラスなら arm64 の vtable、カーネルのクラスなら写し) から引く
 */
static uint64_t a64k_arm_for_x86(uint64_t v, uint64_t obj);
static uint64_t
a64k_ptmf2ptf(uint64_t self, uint64_t ptr, uint64_t adj)
{
	if (!(adj & 1))
		return ptr;
	uint64_t obj = self + (uint64_t)((int64_t)adj >> 1);
	uint64_t vt = *(const uint64_t *)(uintptr_t)obj & 0x00000FFFFFFFFFFFull;
	uint64_t avt = a64k_in_arm(vt, NULL) ? vt : a64k_arm_for_x86(vt, obj);
	return *(const uint64_t *)(uintptr_t)(avt + ptr);
}

/*
 * AppleARMFunction::withProvider(provider, name) (AppleARMPlatform): デバイスツリーの「function-名前」の性質から、SoC の機能の
 * 呼び口を作る。x86_64 の機械にその機能は無いので、性質の無い時と同じに NULL を返す (呼んだ側は機能の無い機械として進む)
 */
static uint64_t
a64k_no_armfunction(void)
{
	return 0;
}

/*
 * arm64 のカーネルと kext だけが書き出している関数 (27 の Sandbox.kext などが使う)。x86_64 のカーネルの中の同じ働きの関数に渡す
 * - proc_getcdhash: カーネルにあるが、Private.arm64.exports だけにある
 * - amfi_is_cdhash_in_trust_cache(cdhash, all): arm64 の AMFI にある。all が 0 なら静的な trust cache だけ、1 なら後から
 *   読み込んだもの (loadable と MobileAsset) も見る (27 の AMFI の本体と同じ順)
 * - task_get_sanitizer_config: 27 のカーネルの関数。26 にその設定は無いので、何も有効でない (0) と答える
 * - vnodeop_desc_name: 27 のカーネルの関数。vnode の操作の名前
 */
extern int proc_getcdhash(void *p, unsigned char *cdhash);
extern kern_return_t query_trust_cache(uint32_t type, const uint8_t *cdhash, void *token);

static uint64_t
a64k_cdhash_in_trust_cache(const uint8_t *cdhash, uint64_t all)
{
	uint64_t token[8];
	for (uint32_t type = 1; type <= ((all & 1) ? 3u : 1u); type++) { /* kTCQueryTypeStatic、Loadable、MobileAssetCode */
		if (query_trust_cache(type, cdhash, token) == KERN_SUCCESS)
			return 1;
	}
	return 0;
}

static uint64_t
a64k_no_sanitizer_config(void)
{
	return 0;
}

static uint64_t
a64k_vnodeop_desc_name(const uint8_t *desc)
{
	return desc != NULL ? *(const uint64_t *)(const void *)(desc + 8) : A64K_VA("?"); /* struct vnodeop_desc の vdesc_name */
}

static void
a64k_shims(struct a64k_desc *d)
{
	for (uint32_t i = 0; i < d->nimp; i++) {
		const char *n = a64k_import_name(d, i);
		if (strcmp(n, "___cxa_atexit") == 0)
			d->imp[i] = A64K_VA(a64k_cxa_atexit);
		else if (strcmp(n, "___dso_handle") == 0)
			d->imp[i] = A64K_VA(d);
		else if (strcmp(n, "_IOLockLock") == 0) /* x86_64 では IOLock は lck_mtx_t で、IOLockLock は見出しの中の版 */
			d->imp[i] = A64K_VA(lck_mtx_lock);
		else if (strcmp(n, "_IOLockUnlock") == 0)
			d->imp[i] = A64K_VA(lck_mtx_unlock);
		else if (strcmp(n, "_PAGE_SHIFT_CONST") == 0)
			d->imp[i] = A64K_VA(&a64k_page_shift);
		else if (strcmp(n, "__ZN15OSMetaClassBase9_ptmf2ptfEPKS_MS_FvvE") == 0)
			d->imp[i] = A64K_VA(a64k_ptmf2ptf);
		else if (strncmp(n, "__ZN16AppleARMFunction12withProvider", 36) == 0)
			d->imp[i] = A64K_VA(a64k_no_armfunction);
		else if (strcmp(n, "_mac_policy_register") == 0)
			d->imp[i] = A64K_VA(ydk_a64k_mac_policy_register);
		else if (strcmp(n, "_proc_getcdhash") == 0)
			d->imp[i] = A64K_VA(proc_getcdhash);
		else if (strcmp(n, "_amfi_is_cdhash_in_trust_cache") == 0)
			d->imp[i] = A64K_VA(a64k_cdhash_in_trust_cache);
		else if (strcmp(n, "_task_get_sanitizer_config") == 0)
			d->imp[i] = A64K_VA(a64k_no_sanitizer_config);
		else if (strcmp(n, "_vnodeop_desc_name") == 0)
			d->imp[i] = A64K_VA(a64k_vnodeop_desc_name);
	}
}

/* C++ の初期化 (start の前): 直しを当て、範囲を登録し、初期化の関数を呼ぶ */
void ydk_a64k_init(struct a64k_desc *d);
void
ydk_a64k_init(struct a64k_desc *d)
{
	if (!a64k_valid(d))
		return;
	if (!ydk_a64_on()) {
		kprintf("ydk_a64k: %s は arm64 の kext。ydk_a64=1 でないので動かさない\n", d->name);
		d->state = 2;
		return;
	}
	/* image の番号を先に取る (解けなかった記号の印の番地に入れる)。範囲もここで登録する */
	lck_mtx_lock(&a64k_mtx);
	for (int i = 0; i < A64K_POOL; i++) {
		if (a64k_pool[i] == NULL)
			a64k_pool[i] = kalloc_data(A64K_RUNSZ, Z_WAITOK | Z_ZERO);
	}
	int slot = -1;
	for (int i = 0; i < A64K_IMAGES && slot < 0; i++) {
		if (a64k_imgs[i].d == NULL)
			slot = i;
	}
	if (slot >= 0) {
		const struct a64k_aot *ao = (const struct a64k_aot *)(const void *)(d + 1);
		int use = 1;
		(void)PE_parse_boot_argn("ydk_a64k_aot", &use, sizeof(use));
		a64k_imgs[slot].aot = ao->magic == A64K_AOT_MAGIC && use ? (a64k_aot_run)(uintptr_t)ao->run : NULL;
		if (a64k_imgs[slot].aot != NULL)
			kprintf("ydk_a64k: %s: 先に訳したコード %llu バイトを使う\n", d->name, ao->size);
		a64k_imgs[slot].d = d;
		a64k_imgs[slot].lo = d->img;
		a64k_imgs[slot].hi = d->img + d->img_size;
		ydk_a64k_ranges[2 * slot] = d->img;
		ydk_a64k_ranges[2 * slot + 1] = d->img + d->img_size;
	}
	lck_mtx_unlock(&a64k_mtx);
	if (slot < 0) {
		kprintf("ydk_a64k: %s: arm64 の kext が多すぎる (%d まで)\n", d->name, A64K_IMAGES);
		d->state = 2;
		return;
	}
	uint8_t *img = (uint8_t *)(uintptr_t)d->img;
	uint64_t unres = d->unres < d->nimp ? *(const uint64_t *)(uintptr_t)d->imp[d->unres] : 0;
	a64k_shims(d);
	unsigned missing = 0;
	for (uint32_t i = 0; i < d->nimp; i++) {
		if (unres && d->imp[i] == unres) {
			if (strncmp(a64k_import_name(d, i), "__ZTV", 5) != 0 && missing++ < 16)
				kprintf("ydk_a64k: %s: カーネルに無い記号 %s\n", d->name, a64k_import_name(d, i));
		}
	}
	/*
	 * C++ の vtable の表: カーネルのクラスを登録し (arm64 の並びの写しを作る)、取り込む記号のうちカーネルのクラスの vtable
	 * (__ZTV9IOService など。-fapple-kext は親の関数を親の vtable から呼ぶ) には、x86_64 の vtable ではなくその写しを結ぶ
	 */
	const struct a64k_vt_hdr *vh = d->vt_size >= sizeof(*vh) ? (const struct a64k_vt_hdr *)(const void *)d->vt : NULL;
	struct a64k_kc **kcimp = NULL, **kcof = NULL;
	if (vh != NULL) {
		if (vh->magic != 0x31305456u) {
			kprintf("ydk_a64k: %s: vtable の表の形が違う\n", d->name);
			d->state = 2;
			return;
		}
		kcimp = kalloc_data((size_t)d->nimp * sizeof(*kcimp), Z_WAITOK | Z_ZERO);
		kcof = kalloc_data((size_t)(vh->nkc + 1) * sizeof(*kcof), Z_WAITOK | Z_ZERO);
		const struct a64k_vt_kc *kc = (const struct a64k_vt_kc *)(const void *)(d->vt + sizeof(*vh));
		unsigned nok = 0, nnovt = 0;
		lck_mtx_lock(&a64k_mtx);
		a64k_getmeta_slot = vh->getmeta;
		for (uint32_t i = 0; i < vh->nkc; i++) {
			const char *key = (const char *)d->vt + vh->strs + kc[i].key;
			uint64_t sym = kc[i].imp >= 0 && (uint32_t)kc[i].imp < d->nimp && d->imp[kc[i].imp] != unres ? d->imp[kc[i].imp] : 0;
			struct a64k_kc *k = a64k_kc_add(key, sym, (const int16_t *)(const void *)(d->vt + kc[i].map), d->vt + kc[i].rk, kc[i].narm);
			kcof[i] = k;
			if (k != NULL) {
				nok++;
				kcimp[kc[i].imp] = k;
			} else {
				nnovt++; /* カーネルの中だけのクラス (vtable を書き出していない。kext からは使えない) */
			}
		}
		lck_mtx_unlock(&a64k_mtx);
		kprintf("ydk_a64k: %s: カーネルのクラス %u のうち %u を arm64 の並びで見せる (vtable を書き出していないもの %u)\n", d->name, vh->nkc, nok, nnovt);
	}
	/*
	 * 解けなかった記号には、記号ごとの「無い印」の番地を結ぶ (使われたら名前を言って止める)。ただし x86_64 に無いクラスの
	 * metaClass (OSDynamicCast で「このクラスか」を確かめるための、metaclass を指す変数。AppleARMIODevice など arm64 の SoC の
	 * クラス) は、どのオブジェクトも属さない metaclass を指す変数にする: 確かめは「違う」になって、そのクラスの無い機械と同じに進む
	 */
	unsigned never = 0;
	for (uint32_t i = 0; i < d->nimp; i++) {
		if (!unres || d->imp[i] != unres || i == d->unres)
			continue;
		const char *n = a64k_import_name(d, i);
		size_t nl = strlen(n);
		if (nl > 11 && strcmp(n + nl - 11, "9metaClassE") == 0) {
			a64k_never_meta = A64K_VA(a64k_osstring_meta);
			d->imp[i] = A64K_VA(&a64k_never_meta);
			never++;
			continue;
		}
		/*
		 * 同じく gMetaClass (metaclass そのもの。親のクラスの印として、kext のクラスの metaclass が親を指す。postModLoad が
		 * 親をたどる): どのオブジェクトも属さない metaclass そのものにする。そのクラスのオブジェクトを作れば、親の
		 * コンストラクタ (解けない) で名前を言って止まる
		 */
		if (nl > 13 && strcmp(n + nl - 13, "10gMetaClassE") == 0) {
			d->imp[i] = A64K_VA(a64k_osstring_meta);
			never++;
			continue;
		}
		d->imp[i] = A64K_MISS_BASE + ((uint64_t)slot << 16) + (uint64_t)i * 4;
	}
	if (never)
		kprintf("ydk_a64k: %s: x86_64 に無いクラスの metaClass と gMetaClass %u を、どのオブジェクトも属さない metaclass にした\n", d->name, never);
	/* 候補の表 (FIX_BIND_ALT。Graft の取り込み。初期化と後始末の並びの後ろ): [数, 取り込みの番号..., 代わりの位置 (下、上)] */
	const uint32_t *alts = (const uint32_t *)(const void *)(d->ent + d->ninit + d->nterm);
	for (uint32_t i = 0; i < d->nfix; i++) {
		const struct a64k_fix *f = &d->fix[i];
		uint64_t *p = (uint64_t *)(void *)(img + f->off);
		if (f->kind == A64K_FIX_BIND_ALT) {
			const uint32_t *a = alts + f->idx;
			uint64_t v = 0;
			for (uint32_t j = 0; j < a[0] && v == 0; j++) {
				uint64_t c = d->imp[a[1 + j]];
				if (c != 0 && !(c >= A64K_MISS_BASE && c < A64K_MISS_END))
					v = (kcimp != NULL && kcimp[a[1 + j]] != NULL) ? A64K_VA(kcimp[a[1 + j]]->armsh) : c;
			}
			uint64_t fb = (uint64_t)a[1 + a[0]] | ((uint64_t)a[2 + a[0]] << 32);
			if (v == 0)
				v = fb != A64K_NONE ? d->img + fb : d->imp[a[1]];
			*p = v + (uint64_t)f->val;
		} else if (f->kind == A64K_FIX_REBASE)
			*p = d->img + (uint64_t)f->val;
		else if (kcimp != NULL && kcimp[f->idx] != NULL)
			*p = A64K_VA(kcimp[f->idx]->armsh) + (uint64_t)f->val;
		else
			*p = d->imp[f->idx] + (uint64_t)f->val;
	}
	/* kext のクラス: arm64 の vtable を x86_64 の並びにした写しを作る */
	if (vh != NULL) {
		const struct a64k_vt_kx *kx = (const struct a64k_vt_kx *)(const void *)(d->vt + sizeof(*vh) + vh->nkc * sizeof(struct a64k_vt_kc));
		lck_mtx_lock(&a64k_mtx);
		for (uint32_t i = 0; i < vh->nkx; i++) {
			const uint64_t *av = (const uint64_t *)(void *)(img + kx[i].vt_off);
			struct a64k_kc *base = kx[i].kc < vh->nkc ? kcof[kx[i].kc] : NULL;
			const int32_t *rc = (const int32_t *)(const void *)(d->vt + kx[i].recipe);
			uint64_t *s = base != NULL ? kalloc_data((2 + (size_t)kx[i].n) * 8, Z_WAITOK | Z_ZERO) : NULL;
			if (s == NULL || a64k_nkx >= A64K_KX_MAX) {
				lck_mtx_unlock(&a64k_mtx);
				kprintf("ydk_a64k: %s: クラス %s の x86_64 の並びを作れない (親が無い?)\n", d->name,
				    (const char *)d->vt + vh->strs + kx[i].name);
				d->state = 2;
				return;
			}
			const uint64_t *bx = (const uint64_t *)(uintptr_t)base->x86vt;
			s[0] = av[-2];
			s[1] = av[-1];
			for (uint32_t j = 0; j < kx[i].n; j++)
				s[2 + j] = rc[j] >= 0 ? av[rc[j]] : bx[-(rc[j] + 1)];
			a64k_kx[a64k_nkx].armvt = A64K_VA(av);
			a64k_kx[a64k_nkx].x86vt = A64K_VA((s + 2));
			a64k_kx[a64k_nkx].x86sh = s;
			a64k_kx[a64k_nkx].n = kx[i].n;
			a64k_kx[a64k_nkx].d = d;
			a64k_nkx++;
		}
		lck_mtx_unlock(&a64k_mtx);
		kprintf("ydk_a64k: %s: C++ のクラス %u の vtable を x86_64 の並びにした\n", d->name, vh->nkx);
		kfree_data(kcimp, (size_t)d->nimp * sizeof(*kcimp));
		kfree_data(kcof, (size_t)(vh->nkc + 1) * sizeof(*kcof));
	}
	lck_mtx_lock(&a64k_mtx);
	/* 可変長の関数と、取り込む関数の印 (this を返す、戻り値の渡し方) を番地で覚える */
	for (uint32_t i = 0; i < d->nimp; i++) {
		if (d->imp[i] == unres)
			continue;
		const char *n = a64k_import_name(d, i);
		for (size_t k = 0; k < sizeof a64k_known / sizeof a64k_known[0]; k++) {
			if (strcmp(n, a64k_known[k].name) == 0)
				a64k_call_set(d->imp[i], a64k_known[k].fixed, a64k_known[k].valist, 0);
		}
		if (vh != NULL && vh->flags != 0 && vh->flags + i < d->vt_size && d->vt[vh->flags + i] != 0)
			a64k_call_set(d->imp[i], -1, -1, d->vt[vh->flags + i]);
	}	lck_mtx_unlock(&a64k_mtx);
	/*
	 * image は実行できないページでなければならない (x86_64 から arm64 の関数を呼んだ時、実行のフォルトで入口へ回すため)。
	 * kxld が結んだ MH_OBJECT の kext は 1 つの読み書き実行のセグメントになるので、ここで実行を外す (外枠の
	 * __a64k_img は 4 KB に揃えてあり、同じページには後ろのデータの区画しか無い)
	 */
	vm_map_offset_t ps = trunc_page(ydk_xnu_addr(d->img)), pe = round_page(ydk_xnu_addr(d->img + d->img_size));
	pmap_protect(kernel_pmap, ps, pe, VM_PROT_READ | VM_PROT_WRITE);
	ydk_pmap_sync(kernel_pmap, ps, pe);
	pt_entry_t *pte = pmap_pte(kernel_pmap, ydk_xnu_addr(d->img));
	bool nx = pte != PT_ENTRY_NULL && (*pte & INTEL_PTE_NX);
	kprintf("ydk_a64k: %s を arm64 で読み込んだ (image %#llx〜%#llx%s、直し %u、取り込み %u (無いもの %u)、初期化 %u)\n", d->name,
	    d->img, d->img + d->img_size, nx ? "" : "、実行できるページ!", d->nfix, d->nimp, missing, d->ninit);
	d->state = 1;
	for (uint32_t i = 0; i < d->ninit; i++) {
		uint64_t r;
		if (!a64k_run(d->img + d->ent[i], NULL, 0, &r)) {
			d->state = 2;
			return;
		}
	}
}

kern_return_t ydk_a64k_start(void *ki, void *data, struct a64k_desc *d);
kern_return_t
ydk_a64k_start(void *ki, void *data, struct a64k_desc *d)
{
	if (!a64k_valid(d) || d->state != 1)
		return KERN_FAILURE;
	uint64_t a[2] = {A64K_VA(ki), A64K_VA(data)}, r = 0;
	d->rt[0] = A64K_VA(ki); /* kmod_info (外す時に読み込みの番号を引く) */
	if (!a64k_run(d->img + d->start, a, 2, &r))
		return KERN_FAILURE;
	kprintf("ydk_a64k: %s の start が %#x を返した\n", d->name, (unsigned)r);
	return (kern_return_t)r;
}

kern_return_t ydk_a64k_stop(void *ki, void *data, struct a64k_desc *d);
kern_return_t
ydk_a64k_stop(void *ki, void *data, struct a64k_desc *d)
{
	if (!a64k_valid(d) || d->state != 1)
		return KERN_SUCCESS;
	if (d->stop == A64K_NONE)
		return KERN_SUCCESS;
	uint64_t a[2] = {A64K_VA(ki), A64K_VA(data)}, r = 0;
	if (!a64k_run(d->img + d->stop, a, 2, &r))
		return KERN_FAILURE;
	kprintf("ydk_a64k: %s の stop が %#x を返した\n", d->name, (unsigned)r);
	return (kern_return_t)r;
}

/* 読み込んだ arm64 の kext の読み込みの番号 (kmod_info の id)。a64k_sysctl_ydk.c の kern.ydk_a64k_unload が使う */
int ydk_a64k_tag(const char *name, uint32_t *tag);
int
ydk_a64k_tag(const char *name, uint32_t *tag)
{
	int found = 0;
	lck_mtx_lock(&a64k_mtx);
	for (int i = 0; i < A64K_IMAGES && !found; i++) {
		struct a64k_desc *d = a64k_imgs[i].d;
		if (d != NULL && d->rt[0] != 0 && strncmp(d->name, name, sizeof d->name) == 0) {
			*tag = *(const uint32_t *)(uintptr_t)(d->rt[0] + 12); /* kmod_info_t の id */
			found = 1;
		}
	}
	lck_mtx_unlock(&a64k_mtx);
	return found;
}

/* C++ の後始末 (unload の時。この後で外枠の memory は返される): 後始末の関数を呼び、範囲を外す */
void ydk_a64k_fini(struct a64k_desc *d);
void
ydk_a64k_fini(struct a64k_desc *d)
{
	if (!a64k_valid(d))
		return;
	if (d->state == 1) {
		/* ___cxa_atexit で覚えた後始末を逆の順で */
		for (int i = a64k_natexit - 1; i >= 0; i--) {
			if (a64k_atexit[i].d != d)
				continue;
			uint64_t r, a = a64k_atexit[i].arg;
			(void)a64k_run(a64k_atexit[i].fn, &a, 1, &r);
			lck_mtx_lock(&a64k_mtx);
			a64k_atexit[i] = a64k_atexit[--a64k_natexit];
			lck_mtx_unlock(&a64k_mtx);
		}
		for (uint32_t i = 0; i < d->nterm; i++) {
			uint64_t r;
			(void)a64k_run(d->img + d->ent[d->ninit + i], NULL, 0, &r);
		}
	}
	lck_mtx_lock(&a64k_mtx);
	for (int i = 0; i < A64K_IMAGES; i++) {
		if (a64k_imgs[i].d == d) {
			ydk_a64k_ranges[2 * i] = ydk_a64k_ranges[2 * i + 1] = 0;
			a64k_imgs[i].lo = a64k_imgs[i].hi = 0;
			a64k_imgs[i].d = NULL;
		}
	}
	/* この kext のクラスの写しを外す */
	for (int i = 0; i < a64k_nkx;) {
		if (a64k_kx[i].d == d) {
			kfree_data(a64k_kx[i].x86sh, (2 + (size_t)a64k_kx[i].n) * 8);
			a64k_kx[i] = a64k_kx[--a64k_nkx];
		} else {
			i++;
		}
	}
	lck_mtx_unlock(&a64k_mtx);
	kprintf("ydk_a64k: %s を外した\n", d->name);
	d->state = 0;
}
