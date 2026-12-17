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

int a64_aot_on(void)
{
	return view != NULL;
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
	if (c->magic != CHUNK_MAGIC || c->size < sizeof *c || off + c->size > view_size || (u64)c->code_off + c->code_size > c->size ||
	    (bytes && memcmp(c->page, bytes, 4096)))
		return NULL;
	if (hash64(&c->nblk, c->size - offsetof(struct chunk, nblk)) != c->check)
		return NULL;
	return c;
}
#define UP8(n) (((n) + 7) & ~(size_t)7)

static int load_chunk(struct jpage *pg, const struct chunk *c)
{
	if (!jit_room(c->code_size + 128))
		return 0;
	u8 *code = (u8 *)(((uintptr_t)jit_ptr + 63) & ~(uintptr_t)63);
	memcpy(code, (const u8 *)c + c->code_off, c->code_size);
	const u8 *p = (const u8 *)(c + 1);
	struct jblk *b = jit_meta(c->nblk * sizeof *b);
	if (!b)
		return 0;
	for (u32 k = 0; k < c->nblk; k++) {
		const struct cblk *cb = (const struct cblk *)(const void *)p;
		const u8 *q = (const u8 *)(cb + 1);
		struct jlink *lk = cb->nlink ? jit_meta(cb->nlink * sizeof *lk) : NULL;
		if (cb->nlink && !lk)
			return 0;
		b[k] = (struct jblk){.pc = pg->base + 4ull * cb->idx, .host = code + cb->host, .size = cb->size, .n = cb->n, .nlink = cb->nlink, .nent = cb->nent, .nland = cb->nland, .nrel = cb->nrel,
				     .from_aot = 1, .link = lk};
		/* 読むだけの表は、ファイルのビューをそのまま指す */
		b[k].map = (u16 *)(uintptr_t)q;
		q += UP8(cb->n * sizeof(u16));
		b[k].rel = (u32 *)(uintptr_t)q;
		q += UP8(cb->nrel * sizeof(u32));
		b[k].ent = (struct jpos *)(uintptr_t)q;
		q += cb->nent * sizeof(struct jpos);
		b[k].land = (struct jpos *)(uintptr_t)q;
		q += cb->nland * sizeof(struct jpos);
		const struct clink *cl = (const struct clink *)(const void *)q;
		for (int m = 0; m < cb->nlink; m++)
			lk[m] = (struct jlink){.site = cl[m].site, .stub = cl[m].stub, .target = pg->base + (u64)cl[m].target, .from = &b[k]};
		for (int m = 0; m < cb->nrel; m++) {
			u8 *at = b[k].host + (b[k].rel[m] & ~REL_PC);
			if (b[k].rel[m] & REL_PC) {
				u64 v;
				memcpy(&v, at, 8);
				v += pg->base;
				memcpy(at, &v, 8);
			} else {
				u32 v;
				memcpy(&v, at, 4);
				v = (u32)((u64)(uintptr_t)jit_base + v - (u64)(uintptr_t)at);
				memcpy(at, &v, 4);
			}
		}
		p += cb->next;
	}
	jit_ptr = code + c->code_size;
	for (u32 k = 0; k < c->nblk; k++)
		jit_publish(&b[k]);
	jit_relink(b, c->nblk);
	a64_jstat.aot_pages++;
	a64_jstat.aot_blocks += c->nblk;
	return (int)c->nblk;
}

int a64_aot_load(struct jpage *pg, const u8 *bytes)
{
	u64 t0 = __rdtsc();
	const struct chunk *c = chunk_of(bytes, hash64(bytes, 4096));
	int r = 0;
	if (c)
		r = load_chunk(pg, c);
	else
		a64_jstat.aot_miss++;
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
	AcquireSRWLockExclusive(&jit_lock);
	for (LONG i = 0; i < n; i++) {
		const volatile LONG *c = cand_of(hot->list[i].rel, hot->list[i].hash, 0);
		key[i] = (u64)(u32)(c ? *c : 0) << 32 | (u32)(HOT_N - 1 - i);
	}
	qsort(key, (size_t)n, sizeof *key, by_count);
	for (LONG k = 0; k < n && got < HOT_LOAD && (size_t)(jit_ptr - jit_stubs_end) < HOT_CODE; k++) {
		u32 i = HOT_N - 1 - (u32)key[k];
		u64 h = hot->list[i].hash, a = va + hot->list[i].rel;
		const struct chunk *c = h ? chunk_of(NULL, h) : NULL;
		struct jpage *pg = c ? jit_page(a, 1) : NULL;
		if (!pg || pg->first)
			continue;
		pg->aot_tried = pg->hot = 1;
		pg->bytes = (u8 *)(uintptr_t)c->page;
		if (load_chunk(pg, c) <= 0)
			continue;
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

void a64_aot_region(u64 va)
{
	u8 h[0x68];
	if (!view || !hot || !va || region_va == va)
		return;
	memcpy(h, (const void *)(uintptr_t)va, sizeof h);
	if (memcmp(h, "dyld_v1  arm64e", 16))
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
static const struct jpos *cblk_ents(const struct cblk *cb)
{
	return (const struct jpos *)(const void *)((const u8 *)(cb + 1) + UP8(cb->n * sizeof(u16)) + UP8(cb->nrel * sizeof(u32)));
}
static int cblk_new(const struct cblk *cb, const struct ents *e) /* e に無い入口があるか */
{
	for (int k = 0; k < cb->nent; k++)
		if (!ent_test(e, cb->idx + cblk_ents(cb)[k].idx))
			return 1;
	return 0;
}
static void page_ents(const struct jpage *pg, struct ents *e)
{
	memset(e, 0, sizeof *e);
	for (const struct jblk *b = pg->first; b; b = b->page_next)
		for (int k = 0; !b->dead && k < b->nent; k++) {
			u32 i = (u32)(b->pc - pg->base) / 4 + b->ent[k].idx;
			e->b[i >> 6 & 15] |= 1ull << (i & 63);
		}
}
/* ページの入口が、ファイルの塊に全部あるか */
static int covered(const struct ents *e, const struct chunk *c)
{
	struct ents f = {0};
	const u8 *p = (const u8 *)(c + 1);
	for (u32 k = 0; k < c->nblk; k++, p += ((const struct cblk *)(const void *)p)->next) {
		const struct cblk *cb = (const struct cblk *)(const void *)p;
		for (int m = 0; m < cb->nent; m++) {
			u32 i = cb->idx + cblk_ents(cb)[m].idx;
			f.b[i >> 6 & 15] |= 1ull << (i & 63);
		}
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
static u32 pack(const struct jpage *pg, const struct ents *mine, const struct chunk *old, u8 *buf, u32 cap)
{
	struct chunk *c = (struct chunk *)(void *)buf;
	size_t meta = sizeof *c, code = 0;
	u32 n = 0;
	const u8 *op = old ? (const u8 *)(old + 1) : NULL;
	for (u32 k = 0; old && k < old->nblk; k++, op += ((const struct cblk *)(const void *)op)->next) {
		const struct cblk *cb = (const struct cblk *)(const void *)op;
		if (cblk_new(cb, mine))
			meta += cb->next, code += 64 + cb->size, n++;
	}
	for (const struct jblk *b = pg->first; b; b = b->page_next) {
		if (b->dead)
			continue;
		meta += UP8(sizeof(struct cblk) + UP8(b->n * sizeof(u16)) + UP8(b->nrel * sizeof(u32)) + (b->nent + b->nland) * sizeof(struct jpos) + b->nlink * sizeof(struct clink));
		code += 64 + b->size;
		n++;
	}
	if (!n || meta + code + 128 > cap)
		return 0;
	memset(buf, 0, meta);
	u32 code_off = (u32)((meta + 63) & ~(size_t)63), at = 0;
	memcpy(c->page, pg->bytes, 4096);
	u8 *p = (u8 *)(c + 1), *co = buf + code_off;
	for (const struct jblk *b = pg->first; b; b = b->page_next) {
		if (b->dead)
			continue;
		/* 64 バイトの中での位置を変えない (つなぎ替える所が境目をまたがないように) */
		u32 want = (u32)((uintptr_t)b->host & 63), h = (at & ~63u) + want;
		if (h < at)
			h += 64;
		memset(co + at, 0xcc, h - at);
		jit_pristine(b, co + h);
		struct cblk *cb = (struct cblk *)(void *)p;
		*cb = (struct cblk){.idx = (u32)(b->pc - pg->base) / 4, .host = h, .size = b->size, .n = b->n, .nlink = b->nlink, .nent = b->nent, .nland = b->nland, .nrel = b->nrel};
		u8 *q = (u8 *)(cb + 1);
		memcpy(q, b->map, b->n * sizeof(u16));
		q += UP8(b->n * sizeof(u16));
		memcpy(q, b->rel, b->nrel * sizeof(u32));
		q += UP8(b->nrel * sizeof(u32));
		memcpy(q, b->ent, b->nent * sizeof(struct jpos));
		q += b->nent * sizeof(struct jpos);
		if (b->nland)
			memcpy(q, b->land, b->nland * sizeof(struct jpos));
		q += b->nland * sizeof(struct jpos);
		struct clink *cl = (struct clink *)(void *)q;
		for (int m = 0; m < b->nlink; m++)
			cl[m] = (struct clink){b->link[m].site, b->link[m].stub, (i64)(b->link[m].target - pg->base)};
		q += b->nlink * sizeof *cl;
		for (int m = 0; m < b->nrel; m++) {
			u32 off = b->rel[m] & ~REL_PC;
			u8 *x = co + h + off;
			if (b->rel[m] & REL_PC) {
				u64 v;
				memcpy(&v, x, 8);
				v -= pg->base;
				memcpy(x, &v, 8);
			} else {
				u32 v;
				memcpy(&v, x, 4);
				v = (u32)((u64)(uintptr_t)(b->host + off) + v - (u64)(uintptr_t)jit_base);
				memcpy(x, &v, 4);
			}
		}
		cb->next = (u32)UP8((size_t)(q - p));
		p += cb->next;
		at = h + b->size;
	}
	op = old ? (const u8 *)(old + 1) : NULL;
	for (u32 k = 0; old && k < old->nblk; k++, op += ((const struct cblk *)(const void *)op)->next) {
		const struct cblk *o = (const struct cblk *)(const void *)op;
		if (!cblk_new(o, mine))
			continue;
		u32 h = (at & ~63u) + (o->host & 63); /* ファイルの中の形は、置く番地によらない */
		if (h < at)
			h += 64;
		memset(co + at, 0xcc, h - at);
		memcpy(co + h, (const u8 *)old + old->code_off + o->host, o->size);
		memcpy(p, o, o->next);
		((struct cblk *)(void *)p)->host = h;
		p += o->next;
		at = h + o->size;
	}
	u32 size = (code_off + at + 15) & ~15u;
	memset(co + at, 0, size - code_off - at);
	c->magic = CHUNK_MAGIC;
	c->size = size;
	c->nblk = n;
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
	if (!view)
		return 0;
	u64 t0 = __rdtsc();
	u32 fresh = 0;
	AcquireSRWLockShared(&jit_lock);
	for (const struct jpage *p = jit_pages; p; p = p->all)
		fresh += p->bytes ? p->fresh : 0;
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
			if (p && p->bytes && p->fresh && np < 512) {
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
				sz = pack(p, &e, old, buf + fill, CAP - fill);
			}
			int flush = !p || np == 512 || (p->bytes && p->fresh && !sz && fill);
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
