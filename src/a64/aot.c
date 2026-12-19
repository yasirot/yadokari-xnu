/*
 * SPDX-License-Identifier: MIT
 *
 * AOT: 変換したコード (jit.c) をファイルに取っておき、次からは変換せずに使う (jit.h、internal/design/arm64.md の段 5)。
 *
 * - 単位は 4 KB のページ。変換の結果はページの中身だけで決まるので、鍵はページの中身そのもの: ファイルには中身も入れておき、使う前に
 *   4,096 バイトを全部比べる。UUID も slide も要らず、どのプロセスのどの番地でも使い回せる。中身が違えば使わない
 * - 変換器を作り直したら (stamp)、CPU の機能が違えば (feat)、前のファイルは使わずに作り直す
 * - 書くのは後ろへの追記だけ。塊を書き終えてから表 (slot) を指し替えるので、読む側は錠を取らない。塊ごとに検査値を持ち、合わなければ
 *   使わずに変換し直す。同じページがもうあれば、その中身に足して書き直す (pack)。前の塊は残り、次に macOS を起こす時に詰め直す (aottidy.c)
 * - よく使うページの一覧 (hot。2026-12-17): 3 つ以上のプロセスが使った共有キャッシュのページを、番地 (キャッシュの頭から) と鍵の組で覚える。作り置きの
 *   ydkproc が、使ったプロセスの多い順に HOT_LOAD 枚を先に入れておくと、exec の後も fork の子もほとんど変換せずに始まる。キャッシュの番地と UUID が
 *   変われば空からやり直し、使う側も初めて使う時に UUID を比べる (a64_hot_check)
 * - 先に入れたページは、本当に使われたかが分からない。数えるのは何も先に入れていないプロセスだけで、新しく作る HOT_SAMPLE 個に 1 個をそうする
 *   (使い回しで戻る時に、ふつうのものになる)
 * - ほかのプロセスの書いたコードを動かすことになる。このファイルを書けるのは ydkd-xnu と同じ Windows の利用者だけで、arm64 のプロセスも
 *   その利用者の権限で動いているので、守りの境目は増えも減りもしない
 */
#include "jit_int.h"
#include "aot_file.h"
#include <stdio.h>
#include <stdlib.h>
#include <x86intrin.h>

#define HOT_MIN 3                   /* これだけのプロセスが使ったら一覧に入れる */
/*
 * 前もって入れる枚数。窓のあるアプリはどれも 1,000 枚ほどを共通に使い、数が横並びになるので、512 枚では起動で必ず使うものの 1/3 がこぼれた。
 * ふだんの macOS で出来た一覧を小さな環境で使って、posix_spawn は 512 枚 10.4 ms、1,024 枚 9.2 ms、2,048 枚 9.5 ms。多いほど使い回しの掃除が
 * 重くなる (ydkproc の中が 1.6、1.6、3.4 ms)
 */
#define HOT_LOAD 1024
#define HOT_SAMPLE 8
#define HOT_STALE 8                 /* 数えたプロセスがこれだけ増えたら、使い回す時に選び直す */
#define HOT_CODE ((size_t)12 << 20) /* 前もって入れるコードの大きさの上限 */
#define REGION_LEN 0x180000000ull   /* 共有キャッシュの長さの上限 (arm64 の共有領域) */

static struct hot *hot; /* 読み書きするビュー */
static HANDLE fh = INVALID_HANDLE_VALUE;
static const u8 *view;
static u64 view_size;
static u64 view_resv; /* ビューの後ろまで押さえてある番地の長さ (0 なら、伸びた分は見られない) */
static int hot_old;   /* 前もって入れたページより新しいものが、ファイルにある */
#define VIEW_MAX ((u64)2 << 30)
typedef PVOID(WINAPI *va2_t)(HANDLE, PVOID, SIZE_T, ULONG, ULONG, void *, ULONG);
typedef PVOID(WINAPI *mv3_t)(HANDLE, HANDLE, PVOID, ULONG64, SIZE_T, ULONG, ULONG, void *, ULONG);
#define HEAD ((const struct head *)(const void *)view)
#define SLOT ((const struct slot *)(const void *)(view + 4096))

static const u8 *dview; /* 共有キャッシュの分のファイル (読む側) */
static int dsc_writing;  /* 同じく、作っている最中 (a64_dsc_create から a64_dsc_finish まで) */
int a64_aot_on(void)
{
	return view != NULL || dview != NULL || dsc_writing;
}

/* 表の場所。hash の欄か、空きの欄。無ければ -1 */
static i64 slot_of(u64 h)
{
	for (u32 k = 0, s = (u32)(h >> 40) & (SLOTS - 1); k < 256; k++, s = (s + 1) & (SLOTS - 1)) {
		u64 v = __atomic_load_n(&SLOT[s].hash, __ATOMIC_ACQUIRE);
		if (v == h || !v)
			return s;
	}
	return -1;
}
/*
 * 先に開いた後でファイルが伸びた分を、ビューのすぐ後ろに足す。見えないままだと、新しい所に書き直されたページが全部「無い」になり、変換し直して、
 * 中身の少ないものを書き足していた (2026-12-17)。jit_lock の中で
 */
static int view_grow(void)
{
	LARGE_INTEGER z;
	if (!view_resv || !GetFileSizeEx(fh, &z) || (u64)z.QuadPart <= view_size || (view_size & 0xffff))
		return 0;
	u64 len = ((u64)z.QuadPart < view_resv ? (u64)z.QuadPart & ~(u64)0xffff : view_resv) - view_size;
	mv3_t mv3 = (mv3_t)(void *)GetProcAddress(GetModuleHandleA("kernelbase.dll"), "MapViewOfFile3");
	u8 *at = (u8 *)(uintptr_t)view + view_size;
	HANDLE m = len ? CreateFileMappingA(fh, NULL, PAGE_READONLY, 0, 0, NULL) : NULL;
	if (!m)
		return 0;
	int ok = (view_size + len == view_resv || VirtualFree(at, len, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER)) &&
		 mv3(m, GetCurrentProcess(), at, view_size, len, MEM_REPLACE_PLACEHOLDER, PAGE_READONLY, NULL, 0) == at;
	CloseHandle(m);
	if (ok)
		__atomic_store_n(&view_size, view_size + len, __ATOMIC_RELEASE);
	else
		view_resv = 0;
	return ok;
}
/* bytes が NULL なら、中身は鍵だけで見分ける (a64_aot_preload) */
static const struct chunk *chunk_of(const u8 *bytes, u64 h)
{
	i64 s = slot_of(h);
	if (s < 0 || SLOT[s].hash != h)
		return NULL;
	u64 off = __atomic_load_n(&SLOT[s].off, __ATOMIC_ACQUIRE);
	if (off < DATA_OFF || (off & 63) || (off + sizeof(struct chunk) > view_size && (!view_grow() || off + sizeof(struct chunk) > view_size)))
		return NULL;
	const struct chunk *c = (const struct chunk *)(const void *)(view + off);
	if (c->magic == CHUNK_MAGIC && off + c->size > view_size)
		view_grow();
	if (c->magic != CHUNK_MAGIC || c->size < CHUNK_PAGE || c->body != CHUNK_PAGE || off + c->size > view_size || (u64)c->code_off + c->code_size > c->size ||
	    (bytes && memcmp(c + 1, bytes, 4096)))
		return NULL;
	if (hash64(&c->nblk, c->size - offsetof(struct chunk, nblk)) != c->check)
		return NULL;
	return c;
}
#define UP8(n) (((n) + 7) & ~(size_t)7)
/* 共通の部分への差の 4 バイト (at)。ファイルの中では共通の部分の頭からの位置で、置く時 (load) に at からの差に直し、書く時に戻す */
static void rel_s(u8 *x, const u8 *at, int load) /* x: 直すバイト、at: そのバイトが走る時にある番地 */
{
	u32 v;
	memcpy(&v, x, 4);
	v = load ? (u32)((u64)(uintptr_t)jit_base + v - (u64)(uintptr_t)at) : (u32)((u64)(uintptr_t)at + v - (u64)(uintptr_t)jit_base);
	memcpy(x, &v, 4);
}

static u64 lc_room, lc_copy, lc_fix, lc_pub, lc_relink; /* load_chunk の内訳 (調べ) */
static int load_chunk(struct jpage *pg, const struct chunk *c)
{
	u64 l0 = __rdtsc();
	if (!jit_room(c->code_size + 128))
		return 0;
	u64 l1 = __rdtsc();
	lc_room += l1 - l0;
	u8 *code = (u8 *)(((uintptr_t)jit_ptr + 63) & ~(uintptr_t)63);
	memcpy(code, (const u8 *)c + c->code_off, c->code_size);
	u64 l2 = __rdtsc();
	lc_copy += l2 - l1;
	const u8 *p = (const u8 *)c + c->body;
	struct jblk *b = jit_meta(c->nblk * sizeof *b);
	if (!b)
		return 0;
	for (u32 k = 0; k < c->nblk; k++) {
		const struct cblk *cb = (const struct cblk *)(const void *)p;
		struct jlink *lk = cb->nlink ? jit_meta(cb->nlink * sizeof *lk) : NULL;
		if (cb->nlink && !lk)
			return 0;
		/* 読むだけの並びは、ファイルのビューをそのまま指す (aot_file.h の cblk の並び) */
		b[k] = (struct jblk){.pc = pg->base + 4ull * cb->idx, .host = code + cb->host, .size = cb->size, .n = cb->n, .nlink = cb->nlink, .nent = cb->nent, .nmap = cb->nmap, .nrel = cb->nrel,
				     .from_aot = 1, .link = lk, .map = (u8 *)(uintptr_t)cblk_map(cb), .ent = (u8 *)(uintptr_t)cblk_ent(cb), .rel = (u8 *)(uintptr_t)cblk_rel(cb)};
		/*
		 * つなぐ所。帳簿の並び (jit_int.h の jlink) は、口のある分が前、BL の call が後ろ (どちらも site の小さい順)。
		 * 口のある分は、ファイルの link の並びから (aot_file.h)。口の call と、BL の call (共通の口へ) も、ここで置く番地に直す
		 */
		i64 dict[LINK_DICT];
		u32 nd = 0, site = 0, nstub = 0;
		const u8 *q = cblk_link(cb), *const qe = q + cb->nlinkb;
		while (q < qe) {
			const u32 d = uv_get(&q);
			site += d;
			if ((nstub && !d) || d > 0xffff || site < 1 || site + 4 > cb->size || q >= qe || nstub >= cb->nlink || jlink_is_call(b[k].host, site))
				return 0;
			u32 v = uv_get(&q);
			i64 t;
			if (v & 1) {
				if (v >> 1 >= nd)
					return 0;
				t = dict[v >> 1];
			} else {
				v >>= 1;
				t = (i64)(i32)(v >> 1 ^ -(v & 1)) * 4;
				if (nd < LINK_DICT)
					dict[nd++] = t;
			}
			lk[nstub++] = (struct jlink){.site = site, .target = pg->base + (u64)t, .from = &b[k]};
		}
		if (nstub * JSTUB > cb->size)
			return 0;
		b[k].nstub = (u16)nstub;
		/* BL の call は、ファイルの link に無い: 場所は map から (JMAP_CALL の命令のコードの終わりの 6 バイトが「call rel32、pop」)、行き先は、その rel32 の所に入れてある */
		u32 ic = nstub, end = 0;
		struct jmit mp = {b[k].map, 0};
		for (u32 m = 0; m < cb->n; m++) {
			u32 form;
			end += jmap_get(&mp, &form);
			if (form != JMAP_CALL)
				continue;
			if (ic >= cb->nlink || end < 6 || end > cb->size || !jlink_is_call(b[k].host, end - 5))
				return 0;
			i32 w;
			memcpy(&w, b[k].host + end - 5, 4);
			lk[ic++] = (struct jlink){.site = end - 5, .target = pg->base + (u64)((i64)w * 4), .from = &b[k]};
		}
		if (ic != cb->nlink)
			return 0;
		for (u32 m = 0; m < cb->nlink; m++) {
			u8 *const at = b[k].host + lk[m].site;
			if (m < nstub) { /* 口はコードの終わりに、link の順に並ぶ */
				lk[m].stub = cb->size - JSTUB * (nstub - m);
				rel_s(b[k].host + lk[m].stub + 1, b[k].host + lk[m].stub + 1, 1);
			} else {
				const u32 d = (u32)(jit_linkcall - (at + 4));
				memcpy(at, &d, 4);
			}
		}
		u32 off = 0;
		for (const u8 *r = b[k].rel, *const re = r + cb->nrel; r < re;) {
			int pc = jrel_get(&r, &off);
			if (off + (pc ? 8u : 4u) > cb->size)
				return 0;
			u8 *at = b[k].host + off;
			if (pc) {
				u64 v;
				memcpy(&v, at, 8);
				v += pg->base;
				memcpy(at, &v, 8);
			} else {
				rel_s(at, at, 1);
			}
		}
		p += cblk_size(cb);
	}
	jit_ptr = code + c->code_size;
	u64 l3 = __rdtsc();
	lc_fix += l3 - l2;
	for (u32 k = 0; k < c->nblk; k++)
		jit_publish(&b[k]);
	u64 l4 = __rdtsc();
	lc_pub += l4 - l3;
	jit_relink(b, c->nblk);
	lc_relink += __rdtsc() - l4;
	a64_jstat.aot_pages++;
	a64_jstat.aot_blocks += c->nblk;
	return (int)c->nblk;
}

/* --- 共有キャッシュの分のファイル (aot_file.h の dhead)。読むだけ --- */
static char dsc_dir[MAX_PATH];
static u64 dview_size, dsc_va; /* dsc_va: このプロセスの共有キャッシュの頭 */
static u8 dsc_uuid[16];
volatile long a64_dsc_state; /* 1: 置き場は決まっているが、まだ開いていない (find が a64_dsc_probe を呼ぶ) */
const char *a64_dsc_why;
#define DHEAD ((const struct dhead *)(const void *)dview)

int a64_dsc_vdir(const char *root, char *out, size_t n)
{
	size_t l = strlen(root);
	while (l && (root[l - 1] == '\\' || root[l - 1] == '/'))
		l--;
	int k = snprintf(out, n, "%.*s\\v%016llx-%02x\\dsc", (int)l, root, (unsigned long long)jit_stamp(), (unsigned)jit_feat);
	return jit_base && l && k > 0 && (size_t)k < n;
}
void a64_dsc_dir(const char *dir)
{
	if (snprintf(dsc_dir, sizeof dsc_dir, "%s", dir) >= (int)sizeof dsc_dir)
		dsc_dir[0] = 0;
	a64_dsc_why = dsc_dir[0] ? "まだ開いていない (共有キャッシュの場所を聞いていない)" : NULL;
	InterlockedExchange(&a64_dsc_state, dsc_dir[0] && !dview);
}
/*
 * path のファイルを、頭が va にある共有キャッシュ (uuid) の分として使う。1: 使える。変換器 (stamp、feat) か UUID が違えば使わない。
 * 前に開いたビューは外さない (そこを指すブロックの表が残っているかもしれない。キャッシュが替わるのは、ふつう起こらない)。
 * 2 つ目は、もう 1 つの決めた番地に写す (下)
 */
int a64_dsc_attach(const char *path, u64 va, const u8 *uuid)
{
	if (dview && dsc_va == va && !memcmp(dsc_uuid, uuid, 16))
		return 1;
	if (!jit_base)
		return 0;
	if (jit_bbase && jit_bbase != va) {
		/* 前の基点で作ったコード (前のファイルの分) が残っているかもしれない。キャッシュの番地が替わるのは、ふつう起こらない (同じ起動の間は同じ) */
		a64_dsc_why = "共有キャッシュの番地が前と違う (基点を替えられない)";
		return 0;
	}
	if (dview) { /* 違うキャッシュか、違う番地: 前のファイルは、もう引かない */
		AcquireSRWLockExclusive(&jit_lock);
		dview = NULL;
		ReleaseSRWLockExclusive(&jit_lock);
	}
	HANDLE f = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
	if (f == INVALID_HANDLE_VALUE) {
		a64_dsc_why = "この共有キャッシュ (UUID) のファイルが無い";
		return 0;
	}
	LARGE_INTEGER z;
	HANDLE m = GetFileSizeEx(f, &z) && z.QuadPart >= (LONGLONG)DSC_INDEX ? CreateFileMappingA(f, NULL, PAGE_READONLY, 0, 0, NULL) : NULL;
	/* ゲストの番地とぶつからないように、コードの置き場の後ろ (a64.aot のビューのさらに後ろ) に */
	/*
	 * 置くのは決めた番地だけ (置き場の頭 + 16 GB、2 つ目のキャッシュなら + 48 GB。どちらも 32 GB まで)。ydkd-xnu が ydkproc を使い回す時に、この帯を外さない
	 * (uproc.c の REUSE_A64_DSC_*)。前は置けない時に番地を選ばずに写していて、ゲストの番地に入るおそれがあり、使い回しで外されもした
	 */
	const u8 *v = m ? MapViewOfFileEx(m, FILE_MAP_READ, 0, 0, 0, jit_base + ((size_t)16 << 30)) : NULL;
	if (m && !v && (u64)z.QuadPart <= (32ull << 30))
		v = MapViewOfFileEx(m, FILE_MAP_READ, 0, 0, 0, jit_base + ((size_t)48 << 30));
	if (m)
		CloseHandle(m);
	CloseHandle(f);
	const struct dhead *h = (const struct dhead *)(const void *)v;
	if (!v || h->magic != DSC_MAGIC || h->stamp != jit_stamp() || h->feat != (u32)jit_feat || memcmp(h->uuid, uuid, 16) || h->used > (u64)z.QuadPart ||
	    dsc_data(h->npages) > h->used) {
		a64_dsc_why = !v ? "写せない" : h->magic != DSC_MAGIC ? "形が違うか、作りかけ" : h->stamp != jit_stamp() || h->feat != (u32)jit_feat ? "変換器が違う (作り直しが要る)"
			    : memcmp(h->uuid, uuid, 16) ? "UUID が違う" : "大きさが合わない";
		if (v)
			UnmapViewOfFile(v);
		return 0;
	}
	a64_dsc_why = "開いた";
	a64_jit_bbase(va, jit_bemit); /* ファイルのコードは、基点がキャッシュの頭のつもりで作ってある (jit.h の a64_jit_bbase) */
	AcquireSRWLockExclusive(&jit_lock);
	dview = v;
	dview_size = h->used;
	dsc_va = va;
	memcpy(dsc_uuid, uuid, 16);
	/* この後、範囲の内でふつうに変換するブロックは、頭で戻り番地の積みすぎを見る (jit.c の ras_check: ファイルのコードは、呼ぶ側で見ない) */
	const int first = !jit_bspan;
	if (((u64)h->npages << 12) > jit_bspan)
		jit_bspan = (u64)h->npages << 12;
	ReleaseSRWLockExclusive(&jit_lock);
	if (first) /* 開く前に範囲の内で変換したブロックがあれば (ふつうは無い)、作り直させる */
		a64_jit_inval(va, (u64)h->npages << 12);
	InterlockedExchange(&a64_dsc_state, 0);
	return 1;
}
static int dsc_attach_uuid(u64 va, const u8 *uuid)
{
	char path[MAX_PATH + 48];
	int n = snprintf(path, sizeof path, "%s\\", dsc_dir);
	for (int k = 0; k < 16; k++)
		n += snprintf(path + n, sizeof path - (size_t)n, "%02x", uuid[k]);
	snprintf(path + n, sizeof path - (size_t)n, ".aot");
	return a64_dsc_attach(path, va, uuid);
}
/* ページ base (このプロセスの番地) の塊。中身のハッシュが h のものだけ。jit_lock の中で */
static const struct chunk *dsc_chunk(u64 base, u64 h)
{
	if (!dview || base < dsc_va || (base - dsc_va) >> 12 >= DHEAD->npages)
		return NULL;
	u32 i;
	memcpy(&i, dview + DSC_INDEX + 4 * ((base - dsc_va) >> 12), 4);
	u64 off = (u64)i << 6;
	if (!i || off + CHUNK_HASH > dview_size)
		return NULL;
	const struct chunk *c = (const struct chunk *)(const void *)(dview + off);
	u64 key;
	memcpy(&key, c + 1, 8);
	if (c->magic != CHUNK_MAGIC || c->body != CHUNK_HASH || c->size < CHUNK_HASH || off + c->size > dview_size || (u64)c->code_off + c->code_size > c->size || key != h)
		return NULL;
	if (hash64(&c->nblk, c->size - offsetof(struct chunk, nblk)) != c->check)
		return NULL;
	return c;
}

/* 読み込みの内訳 (調べ。a64run.c が YDK_A64_STAT=1 の時に a64_aot_detail で出す): hash、塊を引く、写してつなぐ の rdtsc */
static u64 ld_hash, ld_find, ld_load, ld_n;
void a64_aot_detail(void *file)
{
	fprintf(file, "a64aot: 読み込み %llu ページ: hash %.2f ms、塊を引く %.2f ms、写してつなぐ %.2f ms (置き場 %.2f、写す %.2f、直す %.2f、表に入れる %.2f、つなぐ %.2f)\n", (unsigned long long)ld_n, (double)ld_hash / 3.9e6, (double)ld_find / 3.9e6, (double)ld_load / 3.9e6,
		(double)lc_room / 3.9e6, (double)lc_copy / 3.9e6, (double)lc_fix / 3.9e6, (double)lc_pub / 3.9e6, (double)lc_relink / 3.9e6);
}
int a64_aot_load(struct jpage *pg, const u8 *bytes)
{
	u64 t0 = __rdtsc(), h = hash64(bytes, 4096), th = __rdtsc();
	ld_hash += th - t0;
	ld_n++;
	/*
	 * 共有キャッシュの分が先 (ページを丸ごと変換してある)。そこから入れたページは a64.aot に書かない (pg->dsc): 中身はハッシュでしか確かめて
	 * いないので、ゲストの作った同じハッシュのページの写しと一緒に a64.aot に入れば、ほかのプロセスに渡ってしまう。実行中に足される入口は
	 * 少ない (cmpa.sh の 1 回で 13 個) ので、毎回変換し直す
	 */
	const struct chunk *c = dsc_chunk(pg->base, h);
	const int dsc = c != NULL;
	if (!c && view)
		c = chunk_of(bytes, h);
	u64 tf = __rdtsc();
	ld_find += tf - th;
	int r = 0;
	if (c)
		r = load_chunk(pg, c);
	else
		a64_jstat.aot_miss++;
	ld_load += __rdtsc() - tf;
	pg->dsc = dsc && r > 0;
	a64_jstat.dsc_pages += pg->dsc;
	a64_jstat.aot_tsc += __rdtsc() - t0;
	return r;
}

/* --- よく使うページ --- */
volatile long a64_hot_state;
u64 a64_hot_lo, a64_hot_hi;
static u64 hot_va, region_va;
static u8 hot_uuid[16];
static LONG hot_at, hot_gen; /* 先に入れた枚数 (0 なら、このプロセスは数える係)、その時の hot->gen */

/* 候補の欄。make なら、無い時に作る */
static volatile LONG *cand_of(u64 rel, u64 hash, int make)
{
	u64 m = (rel ^ hash) * 0x9fb21c651e98df25ull;
	LONG tag = (LONG)((u32)(m >> 32) | 1);
	for (u32 k = 0, i = (u32)(m >> 16) & (HOT_CAND - 1); k < 16; k++, i = (i + 1) & (HOT_CAND - 1)) {
		LONG t = hot->cand[i].tag;
		if (!t && !make)
			return NULL;
		if (!t)
			t = InterlockedCompareExchange(&hot->cand[i].tag, tag, 0), t = t ? t : tag;
		if (t == tag)
			return &hot->cand[i].count;
	}
	return NULL;
}
static int by_count(const void *a, const void *b)
{
	u64 x = *(const u64 *)a, y = *(const u64 *)b;
	return x < y ? 1 : x > y ? -1 : 0;
}
/* 使ったプロセスの多い順に。同じ数なら、先に一覧に入ったもの (起動で先に触るもの) から */
int a64_aot_preload(void)
{
	static u64 key[HOT_N];
	if (!view || !hot || hot_at || a64_hot_state == 2)
		return 0;
	u64 va = hot->va, lo = ~0ull, hi = 0;
	LONG n = hot->n, gen = hot->gen;
	int got = 0;
	if (!va || n <= 0)
		return 0;
	n = n > HOT_N ? HOT_N : n;
	memcpy(hot_uuid, hot->uuid, 16);
	/* 共有キャッシュの分のファイルも、一覧の覚えている番地と UUID で先に開く (本当に同じキャッシュかは、a64_hot_check が初めて使う時に見る) */
	if (dsc_dir[0])
		dsc_attach_uuid(va, hot_uuid);
	AcquireSRWLockExclusive(&jit_lock);
	for (LONG i = 0; i < n; i++) {
		const volatile LONG *c = cand_of(hot->list[i].rel, hot->list[i].hash, 0);
		key[i] = (u64)(u32)(c ? *c : 0) << 32 | (u32)(HOT_N - 1 - i);
	}
	qsort(key, (size_t)n, sizeof *key, by_count);
	for (LONG k = 0; k < n && got < HOT_LOAD && (size_t)(jit_ptr - jit_stubs_end) < HOT_CODE; k++) {
		u32 i = HOT_N - 1 - (u32)key[k];
		u64 h = hot->list[i].hash, a = va + hot->list[i].rel;
		const struct chunk *c = h ? dsc_chunk(a, h) : NULL;
		if (!c && h)
			c = chunk_of(NULL, h);
		struct jpage *pg = c ? jit_page(a, 1) : NULL;
		if (!pg || pg->first)
			continue;
		pg->aot_tried = pg->hot = 1;
		/* dsc のファイルの塊は中身の写しを持たない: ハッシュだけ覚え、新しい入口が要る時に今の中身と比べる (a64_aot_same) */
		pg->bytes = c->body == CHUNK_PAGE ? (u8 *)(uintptr_t)(c + 1) : NULL;
		pg->khash = c->body == CHUNK_PAGE ? 0 : h;
		pg->dsc = c->body != CHUNK_PAGE;
		if (load_chunk(pg, c) <= 0)
			continue;
		a64_jstat.dsc_pages += pg->dsc;
		lo = a < lo ? a : lo;
		hi = a + 4096 > hi ? a + 4096 : hi;
		got++;
	}
	if (got) {
		hot_va = va;
		hot_at = got;
		hot_gen = gen;
		a64_hot_lo = lo;
		a64_hot_hi = hi;
		a64_jstat.hot_pages += (u64)got;
		InterlockedExchange(&a64_hot_state, 1);
	}
	ReleaseSRWLockExclusive(&jit_lock);
	return got;
}
/* 新しく作った ydkproc で。HOT_SAMPLE 個に 1 個は数える係にして、何も入れない */
void a64_aot_warm(void)
{
	if (view && hot && InterlockedIncrement(&hot->made) % HOT_SAMPLE)
		a64_aot_preload();
}
int a64_aot_recycle(void)
{
	/* ファイルがビューより伸び、後ろに足せない: 新しい変換が見えないので、使い回さずに作り直す (64 MB ごと) */
	if (view && !view_resv && HEAD->used > view_size)
		return 0;
	int keep = !hot_at || (!hot_old && hot->va == hot_va && !memcmp(hot->uuid, hot_uuid, 16) && (u32)(hot->gen - hot_gen) < HOT_STALE);
	region_va = 0;
	keep = a64_jit_rewind(keep);
	if (keep < 0)
		return 0;
	if (!keep)
		hot_at = 0;
	hot_old = 0;
	InterlockedExchange(&a64_hot_state, hot_at ? 1 : 0);
	a64_aot_preload();
	a64_jit_mark();
	return 1;
}

static int is_cache(u64 va, const u8 *uuid)
{
	const u8 *g = (const u8 *)(uintptr_t)va;
	u8 h[0x68];
	memcpy(h, g, sizeof h); /* ゲストのメモリ (フォルトすれば XNU が置く) */
	return !memcmp(h, "dyld_v1  arm64e", 16) && !memcmp(h + 0x58, uuid, 16);
}
void a64_hot_check(void)
{
	if (is_cache(hot_va, hot_uuid)) {
		InterlockedCompareExchange(&a64_hot_state, 2, 1);
	} else if (InterlockedCompareExchange(&a64_hot_state, 0, 1) == 1) {
		a64_jit_inval(a64_hot_lo, a64_hot_hi - a64_hot_lo);
	}
}

/*
 * 前もって入れた共有キャッシュのページ (中身の写しが無く、ハッシュだけ覚えている) に新しい入口が要る時: 今の中身 page が同じか。
 * 写しは持たせない: dsc のファイルから入れたページは a64.aot に書かないので、要らない
 */
int a64_aot_same(struct jpage *pg, const u8 *page)
{
	return hash64(page, 4096) == pg->khash;
}
/* 置き場は決まっているが、共有キャッシュの場所をまだ聞いていないプロセス (fork の子など) で: 一覧の覚えている番地に同じキャッシュがあれば開く。錠の外で */
void a64_dsc_probe(u64 pc)
{
	u8 uuid[16];
	u64 va = hot ? hot->va : 0;
	if (!va || pc - va >= REGION_LEN)
		return;
	memcpy(uuid, hot->uuid, 16);
	if (InterlockedCompareExchange(&a64_dsc_state, 0, 1) == 1 && is_cache(va, uuid))
		dsc_attach_uuid(va, uuid);
}

void a64_aot_region(u64 va)
{
	u8 h[0x68];
	if (!va || region_va == va || (!dsc_dir[0] && (!view || !hot)))
		return;
	memcpy(h, (const void *)(uintptr_t)va, sizeof h);
	if (memcmp(h, "dyld_v1  arm64e", 16))
		return;
	if (dsc_dir[0])
		dsc_attach_uuid(va, h + 0x58);
	if (!view || !hot)
		return;
	if (hot->va != va || memcmp(hot->uuid, h + 0x58, 16)) { /* 初めてか、キャッシュが替わった: 数え直す */
		OVERLAPPED lk = {.Offset = 0xfffffff0u, .OffsetHigh = 0x7fffffffu};
		if (!LockFileEx(fh, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, 1, 0, &lk))
			return;
		if (hot->va != va || memcmp(hot->uuid, h + 0x58, 16)) {
			hot->va = 0;
			hot->n = hot->gen = 0;
			memset((void *)(uintptr_t)hot->list, 0, sizeof hot->list);
			memset((void *)(uintptr_t)hot->cand, 0, sizeof hot->cand);
			memcpy(hot->uuid, h + 0x58, 16);
			__atomic_store_n(&hot->va, va, __ATOMIC_RELEASE);
		}
		UnlockFileEx(fh, 0, 1, 0, &lk);
	}
	region_va = va;
}

static void bump(u64 rel, u64 hash)
{
	volatile LONG *c = cand_of(rel, hash, 1);
	if (!c || InterlockedIncrement(c) != HOT_MIN)
		return;
	LONG at = hot->n < HOT_N ? InterlockedIncrement(&hot->n) - 1 : HOT_N;
	if (at < HOT_N) {
		hot->list[at].rel = rel;
		__atomic_store_n(&hot->list[at].hash, hash, __ATOMIC_RELEASE);
	}
}
/* 先に触ったページから数える (jit_pages は新しいものが頭)。前もって入れたプロセスでは数えない */
void a64_aot_count(void)
{
	if (!region_va || hot->va != region_va || hot_at)
		return;
	AcquireSRWLockExclusive(&jit_lock);
	size_t n = 0, k = 0;
#define COUNTED(p) ((p)->first && !(p)->hot && (p)->bytes && (p)->base - region_va < REGION_LEN)
	for (const struct jpage *p = jit_pages; p; p = p->all)
		n += COUNTED(p);
	struct jpage **v = n ? VirtualAlloc(NULL, n * sizeof *v, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE) : NULL;
	for (struct jpage *p = jit_pages; v && p; p = p->all)
		if (COUNTED(p))
			v[k++] = p;
#undef COUNTED
	if (k)
		InterlockedIncrement(&hot->gen);
	while (k) {
		struct jpage *p = v[--k];
		p->hot = 1;
		bump(p->base - region_va, hash64(p->bytes, 4096));
	}
	if (v)
		VirtualFree(v, 0, MEM_RELEASE);
	ReleaseSRWLockExclusive(&jit_lock);
}
static int wr(u64 off, const void *p, u32 n)
{
	OVERLAPPED o = {.Offset = (DWORD)off, .OffsetHigh = (DWORD)(off >> 32)};
	DWORD k = 0;
	return WriteFile(fh, p, n, &k, &o) && k == n;
}
/*
 * ファイルを need まで使えるように伸ばす (疎なファイルにしておくと、ビューで読む時のフォルトが 1 回 約 50 µs になった)。先に開いたプロセスの
 * ビューは前の大きさのままで、その後ろに書かれたものは使わない
 */
static int grow(u64 need)
{
	LARGE_INTEGER z, e;
	if (!GetFileSizeEx(fh, &z))
		return 0;
	if ((u64)z.QuadPart >= need)
		return 1;
	e.QuadPart = (LONGLONG)((need + GROW - 1) / GROW * GROW);
	return SetFilePointerEx(fh, e, NULL, FILE_BEGIN) && SetEndOfFile(fh);
}
/* 入口の集まり (ページの中の命令ごとに 1 ビット) */
struct ents {
	u64 b[16];
};
static int ent_test(const struct ents *e, u32 i)
{
	return e->b[i >> 6 & 15] >> (i & 63) & 1;
}
/* 入口のビットの並び eb (n 命令。ページの中の idx 番目の命令から) を e に足す */
static void ents_add(struct ents *e, const u8 *eb, u32 n, u32 idx)
{
	for (u32 k = 0; k < n; k++)
		if (eb[k >> 3] >> (k & 7) & 1) {
			u32 i = idx + k;
			e->b[i >> 6 & 15] |= 1ull << (i & 63);
		}
}
static int cblk_new(const struct cblk *cb, const struct ents *e) /* e に無い入口があるか */
{
	const u8 *eb = cblk_ent(cb);
	for (u32 k = 0; k < cb->n; k++)
		if ((eb[k >> 3] >> (k & 7) & 1) && !ent_test(e, cb->idx + k))
			return 1;
	return 0;
}
static void page_ents(const struct jpage *pg, struct ents *e)
{
	memset(e, 0, sizeof *e);
	for (const struct jblk *b = pg->first; b; b = b->page_next)
		if (!b->dead)
			ents_add(e, b->ent, b->n, (u32)(b->pc - pg->base) / 4);
}
/*
 * b のつなぐ所のうち BL の call の分。ファイルの link には書かない: 場所は map から分かり (JMAP_CALL の命令のコードの終わりの 6 バイトが「call rel32、pop」)、
 * 行き先は、コードの rel32 の所に入れる (ページの頭からの差を命令の数で。code が NULL なら確かめるだけ)。読む側 (load_chunk) が同じ順で帳簿に戻せなければ 0
 */
static int call_pack(const struct jblk *b, u64 base, u8 *code)
{
	u32 ic = b->nstub, end = 0;
	struct jmit mp = {b->map, 0};
	for (u32 k = 0; k < b->n; k++) {
		u32 form;
		end += jmap_get(&mp, &form);
		if (form != JMAP_CALL)
			continue;
		if (ic >= b->nlink)
			return 0;
		const struct jlink *l = &b->link[ic++];
		const i64 t = (i64)(l->target - base);
		if (end < 6 || end > b->size || l->site != end - 5 || !jlink_is_call(b->host, l->site) || l->stub || (t & 3) || t >= ((i64)1 << 30) || t < -((i64)1 << 30))
			return 0;
		if (code) {
			const i32 w = (i32)(t / 4);
			memcpy(code + l->site, &w, 4);
		}
	}
	return ic == b->nlink;
}
/* b のつなぐ所のうち口のある分 (jmp / jcc) を、ファイルの並び (aot_file.h) にして out に書く (1 つ 8 バイトまで)。バイトの数。書けなければ -1 */
static int link_pack(const struct jblk *b, u64 base, u8 *out)
{
	i64 dict[LINK_DICT];
	u32 nd = 0, prev = 0;
	u8 *q = out;
	for (u32 m = 0; m < b->nstub; m++) {
		const struct jlink *l = &b->link[m];
		const i64 t = (i64)(l->target - base);
		/* 読む側の決まり (load_chunk): 口は link の順にコードの終わりに並ぶ。site は小さい順 */
		if (l->site < 1 || l->site + 4 > b->size || jlink_is_call(b->host, l->site) || l->stub != b->size - JSTUB * (b->nstub - m) || (m && l->site <= prev) || (t & 3) ||
		    t >= ((i64)1 << 30) || t < -((i64)1 << 30))
			return -1;
		q = uv_put(q, l->site - prev);
		prev = l->site;
		u32 d = 0;
		while (d < nd && dict[d] != t)
			d++;
		if (d < nd) {
			q = uv_put(q, d << 1 | 1);
			continue;
		}
		const i32 w = (i32)(t / 4);
		q = uv_put(q, (((u32)w << 1) ^ (u32)(w >> 31)) << 1);
		if (nd < LINK_DICT)
			dict[nd++] = t;
	}
	return (int)(q - out);
}
/* ページの入口が、ファイルの塊に全部あるか */
static int covered(const struct ents *e, const struct chunk *c)
{
	struct ents f = {0};
	const u8 *p = (const u8 *)c + c->body;
	for (u32 k = 0; k < c->nblk; k++, p += cblk_size((const struct cblk *)(const void *)p)) {
		const struct cblk *cb = (const struct cblk *)(const void *)p;
		ents_add(&f, cblk_ent(cb), cb->n, cb->idx);
	}
	for (int k = 0; k < 16; k++)
		if (e->b[k] & ~f.b[k])
			return 0;
	return 1;
}
/*
 * ページのブロックを全部 1 つの塊に。大きさを返す (入らなければ 0)。old はファイルにある今の塊で、こちらに無い入口のブロックは写して残す:
 * 置き換えると、ほかのプログラムの使うブロックが消え、互いに変換し直しては書き足し合った (2026-12-17)
 */
static u32 pack(const struct jpage *pg, const struct ents *mine, const struct chunk *old, u8 *buf, u32 cap, const void *key, u32 keylen)
{
	struct chunk *c = (struct chunk *)(void *)buf;
	const u32 body = (u32)sizeof *c + keylen; /* 見出しの後ろに鍵 (元のページの中身か、そのハッシュ) */
	size_t meta = body, code = 0;
	u32 n = 0;
	const u8 *op = old ? (const u8 *)old + old->body : NULL;
	for (u32 k = 0; old && k < old->nblk; k++, op += cblk_size((const struct cblk *)(const void *)op)) {
		const struct cblk *cb = (const struct cblk *)(const void *)op;
		if (cblk_new(cb, mine))
			meta += cblk_size(cb), code += 64 + cb->size, n++;
	}
	for (const struct jblk *b = pg->first; b; b = b->page_next) {
		if (b->dead)
			continue;
		static u8 ls[8 * 4096]; /* jit_lock の中 */
		if (b->size >= JBLK_MAX || b->nlink > 4096)
			return 0; /* 帳簿の欄に入らない (作る所で JBLK_MAX を超えないようにしてあるので、無いはず) */
		const int lb = link_pack(b, pg->base, ls);
		if (lb < 0 || lb > 0xffff || !call_pack(b, pg->base, NULL))
			return 0;
		struct cblk h = {.n = b->n, .nmap = b->nmap, .nrel = b->nrel, .nlinkb = (u16)lb};
		meta += cblk_size(&h);
		code += 64 + b->size;
		n++;
	}
	if (!n || meta + code + 128 > cap)
		return 0;
	memset(buf, 0, meta);
	u32 code_off = (u32)((meta + 63) & ~(size_t)63), at = 0;
	memcpy(c + 1, key, keylen);
	u8 *p = buf + body, *co = buf + code_off;
	for (const struct jblk *b = pg->first; b; b = b->page_next) {
		if (b->dead)
			continue;
		/* 64 バイトの中での位置を変えない (つなぎ替える所が境目をまたがないように) */
		u32 want = (u32)((uintptr_t)b->host & 63), h = (at & ~63u) + want;
		if (h < at)
			h += 64;
		memset(co + at, 0xcc, h - at);
		jit_pristine(b, co + h);
		call_pack(b, pg->base, co + h);
		struct cblk *cb = (struct cblk *)(void *)p;
		*cb = (struct cblk){.host = h, .idx = (u16)((b->pc - pg->base) / 4), .size = (u16)b->size, .nrel = b->nrel, .n = b->n, .nlink = b->nlink,
				    .nent = b->nent, .nmap = b->nmap};
		u8 *q = (u8 *)(cb + 1);
		memcpy(q, b->map, b->nmap);
		q += b->nmap;
		memcpy(q, b->ent, (b->n + 7u) / 8);
		q += (b->n + 7u) / 8;
		memcpy(q, b->rel, b->nrel);
		q += b->nrel;
		cb->nlinkb = (u16)link_pack(b, pg->base, q); /* 揃えの残りは、頭の memset で 0 */
		/* コードの中の、置く番地で直した所を、ファイルの形に戻す */
		u32 off = 0;
		for (const u8 *r = b->rel, *const re = r + b->nrel; r < re;) {
			u8 *x;
			if (jrel_get(&r, &off)) {
				u64 v;
				x = co + h + off;
				memcpy(&v, x, 8);
				v -= pg->base;
				memcpy(x, &v, 8);
			} else {
				rel_s(co + h + off, b->host + off, 0);
			}
		}
		for (u32 m = 0; m < b->nlink; m++)
			if (b->link[m].stub) /* call の link に口は無い (site には call_pack が行き先を入れた) */
				rel_s(co + h + b->link[m].stub + 1, b->host + b->link[m].stub + 1, 0);
		p += cblk_size(cb);
		at = h + b->size;
	}
	op = old ? (const u8 *)old + old->body : NULL;
	for (u32 k = 0; old && k < old->nblk; k++, op += cblk_size((const struct cblk *)(const void *)op)) {
		const struct cblk *o = (const struct cblk *)(const void *)op;
		if (!cblk_new(o, mine))
			continue;
		u32 h = (at & ~63u) + (o->host & 63); /* ファイルの中の形は、置く番地によらない */
		if (h < at)
			h += 64;
		memset(co + at, 0xcc, h - at);
		memcpy(co + h, (const u8 *)old + old->code_off + o->host, o->size);
		memcpy(p, o, cblk_size(o));
		((struct cblk *)(void *)p)->host = h;
		p += cblk_size(o);
		at = h + o->size;
	}
	u32 size = (code_off + at + 15) & ~15u;
	memset(co + at, 0, size - code_off - at);
	c->magic = CHUNK_MAGIC;
	c->size = size;
	c->nblk = n;
	c->body = body;
	c->code_off = code_off;
	c->code_size = at;
	c->check = hash64(&c->nblk, size - offsetof(struct chunk, nblk));
	return size;
}

/*
 * ほかのプロセスが書いていたら、待たずにやめる (新しい分は次の時に)。書いている間、このプロセスは止める頼みに答えられず、終わることもできない:
 * 空のファイルから始めた時に、ARM のアプリが全部ここで並んで、macOS が終了できなくなった (2026-12-17)。同じ訳で、1 回に書く量も max まで
 */
int a64_aot_save(u64 max)
{
	enum { CAP = CHUNK_MAX };
	if (!view || jit_bemit) /* 基点からの形のコードは、中身が鍵の a64.aot には書けない (jit.h の a64_jit_bbase) */
		return 0;
	u64 t0 = __rdtsc();
	u32 fresh = 0;
	AcquireSRWLockShared(&jit_lock);
#define SAVED(p) ((p)->bytes && (p)->fresh && !(p)->dsc)
	for (const struct jpage *p = jit_pages; p; p = p->all)
		fresh += SAVED(p) ? p->fresh : 0;
	ReleaseSRWLockShared(&jit_lock);
	if (!fresh || (fresh < 64 && fresh * 20 < a64_jstat.blocks)) /* 走るたびに少しだけ違う分のために、毎回は書かない */
		return 0;
	u8 *buf = VirtualAlloc(NULL, CAP, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
	if (!buf)
		return 0;
	OVERLAPPED lk = {.Offset = 0xfffffff0u, .OffsetHigh = 0x7fffffffu};
	int n = 0;
	if (LockFileEx(fh, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, 1, 0, &lk)) {
		AcquireSRWLockExclusive(&jit_lock);
		u64 used = HEAD->used, at = used;
		u32 fill = 0; /* buf にためて、まとめて書く */
		struct {
			i64 slot;
			u64 hash, off;
			struct jpage *pg;
		} pend[512];
		int np = 0;
		struct jpage *p = jit_pages;
		for (;;) {
			u32 sz = 0;
			u64 h = 0;
			if (at - used >= max)
				p = NULL; /* ここまで。ためた分を書いて終わる */
			if (p && SAVED(p) && np < 512) {
				struct ents e;
				h = hash64(p->bytes, 4096);
				const struct chunk *old = chunk_of(p->bytes, h);
				page_ents(p, &e);
				if (old && covered(&e, old)) { /* ほかのプロセスが、もう書いている */
					p->fresh = 0;
					hot_old |= p->hot && hot_at;
					p = p->all;
					continue;
				}
				sz = pack(p, &e, old, buf + fill, CAP - fill, p->bytes, 4096);
			}
			int flush = !p || np == 512 || (SAVED(p) && !sz && fill);
			if (flush && np) {
				if (!wr(at - fill, buf, fill))
					break;
				/* 中身を書き終えてから、表を指し替える */
				for (int k = 0; k < np; k++) {
					u64 h[2] = {pend[k].hash, pend[k].off};
					if (!wr(4096 + (u64)pend[k].slot * sizeof(struct slot) + 8, &h[1], 8) || !wr(4096 + (u64)pend[k].slot * sizeof(struct slot), &h[0], 8))
						break;
					pend[k].pg->fresh = 0;
					hot_old |= pend[k].pg->hot && hot_at;
					n++;
				}
				wr(offsetof(struct head, used), &at, 8);
				np = 0;
				fill = 0;
				continue;
			}
			if (!p)
				break;
			if (sz) {
				sz = (sz + 63) & ~63u;
				i64 s = slot_of(h);
				/* 同じ桶に、まだ書いていない新しい欄がぶつかるものは次の時に */
				for (int k = 0; k < np && s >= 0; k++)
					if (pend[k].slot == s)
						s = -1;
				if (s >= 0 && at + sz <= HEAD->limit && grow(at + sz)) {
					pend[np].slot = s;
					pend[np].hash = h;
					pend[np].off = at;
					pend[np++].pg = p;
					at += sz;
					fill += sz;
				}
			}
			p = p->all;
		}
		ReleaseSRWLockExclusive(&jit_lock);
		UnlockFileEx(fh, 0, 1, 0, &lk);
	}
#undef SAVED
	VirtualFree(buf, 0, MEM_RELEASE);
	a64_jstat.aot_saved += (u64)n;
	a64_jstat.aot_tsc += __rdtsc() - t0;
	return n;
}

int a64_aot_open(const char *path, uint64_t limit)
{
	if (view || !jit_base)
		return view != NULL;
	if (!limit)
		limit = (u64)2 << 30;
	fh = CreateFileA(path, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
	if (fh == INVALID_HANDLE_VALUE)
		return 0;
	struct head h = {0};
	DWORD k = 0;
	const u64 stamp = jit_stamp();
	OVERLAPPED o = {0};
	int good = ReadFile(fh, &h, sizeof h, &k, &o) && k == sizeof h && h.magic == AOT_MAGIC && h.stamp == stamp && h.feat == (u32)jit_feat && h.slots == SLOTS;
	if (!good) { /* 新しいか、変換器が変わった: 空から (ほかのプロセスが使っている間は大きさを縮められないので、表だけを消す) */
		OVERLAPPED lk = {.Offset = 0xfffffff0u, .OffsetHigh = 0x7fffffffu}, o2 = {0};
		if (!LockFileEx(fh, LOCKFILE_EXCLUSIVE_LOCK, 0, 1, 0, &lk))
			goto bad;
		good = ReadFile(fh, &h, sizeof h, &k, &o2) && k == sizeof h && h.magic == AOT_MAGIC && h.stamp == stamp && h.feat == (u32)jit_feat && h.slots == SLOTS;
		if (!good) {
			LARGE_INTEGER z = {.QuadPart = 0};
			SetFilePointerEx(fh, z, NULL, FILE_BEGIN);
			if (!SetEndOfFile(fh)) { /* 空にすれば、伸ばした所は 0 */
				static u8 zero[65536];
				for (u64 at = 0; at < DATA_OFF; at += sizeof zero)
					wr(at, zero, sizeof zero);
			}
			h = (struct head){.magic = AOT_MAGIC, .stamp = stamp, .limit = limit, .used = (DATA_OFF + 0xffff) & ~(u64)0xffff, .feat = (u32)jit_feat, .slots = SLOTS};
			good = grow(h.used) && wr(0, &h, sizeof h);
		}
		UnlockFileEx(fh, 0, 1, 0, &lk);
		if (!good)
			goto bad;
	}
	HANDLE m = CreateFileMappingA(fh, NULL, PAGE_READONLY, 0, 0, NULL);
	if (!m)
		goto bad;
	/* ゲストの番地とぶつからないように、コードの置き場の後ろに。伸びた時に続きを置けるよう、上限まで番地を押さえておく (view_grow) */
	u8 *want = jit_base + ((size_t)4 << 30);
	HMODULE kb = GetModuleHandleA("kernelbase.dll");
	va2_t va2 = (va2_t)(void *)GetProcAddress(kb, "VirtualAlloc2");
	mv3_t mv3 = (mv3_t)(void *)GetProcAddress(kb, "MapViewOfFile3");
	LARGE_INTEGER fz;
	if (va2 && mv3 && GetFileSizeEx(fh, &fz) && fz.QuadPart > 0 && (u64)fz.QuadPart < VIEW_MAX && !(fz.QuadPart & 0xffff) &&
	    va2(NULL, want, VIEW_MAX, MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS, NULL, 0) == want) {
		if (VirtualFree(want, (size_t)fz.QuadPart, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER) &&
		    mv3(m, GetCurrentProcess(), want, 0, (size_t)fz.QuadPart, MEM_REPLACE_PLACEHOLDER, PAGE_READONLY, NULL, 0) == want) {
			view = want;
			view_resv = VIEW_MAX;
		}
	}
	if (!view)
		view = MapViewOfFileEx(m, FILE_MAP_READ, 0, 0, 0, want);
	if (!view)
		view = MapViewOfFile(m, FILE_MAP_READ, 0, 0, 0);
	CloseHandle(m);
	if (!view)
		goto bad;
	LARGE_INTEGER sz;
	view_size = GetFileSizeEx(fh, &sz) ? (u64)sz.QuadPart : 0;
	MEMORY_BASIC_INFORMATION mi; /* 伸ばしている最中なら、ビューの方が小さいことがある */
	if (VirtualQuery(view, &mi, sizeof mi) && mi.RegionSize < view_size)
		view_size = mi.RegionSize;
	HANDLE w = CreateFileMappingA(fh, NULL, PAGE_READWRITE, 0, 0, NULL);
	if (w) {
		hot = MapViewOfFileEx(w, FILE_MAP_READ | FILE_MAP_WRITE, 0, (DWORD)HOT_OFF, sizeof *hot, jit_base + ((size_t)7 << 30));
		CloseHandle(w);
	}
	if (view_size < DATA_OFF) {
		UnmapViewOfFile(view);
		view = NULL;
		goto bad;
	}
	return 1;
bad:
	CloseHandle(fh);
	fh = INVALID_HANDLE_VALUE;
	return 0;
}

/* --- 共有キャッシュの分のファイルを作る (先に変換する道具だけ。aottool.c の build-dsc) --- */
static HANDLE dout = INVALID_HANDLE_VALUE;
static struct dhead dhd;
static u32 *dindex;
static u64 dsc_wr_err;

/* path に、頭が base (slide の前) で npages ページの共有キャッシュ (uuid) の分を新しく作る。1: 作れた */
int a64_dsc_create(const char *path, const u8 *uuid, u64 base, u32 npages)
{
	if (dout != INVALID_HANDLE_VALUE || !jit_base)
		return 0;
	dindex = VirtualAlloc(NULL, 4ull * npages + 4096, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
	dout = CreateFileA(path, GENERIC_READ | GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, NULL);
	if (!dindex || dout == INVALID_HANDLE_VALUE)
		return 0;
	dhd = (struct dhead){.magic = 0, .stamp = jit_stamp(), .feat = (u32)jit_feat, .npages = npages, .base = base, .used = dsc_data(npages)};
	memcpy(dhd.uuid, uuid, 16);
	dsc_wr_err = 0;
	dsc_writing = 1;
	a64_jit_bbase(base, 1); /* この後に変換するコードは、基点 (キャッシュの頭) からの形で (このファイルにだけ書く) */
	return 1;
}
static int dwr(u64 off, const void *p, u32 n)
{
	OVERLAPPED o = {.Offset = (DWORD)off, .OffsetHigh = (DWORD)(off >> 32)};
	DWORD k = 0;
	return WriteFile(dout, p, n, &k, &o) && k == n;
}
/* 今あるページの変換を全部書く (この後 a64_jit_reset で消してよい)。書いたページの数 */
int a64_dsc_save(void)
{
	enum { CAP = CHUNK_MAX };
	if (dout == INVALID_HANDLE_VALUE)
		return 0;
	u8 *buf = VirtualAlloc(NULL, CAP, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
	if (!buf)
		return 0;
	int n = 0;
	u32 fill = 0;
	AcquireSRWLockExclusive(&jit_lock);
	for (struct jpage *p = jit_pages;; p = p->all) {
		u32 sz = 0;
		u64 i = p ? (p->base - dhd.base) >> 12 : 0;
		if (p && p->bytes && p->first && p->base >= dhd.base && i < dhd.npages && !dindex[i]) {
			struct ents e;
			u64 h = hash64(p->bytes, 4096);
			page_ents(p, &e);
			sz = pack(p, &e, NULL, buf + fill, CAP - fill, &h, 8);
			if (!sz && fill) { /* 入れ物がいっぱい: 書いてから、もう一度 */
				dsc_wr_err += !dwr(dhd.used, buf, fill);
				dhd.used += fill;
				fill = 0;
				sz = pack(p, &e, NULL, buf, CAP, &h, 8);
			}
		}
		if (sz) {
			u32 al = (sz + 63) & ~63u;
			memset(buf + fill + sz, 0, al - sz);
			dindex[i] = (u32)((dhd.used + fill) >> 6);
			fill += al;
			p->fresh = 0;
			n++;
		}
		if (!p)
			break;
	}
	ReleaseSRWLockExclusive(&jit_lock);
	if (fill) {
		dsc_wr_err += !dwr(dhd.used, buf, fill);
		dhd.used += fill;
	}
	VirtualFree(buf, 0, MEM_RELEASE);
	a64_jstat.aot_saved += (u64)n;
	return n;
}
/* 表と見出しを書いて閉じる。見出しの magic は最後に入れる (途中で止まったファイルは使われない)。1: 書けた */
int a64_dsc_finish(void)
{
	if (dout == INVALID_HANDLE_VALUE)
		return 0;
	int ok = !dsc_wr_err;
	for (u64 at = 0; ok && at < 4ull * dhd.npages; at += 1 << 20) {
		u64 left = 4ull * dhd.npages - at;
		ok = dwr(DSC_INDEX + at, (const u8 *)dindex + at, (u32)(left < (1 << 20) ? left : (1 << 20)));
	}
	dhd.magic = DSC_MAGIC;
	ok = ok && dwr(0, &dhd, sizeof dhd) && FlushFileBuffers(dout);
	CloseHandle(dout);
	dout = INVALID_HANDLE_VALUE;
	VirtualFree(dindex, 0, MEM_RELEASE);
	dindex = NULL;
	dsc_writing = 0;
	return ok;
}
