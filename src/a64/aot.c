/*
 * SPDX-License-Identifier: MIT
 *
 * AOT: 変換したコード (jit.c) をファイルに取っておき、次からは変換せずに使う (jit.h、internal/design/arm64.md の段 5)。
 *
 * - 単位は 4 KB のページ。変換の結果はページの中身だけで決まるので、鍵はページの中身そのもの: ファイルには中身も入れておき、使う前に
 *   4,096 バイトを全部比べる。UUID も slide も要らず、どのプロセスのどの番地でも使い回せる。中身が違えば使わない
 * - 変換器を作り直したら (stamp)、CPU の機能が違えば (feat)、前のファイルは使わずに作り直す
 * - 書くのは後ろへの追記だけ。塊を書き終えてから表 (slot) を指し替えるので、読む側は錠を取らない。塊ごとに検査値を持ち、合わなければ
 *   使わずに変換し直す。同じページを 2 つのプロセスが書いたら後のものが残る (抜けた分は次の時に足される)
 * - ほかのプロセスの書いたコードを動かすことになる。このファイルを書けるのは ydkd-xnu と同じ Windows の利用者だけで、arm64 のプロセスも
 *   その利用者の権限で動いているので、守りの境目は増えも減りもしない
 */
#include "jit_int.h"
#include <stdio.h>
#include <x86intrin.h>

#define AOT_MAGIC 0x32544f4134364159ull /* "YA64AOT2" */
#define GROW ((u64)64 << 20)
#define CHUNK_MAGIC 0x4b4e4843u
#define SLOTS (1u << 19)
#define DATA_OFF (4096 + (u64)SLOTS * sizeof(struct slot))

struct slot {
	u64 hash, off;
};
struct head {
	u64 magic, stamp, limit;
	volatile u64 used;
	u32 feat, slots;
};
struct chunk {
	u32 magic, size; /* size: この塊の全部 (16 の倍数) */
	u64 check;       /* この後ろの全部の検査値 */
	u32 nblk, code_off, code_size, pad;
	u8 page[4096];
	/* struct cblk とその配列、code_off からコード */
};
struct cblk {
	u32 idx, host, size; /* ページの中の命令の番号、コードの中の位置 */
	u16 n, nlink, nent, nland, nrel, pad;
	u32 next;            /* 次の cblk まで */
	/* u16 map[n]; u32 rel[nrel]; jpos ent[nent]; jpos land[nland]; clink link[nlink] (それぞれ 8 の倍数から) */
};
struct clink {
	u32 site, stub;
	i64 target; /* ページの頭からの差 */
};

static HANDLE fh = INVALID_HANDLE_VALUE;
static const u8 *view;
static u64 view_size;
#define HEAD ((const struct head *)(const void *)view)
#define SLOT ((const struct slot *)(const void *)(view + 4096))

int a64_aot_on(void)
{
	return view != NULL;
}

static u64 hash64(const void *p, size_t n)
{
	const u8 *b = p;
	u64 h[4] = {0x9e3779b97f4a7c15ull, 0xbf58476d1ce4e5b9ull, 0x94d049bb133111ebull, 0x2545f4914f6cdd1dull}, v[4];
	for (; n >= 32; n -= 32, b += 32) {
		memcpy(v, b, 32);
		for (int k = 0; k < 4; k++)
			h[k] = (h[k] ^ v[k]) * 0x9fb21c651e98df25ull, h[k] ^= h[k] >> 29;
	}
	for (; n >= 8; n -= 8, b += 8) {
		memcpy(v, b, 8);
		h[0] = (h[0] ^ v[0]) * 0x9fb21c651e98df25ull;
		h[0] ^= h[0] >> 29;
	}
	u64 r = h[0] ^ _rotl64(h[1], 17) ^ _rotl64(h[2], 31) ^ _rotl64(h[3], 47);
	r = (r ^ r >> 33) * 0xff51afd7ed558ccdull;
	r ^= r >> 33;
	return r ? r : 1;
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
static const struct chunk *chunk_of(const u8 *bytes, u64 h)
{
	i64 s = slot_of(h);
	if (s < 0 || SLOT[s].hash != h)
		return NULL;
	u64 off = __atomic_load_n(&SLOT[s].off, __ATOMIC_ACQUIRE);
	if (off < DATA_OFF || off + sizeof(struct chunk) > view_size || (off & 63))
		return NULL;
	const struct chunk *c = (const struct chunk *)(const void *)(view + off);
	if (c->magic != CHUNK_MAGIC || c->size < sizeof *c || off + c->size > view_size || (u64)c->code_off + c->code_size > c->size || memcmp(c->page, bytes, 4096))
		return NULL;
	if (hash64(&c->nblk, c->size - offsetof(struct chunk, nblk)) != c->check)
		return NULL;
	return c;
}
#define UP8(n) (((n) + 7) & ~(size_t)7)

int a64_aot_load(struct jpage *pg, const u8 *bytes)
{
	u64 t0 = __rdtsc();
	const struct chunk *c = chunk_of(bytes, hash64(bytes, 4096));
	if (!c) {
		a64_jstat.aot_miss++;
		return 0;
	}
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
	a64_jstat.aot_tsc += __rdtsc() - t0;
	return (int)c->nblk;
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
/* ページのブロックを全部 1 つの塊に。大きさを返す (入らなければ 0) */
static u32 pack(const struct jpage *pg, u8 *buf, u32 cap)
{
	struct chunk *c = (struct chunk *)(void *)buf;
	size_t meta = sizeof *c, code = 0;
	u32 n = 0;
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

int a64_aot_save(void)
{
	enum { CAP = 8 << 20 };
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
	if (LockFileEx(fh, LOCKFILE_EXCLUSIVE_LOCK, 0, 1, 0, &lk)) {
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
			if (p && p->bytes && p->fresh && np < 512)
				sz = pack(p, buf + fill, CAP - fill);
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
				u64 h = hash64(p->bytes, 4096);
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
	/* ゲストの番地とぶつからないように、コードの置き場の後ろに */
	view = MapViewOfFileEx(m, FILE_MAP_READ, 0, 0, 0, jit_base + ((size_t)4 << 30));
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
