/*
 * SPDX-License-Identifier: MIT
 *
 * ydkd-xnu: 共有キャッシュの中身をゲストに読ませる (code_ingest の段 DSC_*。host.h、src/xnu-arch/dscfill_ydk.c、
 * internal/todo/decisions-2026-12-04.md の「2」)。
 *
 * 影 (shadow.c) を HDD の上の写しから作るのをやめ、ゲストが読んだ中身 (ページキャッシュ。実行されたページはパッチ 0009 で
 * 書き換え済み、ほかは元のまま) をホストの page_patch に通して作るための道。届いたページは必ず page_patch に通す。
 * 環境変数 YDK_DSCFILL で:
 * - check: 影が使えるようになったら影の粒 (64KB) をゲストに読ませ、今の影のファイルと比べる (「2 の 1」)。
 *   YDK_DSCFILL_LIST=<dscws-*.bin> があればその「今まで」に印のある粒だけ、無ければ本体の影の全部。段 A は 10 個に 1 個、
 *   段 B (入力の項目 F) は残り
 * - sim: メモリの影の決まりごとを今のファイルの影の上で試す (「2 の 3」)。初めは何も埋まっていない。uproc.c が埋まって
 *   いない粒のページを 4KB で置くと dscfill_want が呼ばれ、その粒の単位 (2MB) の中で、埋まった範囲とその粒の間の空き
 *   (YDK_DSCFILL_GAP 粒まで。既定 31 = 単位の中は全部) も一緒に読ませる。届いて影と同じなら「埋まった」の印を立てる。
 *   YDK_DSCFILL_ORDER=<ファイル> があれば、その順 (粒の番号 uint32 の並び) に先に埋める。要る時の頼みが先。
 *   YDK_DSCFILL_ORDER_OUT=<ファイル> に、この起動で頼んだ粒の順を終わりに書く (次の起動の YDK_DSCFILL_ORDER)
 */
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "hostfs.h"
#include "shadow.h"
#include "elog.h"

#define GRAN (64ull << 10)
#define UNIT_GRANS 32 /* 2MB (arch 層の遅延の置きの単位) */
#define MAX_REF 64

static int mode = -1; /* 0 使わない、1 確かめ、2 sim (と sparse) */
static int sparse;    /* YDK_DSCFILL=sparse: 届いた中身を影のファイルに書いて埋める (12-06) */
static volatile int32_t box;
static void (*wake_fn)(void);
static SRWLOCK lk = SRWLOCK_INIT;

static struct {
	uint32_t fi;
	uint8_t uuid[16];
} refs[MAX_REF];
static int nrefs;
static int planner_started;

/* 頼み (影の中の位置 foff の粒 g。ファイル fi の off から len バイト) */
struct req {
	uint64_t foff, off;
	uint32_t fi, len, g;
};
struct queue {
	struct req *a;
	size_t n, head, cap;
};
static struct queue qd, qp; /* 要る時 (と確かめ) / 先に埋める */
static struct req *rest;    /* 確かめの段 B に回す分 */
static size_t nrest;
/*
 * 渡して読み終わりを待っている頼み (12-11: band ではゲストの読むスレッドを複数にするので、頼みを同時に複数渡す。前は 1 つだけ)。
 * 枠ごとにページを書き換えて比べる場所を持つ
 */
#define INFLIGHT 8
static struct req infl[INFLIGHT];
static int infl_used[INFLIGHT];
static LARGE_INTEGER infl_take[INFLIGHT];
static uint8_t infl_pg[INFLIGHT][4096] __attribute__((aligned(4096)));
static volatile int32_t sid;
static uint8_t g_uuid[16];
static uint32_t grp[64];
static int ngrp;
static uint32_t gap_max = 31;

static struct phase {
	char name;
	uint64_t blocks, readfail, same, diff, patched, prepatched, miss, outside;
	double sum_ms, max_ms;
	LARGE_INTEGER t_first, t_last, t_take;
	int running;
} ph;
static LARGE_INTEGER qpf, t_boot;
static volatile LONG ndiff_logged;
/* sim の数 */
static uint64_t sim_filled_n, sim_req_demand, sim_req_pre, sim_fill_bad;
static uint32_t *order;
static size_t norder, corder;

static int on(void)
{
	if (mode < 0) {
		const char *e = getenv("YDK_DSCFILL");
		mode = !e ? 0 : !strcmp(e, "check") ? 1 : (!strcmp(e, "sim") || !strcmp(e, "sparse")) ? 2 : 0;
		sparse = e && !strcmp(e, "sparse"); /* sim と同じ頼み方で、比べずに影のファイルに書く (shadow.c の sparse_create) */
		QueryPerformanceFrequency(&qpf);
		QueryPerformanceCounter(&t_boot);
		const char *gp = getenv("YDK_DSCFILL_GAP");
		if (gp && *gp)
			gap_max = (uint32_t)atoi(gp);
		if (mode == 1)
			eprintf("ydkd-xnu: dscfill: 共有キャッシュの中身をゲストに読ませて今の影と比べる (YDK_DSCFILL=check)\n");
		else if (mode == 2)
			eprintf("ydkd-xnu: dscfill: メモリの影の決まりごとを今の影の上で試す (YDK_DSCFILL=sim、空きを埋めるのは %u 粒まで)\n",
				gap_max);
	}
	return mode;
}

void dscfill_set_wake(void (*wake)(void))
{
	wake_fn = wake;
}

static double ms_since(LARGE_INTEGER a)
{
	LARGE_INTEGER b;
	QueryPerformanceCounter(&b);
	return (double)(b.QuadPart - a.QuadPart) * 1000.0 / (double)qpf.QuadPart;
}

/* 影の粒 foff の頼みを作る。影の外なら -1 */
static int make_req(uint64_t foff, uint32_t g, struct req *r)
{
	uint32_t gi;
	uint64_t coff, left;
	if (shadow_src(sid, foff, &gi, &coff, &left) < 0 || (int)gi >= ngrp)
		return -1;
	r->foff = foff;
	r->off = coff;
	r->fi = grp[gi];
	r->len = (uint32_t)(left < GRAN ? left : GRAN);
	r->g = g;
	return 0;
}

static int push(struct queue *q, const struct req *r)
{
	if (q->n == q->cap) {
		size_t c = q->cap ? q->cap * 2 : 4096;
		struct req *p = realloc(q->a, c * sizeof *p);
		if (!p)
			return -1;
		q->a = p;
		q->cap = c;
	}
	q->a[q->n++] = *r;
	return 0;
}

static void kick(void)
{
	__atomic_fetch_add(&box, 1, __ATOMIC_SEQ_CST);
	if (wake_fn)
		wake_fn();
}

/* ---- 確かめ (check) ---- */

/* YDK_DSCFILL_LIST のビット表 (shadow.c の ws_dump の形) から、本体の影の「今まで」に印のある 64KB の粒の頭を出す */
static uint64_t *list_blocks(size_t *nb)
{
	const char *path = getenv("YDK_DSCFILL_LIST");
	*nb = 0;
	if (!path || !*path)
		return NULL;
	FILE *f = fopen(path, "rb");
	if (!f) {
		eprintf("ydkd-xnu: dscfill: 一覧を開けない: %s\n", path);
		return NULL;
	}
	char magic[8];
	uint32_t hv[2];
	uint64_t *out = NULL;
	size_t cap = 0;
	struct {
		uint64_t addr, size, foff;
		uint32_t kind, prot;
	} m[64];
	uint64_t npg[2];
	if (fread(magic, 1, 8, f) != 8 || memcmp(magic, "YDKDSCWS", 8) || fread(hv, 4, 2, f) != 2 || hv[0] != 1 || hv[1] > 64 ||
	    fread(m, sizeof m[0], hv[1], f) != hv[1] || fread(npg, 8, 2, f) != 2)
		goto bad;
	uint32_t nmain = 0;
	for (uint32_t i = 0; i < hv[1]; i++) {
		if (m[i].kind)
			continue;
		uint64_t fo, sz;
		if (shadow_main_map(sid, nmain, &fo, &sz) < 0 || fo != m[i].foff || sz != m[i].size)
			goto bad;
		nmain++;
	}
	size_t nw = (size_t)((npg[0] + 31) >> 5);
	uint32_t *cum = malloc(nw * 4 + 4);
	if (!cum || fread(cum, 4, nw, f) != nw) {
		free(cum);
		goto bad;
	}
	for (uint32_t i = 0; i < hv[1]; i++) {
		if (m[i].kind)
			continue;
		for (uint64_t b = 0; b < m[i].size; b += GRAN) {
			uint64_t p0 = (m[i].foff + b) >> 12, p1 = (m[i].foff + (b + GRAN < m[i].size ? b + GRAN : m[i].size)) >> 12;
			int any = 0;
			for (uint64_t p = p0; p < p1 && p < npg[0] && !any; p++)
				any = (cum[p >> 5] >> (p & 31)) & 1;
			if (!any)
				continue;
			if (*nb == cap) {
				cap = cap ? cap * 2 : 8192;
				uint64_t *o2 = realloc(out, cap * 8);
				if (!o2)
					break;
				out = o2;
			}
			out[(*nb)++] = m[i].foff + b;
		}
	}
	free(cum);
	fclose(f);
	eprintf("ydkd-xnu: dscfill: 一覧 %s から粒 %zu 個 (%.1f MB)\n", path, *nb, (double)*nb * 64.0 / 1024.0);
	return out;
bad:
	fclose(f);
	free(out);
	*nb = 0;
	eprintf("ydkd-xnu: dscfill: 一覧が読めないか今の影と合わない: %s。本体の影の全部を読む\n", path);
	return NULL;
}

static void report(void)
{
	double total = (double)(ph.t_last.QuadPart - ph.t_first.QuadPart) / (double)qpf.QuadPart;
	eprintf("ydkd-xnu: dscfill [%c]: 粒 %llu (読めなかった %llu)、ページ 同じ %llu / 違う %llu (page_patch で書き換えた %llu、"
		"ゲストで書き換え済み %llu、表に無い syscall の形 %llu、影の外 %llu)、1 粒 平均 %.2f ms (最長 %.1f ms)、全部 %.1f 秒 (%.0f MB/s)\n",
		ph.name, (unsigned long long)ph.blocks, (unsigned long long)ph.readfail, (unsigned long long)ph.same,
		(unsigned long long)ph.diff, (unsigned long long)ph.patched, (unsigned long long)ph.prepatched,
		(unsigned long long)ph.miss, (unsigned long long)ph.outside, ph.blocks ? ph.sum_ms / (double)ph.blocks : 0.0,
		ph.max_ms, total, total > 0 ? (double)ph.blocks * 64.0 / 1024.0 / total : 0.0);
}

/* 頼みを積んで (lk を持って) 確かめの段を始める */
static void start_phase(char name, struct req *arr, size_t n)
{
	memset(&ph, 0, sizeof ph);
	ph.name = name;
	ph.running = 1;
	free(qd.a);
	qd.a = arr;
	qd.n = qd.cap = n;
	qd.head = 0;
	QueryPerformanceCounter(&ph.t_first);
	ph.t_last = ph.t_first;
	eprintf("ydkd-xnu: dscfill [%c]: 粒 %zu 個 (%.1f MB) をゲストに読ませる\n", name, n, (double)n * 64.0 / 1024.0);
}

/* 入力の項目 F (hostinput.c): 確かめの段 B (残り全部) を始める */
void dscfill_phase_b(void)
{
	if (on() != 1)
		return;
	AcquireSRWLockExclusive(&lk);
	if (!rest || ph.running) {
		ReleaseSRWLockExclusive(&lk);
		eprintf("ydkd-xnu: dscfill: 段 B を始められない (%s)\n", !rest ? "段 A がまだ" : "段 A を読んでいる最中");
		return;
	}
	start_phase('B', rest, nrest);
	rest = NULL;
	nrest = 0;
	ReleaseSRWLockExclusive(&lk);
	kick();
}

/* ---- sim ---- */

/* 粒 g を頼む (lk を持って)。q に積み、頼んだ順に足す */
static void sim_enqueue(struct queue *q, uint32_t g)
{
	uint32_t u0, un;
	uint64_t foff;
	struct req r;
	if (shadow_gran_unit(sid, g, UNIT_GRANS, &u0, &un, &foff) < 0 || make_req(foff, g, &r) < 0)
		return;
	push(q, &r);
	if (norder == corder) {
		size_t c = corder ? corder * 2 : 16384;
		uint32_t *p = realloc(order, c * 4);
		if (!p)
			return;
		order = p;
		corder = c;
	}
	order[norder++] = g;
}

/*
 * uproc.c から: 埋まっていない粒 g のページを 4KB で置いた (shadow_want が 1 = 初めて頼んだ)。その単位の中で、埋まった
 * 範囲と g の間の空きが gap_max 粒までなら、その空きも頼む。CPU のスレッドから: 短く
 */
void dscfill_want(int32_t s, uint32_t g)
{
	if (on() != 2)
		return;
	AcquireSRWLockExclusive(&lk);
	/* 影が使えるようになったのを planner より先に知った: ここで受け取る (頼みの印だけ立って捨てられないように) */
	if (!sid && planner_started && shadow_sid_of(g_uuid) == s) {
		ngrp = hostfs_dsc_group(g_uuid, grp, 64);
		sid = s;
	}
	uint32_t u0, un;
	if (s != sid || shadow_gran_unit(sid, g, UNIT_GRANS, &u0, &un, NULL) < 0) {
		ReleaseSRWLockExclusive(&lk);
		return;
	}
	sim_enqueue(&qd, g);
	sim_req_demand++;
	/* 単位の中の、埋まったか頼んだ粒の範囲 (g 自身は頼んだばかり。頼んで届いていない粒も範囲に入れる。入れないと間の空きを頼み損ねて並びが割れる) */
	uint32_t lo = UINT32_MAX, hi = 0;
	for (uint32_t x = u0; x < u0 + un; x++)
		if (x != g && shadow_claimed(sid, x)) {
			lo = x < lo ? x : lo;
			hi = x + 1 > hi ? x + 1 : hi;
		}
	if (lo != UINT32_MAX) {
		uint32_t a = g < lo ? g + 1 : hi, b = g < lo ? lo : g; /* 間の空き [a, b) */
		if (b - a <= gap_max)
			for (uint32_t x = a; x < b; x++)
				if (shadow_want(sid, x)) {
					sim_enqueue(&qd, x);
					sim_req_demand++;
				}
	}
	ReleaseSRWLockExclusive(&lk);
	kick();
}

/* sim: YDK_DSCFILL_ORDER の順に先に埋める (影が使えるようになった時) */
static void sim_prefill(void)
{
	const char *path = getenv("YDK_DSCFILL_ORDER");
	if ((!path || !*path) && shadow_is_band(sid)) {
		/* band: 前の起動で揃った粒 (shadow_finish が書いた印) を、起動の初めにゲストに読ませる */
		/*
		 * band の表は、共有キャッシュを使う初めのプロセス (launchd) が立つ時に来る。前は 10 秒で諦めていて、遅いディスク (HDD の稽古の
		 * イメージ) では表の前に切れ、1 粒も先に読ませなかった (12-13)。10 分まで待つ (このスレッドは待つだけ)
		 */
		for (int t = 0; t < 30000 && !shadow_band_ready(sid); t++)
			Sleep(20);
		uint32_t *gs = NULL;
		size_t n = shadow_band_order(sid, &gs), q = 0;
		AcquireSRWLockExclusive(&lk);
		for (size_t i = 0; i < n; i++)
			if (shadow_want(sid, gs[i])) {
				sim_enqueue(&qp, gs[i]);
				q++;
			}
		sim_req_pre += q;
		ReleaseSRWLockExclusive(&lk);
		free(gs);
		eprintf("ydkd-xnu: dscfill: band: 前の起動で揃った粒 %zu 個のうち %zu 個 (%.1f MB) を先に読ませる\n", n, q, (double)q * 64.0 / 1024.0);
		kick();
		return;
	}
	if (!path || !*path)
		return;
	FILE *f = fopen(path, "rb");
	if (!f) {
		eprintf("ydkd-xnu: dscfill: 先に埋める順を開けない: %s\n", path);
		return;
	}
	uint32_t g;
	size_t n = 0;
	AcquireSRWLockExclusive(&lk);
	while (fread(&g, 4, 1, f) == 1)
		if (shadow_want(sid, g)) {
			sim_enqueue(&qp, g);
			n++;
		}
	sim_req_pre += n;
	ReleaseSRWLockExclusive(&lk);
	fclose(f);
	eprintf("ydkd-xnu: dscfill: 先に埋める粒 %zu 個 (%.1f MB、%s の順)\n", n, (double)n * 64.0 / 1024.0, path);
	kick();
}

/* 入力の項目 Q<名前> (hostinput.c) と終わり: 今の様子 */
void dscfill_status(const char *label)
{
	if (on() != 2)
		return;
	extern uint64_t uproc_sim_pages(void);
	extern uint64_t uproc_sim_holes(void);
	AcquireSRWLockShared(&lk);
	double ms = ms_since(t_boot);
	eprintf("ydkd-xnu: dscfill [sim %s] 起動から %.0f 秒: 埋めた粒 %llu (%.1f MB、違った %llu)、頼んだ 要る時 %llu / 先に %llu、"
		"残り %zu、1 粒 平均 %.2f ms。帯の中で 4KB で置いたページ %llu、置く時に穴にした粒 %llu、埋まっていない粒への "
		"shadow_same %llu、arch 層の写し直し %llu 回 (%.1f ms)\n", label, ms / 1000.0, (unsigned long long)sim_filled_n,
		(double)sim_filled_n * 64.0 / 1024.0, (unsigned long long)sim_fill_bad, (unsigned long long)sim_req_demand,
		(unsigned long long)sim_req_pre, (qd.n - qd.head) + (qp.n - qp.head), ph.blocks ? ph.sum_ms / (double)ph.blocks : 0.0,
		(unsigned long long)uproc_sim_pages(), (unsigned long long)uproc_sim_holes(),
		(unsigned long long)shadow_sim_same_unfilled(), (unsigned long long)shadow_arch_stat(sid, 17),
		(double)shadow_arch_stat(sid, 18) / 1e6);
	if (shadow_is_band(sid)) {
		extern void uproc_sim_why(uint64_t out[4]);
		uint64_t w[4];
		uproc_sim_why(w);
		eprintf("ydkd-xnu: dscfill [band %s]: 4KB で置いたページの訳: 書き換えのある粒 %llu、表がまだ %llu、単位が無い %llu、ページが揃って"
			"いない %llu\n", label, (unsigned long long)w[0], (unsigned long long)w[1], (unsigned long long)w[2], (unsigned long long)w[3]);
	}
	ReleaseSRWLockShared(&lk);
}

/* 終わり (main.c の host_exit): 様子を出し、頼んだ順を YDK_DSCFILL_ORDER_OUT に書く */
void dscfill_finish(void)
{
	if (on() != 2)
		return;
	dscfill_status("終わり");
	const char *path = getenv("YDK_DSCFILL_ORDER_OUT");
	if (!path || !*path || !norder)
		return;
	FILE *f = fopen(path, "wb");
	if (f) {
		fwrite(order, 4, norder, f);
		fclose(f);
		eprintf("ydkd-xnu: dscfill: 頼んだ順 %zu 個を書いた: %s\n", norder, path);
	}
}

/* ---- 共通 ---- */

/* 影が使えるようになるのを待ち、確かめなら段 A を積む、sim なら先に埋める順を積む */
static DWORD WINAPI planner(void *arg)
{
	(void)arg;
	ULONGLONG t0 = GetTickCount64();
	int32_t s = 0;
	while (!(s = shadow_sid_of(g_uuid)) && GetTickCount64() - t0 < 600000)
		Sleep(mode == 2 ? 20 : 200);
	if (!s) {
		eprintf("ydkd-xnu: dscfill: 影が使えるようにならない。読ませない\n");
		return 0;
	}
	if (mode == 2) {
		AcquireSRWLockExclusive(&lk);
		if (!sid) {
			ngrp = hostfs_dsc_group(g_uuid, grp, 64);
			sid = s; /* これで dscfill_want が頼みを受ける */
		}
		ReleaseSRWLockExclusive(&lk);
		sim_prefill();
		return 0;
	}
	ngrp = hostfs_dsc_group(g_uuid, grp, 64);
	/* 確かめ: 組のファイルが全部届くのを少し待つ (dyld は組の全部の署名を足してから写す) */
	for (int t = 0; t < 100; t++) {
		AcquireSRWLockShared(&lk);
		int n = 0;
		for (int i = 0; i < nrefs; i++)
			n += !memcmp(refs[i].uuid, g_uuid, 16);
		ReleaseSRWLockShared(&lk);
		if (n >= ngrp)
			break;
		Sleep(100);
	}
	sid = s;
	size_t nb = 0;
	uint64_t *blocks = list_blocks(&nb);
	if (!blocks) {
		uint64_t fo, sz;
		size_t cap = 0;
		for (uint32_t i = 0; shadow_main_map(sid, i, &fo, &sz) == 0; i++)
			for (uint64_t b = 0; b < sz; b += GRAN) {
				if (nb == cap) {
					cap = cap ? cap * 2 : 65536;
					uint64_t *p = realloc(blocks, cap * 8);
					if (!p)
						return 0;
					blocks = p;
				}
				blocks[nb++] = fo + b;
			}
	}
	struct queue qa = {0}, qr = {0};
	struct req r;
	for (size_t i = 0; i < nb; i++)
		if (make_req(blocks[i], 0, &r) == 0)
			push(i % 10 == 0 ? &qa : &qr, &r);
	free(blocks);
	AcquireSRWLockExclusive(&lk);
	rest = qr.a;
	nrest = qr.n;
	start_phase('A', qa.a, qa.n);
	ReleaseSRWLockExclusive(&lk);
	kick();
	return 0;
}

static int64_t ref(const uint8_t *head, uint64_t size)
{
	uint8_t u[16];
	int fi = hostfs_dsc_find(head, size, u);
	if (fi < 0)
		return -1;
	int start = 0;
	AcquireSRWLockExclusive(&lk);
	int have = 0;
	for (int i = 0; i < nrefs; i++)
		have |= refs[i].fi == (uint32_t)fi;
	if (!have && nrefs < MAX_REF) {
		refs[nrefs].fi = (uint32_t)fi;
		memcpy(refs[nrefs].uuid, u, 16);
		nrefs++;
	}
	if (!planner_started) {
		planner_started = 1;
		memcpy(g_uuid, u, 16);
		start = 1;
	}
	ReleaseSRWLockExclusive(&lk);
	if (start) {
		HANDLE t = CreateThread(NULL, 0, planner, NULL, 0, NULL);
		if (t)
			CloseHandle(t);
	}
	return fi;
}

static int64_t next(struct ydk_dscfill_req *out)
{
	AcquireSRWLockExclusive(&lk);
	int r = 0;
	struct queue *q = qd.head < qd.n ? &qd : qp.head < qp.n ? &qp : NULL;
	int slot = -1;
	for (int i = 0; i < INFLIGHT && slot < 0; i++)
		if (!infl_used[i])
			slot = i;
	if (q && slot >= 0 && (mode == 2 || ph.running)) {
		infl[slot] = q->a[q->head++];
		infl_used[slot] = 1;
		out->slot = infl[slot].fi;
		out->len = infl[slot].len;
		out->off = infl[slot].off;
		QueryPerformanceCounter(&infl_take[slot]);
		r = 1;
	}
	ReleaseSRWLockExclusive(&lk);
	return r;
}

static int64_t data(uint32_t fi, uint64_t off, const uint8_t *buf, uint64_t len)
{
	/* 頼みと合うかを見て取り出す (錠は短く)。読みに掛かった時間もここで */
	AcquireSRWLockExclusive(&lk);
	int slot = -1;
	for (int i = 0; i < INFLIGHT && slot < 0; i++)
		if (infl_used[i] && infl[i].fi == fi && infl[i].off == off)
			slot = i;
	if (slot < 0) {
		ReleaseSRWLockExclusive(&lk);
		return -1;
	}
	struct req c = infl[slot];
	double ms = ms_since(infl_take[slot]);
	ReleaseSRWLockExclusive(&lk);
	/* page_patch に通して影と比べる (錠の外。枠ごとの場所を使い、終わってから枠を空ける) */
	uint8_t *pg = infl_pg[slot];
	uint64_t same = 0, diff = 0, patched = 0, prepatched = 0, miss = 0, outside = 0;
	if (len) {
		uint64_t fsize = hostfs_file_size(fi);
		for (uint64_t k = 0; k < len; k += 4096) {
			uint64_t n = len - k < 4096 ? len - k : 4096;
			memset(pg, 0, sizeof pg);
			memcpy(pg, buf + k, n);
			int32_t pr = hostfs_page_patch((uint64_t)(uintptr_t)pg, off + k, fsize);
			if (pr == 1)
				patched++;
			else if (pr == 0 && hostfs_has_patch(fi, off + k, n))
				prepatched++; /* 表に書き換えがあるのに当たらない = ゲストで書き換え済み */
			else if (pr == -2)
				miss++;
			uint32_t at = 0;
			/* sparse: 比べる相手 (丸ごとの影) は無い。書き換え漏れ (-2) の無いページだけ影のファイルに書く */
			/* band: 読んだページは band に入り、arch 層が揃った印を付ける (書く所も比べる相手も無い) */
			int sm = shadow_is_band(sid) ? 1
				 : sparse ? (pr == -2 ? 0 : shadow_fill_write(sid, c.foff + k, pg, n) == 0 ? 1 : -1)
					  : shadow_cmp(sid, c.foff + k, pg, n, &at);
			if (sm < 0) {
				outside++;
			} else if (sm) {
				same++;
			} else {
				diff++;
				if (InterlockedIncrement(&ndiff_logged) <= 16)
					eprintf("ydkd-xnu: dscfill: 違う: 影の位置 %#llx (%s +%#llx) +%#x: ゲスト %02x、page_patch %d\n",
						(unsigned long long)(c.foff + k), hostfs_file_win(fi), (unsigned long long)(off + k), at, pg[at],
						(int)pr);
			}
		}
	}
	int ok = len && !diff && !outside;
	if (mode == 2 && ok)
		shadow_set_filled(sid, c.g); /* 埋まった: 次の ushadow_sync からビューに入る */
	AcquireSRWLockExclusive(&lk);
	infl_used[slot] = 0;
	ph.blocks++;
	ph.sum_ms += ms;
	if (ms > ph.max_ms)
		ph.max_ms = ms;
	ph.readfail += !len;
	ph.same += same;
	ph.diff += diff;
	ph.patched += patched;
	ph.prepatched += prepatched;
	ph.miss += miss;
	ph.outside += outside;
	QueryPerformanceCounter(&ph.t_last);
	if (mode == 2) {
		if (ok) {
			sim_filled_n++;
			if (sim_filled_n % 2000 == 0)
				eprintf("ydkd-xnu: dscfill [sim]: 埋めた粒 %llu (%.1f MB)、起動から %.1f 秒\n", (unsigned long long)sim_filled_n,
					(double)sim_filled_n * 64.0 / 1024.0, ms_since(t_boot) / 1000.0);
		} else {
			sim_fill_bad++;
		}
	} else if (qd.head >= qd.n) {
		ph.running = 0;
		report();
	}
	ReleaseSRWLockExclusive(&lk);
	return 0;
}

int64_t dscfill_ingest(uint32_t phase, uint64_t a, uint64_t b, uint64_t c, uint64_t d)
{
	if (!on())
		return phase == YDK_INGEST_DSC_BOX ? 0 : -1;
	switch (phase) {
	case YDK_INGEST_DSC_REF:
		return ref((const uint8_t *)(uintptr_t)a, b);
	case YDK_INGEST_DSC_BOX:
		return (int64_t)(uintptr_t)&box;
	case YDK_INGEST_DSC_NEXT:
		return next((struct ydk_dscfill_req *)(uintptr_t)a);
	case YDK_INGEST_DSC_DATA:
		return data((uint32_t)a, b, (const uint8_t *)(uintptr_t)c, d);
	}
	return -1;
}
