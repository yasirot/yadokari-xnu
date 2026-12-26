/*
 * SPDX-License-Identifier: MIT
 *
 * 読むだけの APFS の読み手 (apfs.h)。exp/stage3/apfsr.py の bootinfo と get を C に移した。形と欄の位置は apfsr.py と同じ:
 * - コンテナ: ブロック 0 の NXSB から checkpoint の記述の区画を見て、xid の一番大きい NXSB を使う
 * - omap: 物理の B-tree。(oid, xid) が探す値以下の最後の鍵をたどる
 * - ボリュームのファイルの木: 封印したボリュームは物理 (root_tree_type に OBJ_PHYSICAL)、ほかは omap を通す
 * - 記録の型: 3 inode、8 ファイルの extent、9 ディレクトリの記録、11 スナップショットの名前
 * どの読みも、ブロックの中に収まるかを確かめてから使う (イメージの中身は信用しない)
 */
#include "apfs.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define BS 4096
#define MAX_ENTS 1024
#define MAX_DEPTH 16

static uint16_t u16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static uint32_t u32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static uint64_t u64(const uint8_t *p) { return (uint64_t)u32(p) | (uint64_t)u32(p + 4) << 32; }

static int rd(struct apfs *a, uint64_t off, void *buf, DWORD len)
{
	OVERLAPPED ov = {.Offset = (DWORD)off, .OffsetHigh = (DWORD)(off >> 32)};
	DWORD got = 0;
	if (!ReadFile(a->f, buf, len, &got, &ov) || got != len) {
		snprintf(a->err, sizeof a->err, "イメージを読めない (位置 %llu、%lu)", (unsigned long long)off, GetLastError());
		return -1;
	}
	return 0;
}

static int blk(struct apfs *a, uint64_t n, uint8_t *b)
{
	if (n == 0 || n > (1ull << 40)) {
		snprintf(a->err, sizeof a->err, "おかしなブロックの番号 %llu", (unsigned long long)n);
		return -1;
	}
	return rd(a, a->off + n * BS, b, BS);
}

struct ent {
	const uint8_t *k, *v;
	uint16_t kl, vl;
};

/* B-tree の節の鍵と値 (apfsr.py の node_entries)。数を返す。誤りは -1 */
static int node_entries(const uint8_t *b, uint16_t *flags, uint16_t *level, struct ent *e, int max)
{
	uint16_t fl = u16(b + 0x20), lv = u16(b + 0x22);
	uint32_t nk = u32(b + 0x24);
	uint32_t toff = u16(b + 0x28), tlen = u16(b + 0x2a);
	uint32_t kstart = 0x38 + toff + tlen;
	uint32_t vend = BS - ((fl & 1) ? 40 : 0);
	if (nk > (uint32_t)max || kstart > BS)
		return -1;
	for (uint32_t i = 0; i < nk; i++) {
		uint32_t ko, kl, vo, vl;
		if (fl & 4) {
			uint32_t t = 0x38 + toff + i * 4;
			if (t + 4 > BS)
				return -1;
			ko = u16(b + t);
			vo = u16(b + t + 2);
			/* 固定長の木 (omap): 葉の値は 16 バイト、索引の節 (level が 1 以上) の値は子の番地の 8 バイト */
			kl = 16;
			vl = lv ? 8 : 16;
		} else {
			uint32_t t = 0x38 + toff + i * 8;
			if (t + 8 > BS)
				return -1;
			ko = u16(b + t);
			kl = u16(b + t + 2);
			vo = u16(b + t + 4);
			vl = u16(b + t + 6);
		}
		if (kstart + ko + kl > BS)
			return -1;
		e[i].k = b + kstart + ko;
		e[i].kl = (uint16_t)kl;
		if (vo == 0xffff) {
			e[i].v = b;
			e[i].vl = 0;
		} else {
			if (vo > vend || vend - vo + vl > BS)
				return -1;
			e[i].v = b + vend - vo;
			e[i].vl = (uint16_t)vl;
		}
	}
	*flags = fl;
	*level = lv;
	return (int)nk;
}

/* omap で oid を物理のブロックに (apfsr.py の omap_lookup)。無ければ 0 */
static uint64_t omap_lookup(struct apfs *a, uint64_t omap_paddr, uint64_t oid, uint64_t maxxid)
{
	uint8_t *b = malloc(BS);
	struct ent *e = malloc(sizeof *e * MAX_ENTS);
	uint64_t res = 0;
	if (!b || !e || blk(a, omap_paddr, b) < 0)
		goto out;
	uint64_t tree = u64(b + 0x30);
	if (blk(a, tree, b) < 0)
		goto out;
	for (int depth = 0; depth < MAX_DEPTH; depth++) {
		uint16_t fl, lv;
		int n = node_entries(b, &fl, &lv, e, MAX_ENTS);
		if (n < 0)
			goto out;
		int cand = -1;
		for (int i = 0; i < n; i++) {
			if (e[i].kl < 16)
				goto out;
			uint64_t ko = u64(e[i].k), kx = u64(e[i].k + 8);
			if (ko < oid || (ko == oid && kx <= maxxid))
				cand = i;
			else
				break;
		}
		if (cand < 0)
			goto out;
		if (lv == 0) {
			if (u64(e[cand].k) == oid && e[cand].vl >= 16)
				res = u64(e[cand].v + 8);
			goto out;
		}
		if (e[cand].vl < 8 || blk(a, u64(e[cand].v), b) < 0)
			goto out;
	}
out:
	free(b);
	free(e);
	return res;
}

void apfs_fmt_uuid(const uint8_t *u, char *out)
{
	static const char *hx = "0123456789ABCDEF";
	int k = 0;
	for (int i = 0; i < 16; i++) {
		if (i == 4 || i == 6 || i == 8 || i == 10)
			out[k++] = '-';
		out[k++] = hx[u[i] >> 4];
		out[k++] = hx[u[i] & 15];
	}
	out[k] = 0;
}

int apfs_open(struct apfs *a, const wchar_t *path)
{
	memset(a, 0, sizeof *a);
	a->f = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
	if (a->f == INVALID_HANDLE_VALUE) {
		snprintf(a->err, sizeof a->err, "イメージを開けない (%lu)", GetLastError());
		return -1;
	}
	uint8_t *b = malloc(BS * 2);
	if (!b)
		return -1;
	/* GPT なら APFS の区画 (型 7C3457EF-0000-11AA-AA11-00306543ECAC) の始まり。違えば 0 (コンテナだけのイメージ) */
	if (rd(a, 512, b, 92) == 0 && !memcmp(b, "EFI PART", 8)) {
		uint64_t ent_lba = u64(b + 72);
		uint32_t nent = u32(b + 80), esz = u32(b + 84);
		static const uint8_t apfs_type[16] = {0xEF, 0x57, 0x34, 0x7C, 0x00, 0x00, 0xAA, 0x11,
						      0xAA, 0x11, 0x00, 0x30, 0x65, 0x43, 0xEC, 0xAC};
		if (esz >= 128 && esz <= 4096 && nent > 0 && nent <= 1024) {
			uint8_t *tab = malloc((size_t)nent * esz);
			if (tab && rd(a, ent_lba * 512, tab, nent * esz) == 0) {
				for (uint32_t i = 0; i < nent; i++) {
					if (!memcmp(tab + (size_t)i * esz, apfs_type, 16)) {
						a->off = u64(tab + (size_t)i * esz + 32) * 512;
						break;
					}
				}
			}
			free(tab);
		}
	}
	/* コンテナ: 最新の checkpoint の NXSB */
	if (rd(a, a->off, b, BS) < 0 || memcmp(b + 0x20, "NXSB", 4)) {
		snprintf(a->err, sizeof a->err, "APFS のコンテナが見つからない");
		free(b);
		return -1;
	}
	uint64_t desc_base = u64(b + 0x70);
	uint32_t desc_blocks = u32(b + 0x68) & 0x7fffffff;
	uint8_t *nx = b + BS;
	int found = 0;
	for (uint32_t i = 0; i < desc_blocks && i < 100000; i++) {
		uint8_t *c = b;
		if (blk(a, desc_base + i, c) < 0)
			break;
		if (!memcmp(c + 0x20, "NXSB", 4)) {
			uint64_t xid = u64(c + 0x10);
			if (!found || xid > a->nx_xid) {
				a->nx_xid = xid;
				memcpy(nx, c, BS);
				found = 1;
			}
		}
	}
	if (!found) {
		snprintf(a->err, sizeof a->err, "checkpoint の NXSB が見つからない");
		free(b);
		return -1;
	}
	a->nx_omap = u64(nx + 0xa0);
	uint64_t oids[100];
	for (int i = 0; i < 100; i++)
		oids[i] = u64(nx + 0xb8 + i * 8);
	for (int i = 0; i < 100 && a->nvols < APFS_MAX_VOLS; i++) {
		if (!oids[i])
			continue;
		uint64_t pa = omap_lookup(a, a->nx_omap, oids[i], a->nx_xid);
		if (!pa || blk(a, pa, b) < 0 || memcmp(b + 0x20, "APSB", 4))
			continue;
		struct apfs_vol *v = &a->vols[a->nvols++];
		memcpy(v->name, b + 0x2c0, 256);
		v->name[256] = 0;
		v->role = u16(b + 0x3c4);
		memcpy(v->uuid, b + 0xf0, 16);
		memcpy(v->group, b + 0x3f0, 16);
		v->xid = u64(b + 0x10);
		v->incompat = u64(b + 0x38);
		v->omap = u64(b + 0x80);
		v->root = u64(b + 0x88);
		v->root_type = u32(b + 0x74);
		v->snap_tree = u64(b + 0x98);
		v->snap_type = u32(b + 0x7c);
		v->sb_paddr = pa;
		v->fext = u64(b + 0x408);
	}
	free(b);
	a->err[0] = 0;
	return 0;
}

void apfs_close(struct apfs *a)
{
	if (a->f && a->f != INVALID_HANDLE_VALUE)
		CloseHandle(a->f);
	a->f = INVALID_HANDLE_VALUE;
}

/* ボリュームの木の節 (封印したボリュームは物理、ほかは omap) */
static int vnode(struct apfs *a, const struct apfs_vol *v, uint64_t oid, uint32_t tree_type, uint8_t *b)
{
	if (tree_type & 0x40000000)
		return blk(a, oid, b);
	uint64_t pa = omap_lookup(a, v->omap, oid, v->xid);
	if (!pa) {
		snprintf(a->err, sizeof a->err, "omap に無い oid %llu", (unsigned long long)oid);
		return -1;
	}
	return blk(a, pa, b);
}

typedef int (*rec_fn)(const struct ent *e, void *ctx);

static int key_cmp(uint64_t ko, uint32_t kt, uint64_t oid, uint32_t typ)
{
	if (ko != oid)
		return ko < oid ? -1 : 1;
	if (kt != typ)
		return kt < typ ? -1 : 1;
	return 0;
}

/* (oid, 型) の合う記録を全部 fn に渡す (apfsr.py の records)。fn が 0 以外を返せば止める */
static int records_walk(struct apfs *a, const struct apfs_vol *v, uint64_t node_oid, uint64_t rel, uint64_t oid, uint32_t typ, rec_fn fn,
			void *ctx, int depth)
{
	if (depth > MAX_DEPTH)
		return -1;
	uint8_t *b = malloc(BS);
	struct ent *e = malloc(sizeof *e * MAX_ENTS);
	int r = -1;
	if (!b || !e || vnode(a, v, node_oid, v->root_type, b) < 0)
		goto out;
	uint16_t fl, lv;
	int n = node_entries(b, &fl, &lv, e, MAX_ENTS);
	if (n < 0)
		goto out;
	if (depth == 0 && (fl & 8) && !(v->root_type & 0x40000000))
		rel = v->root;
	r = 0;
	for (int i = 0; i < n && r == 0; i++) {
		if (e[i].kl < 8)
			continue;
		uint64_t kw = u64(e[i].k);
		uint64_t ko = kw & 0x0fffffffffffffffull;
		uint32_t kt = (uint32_t)(kw >> 60);
		if (lv == 0) {
			if (ko == oid && kt == typ)
				r = fn(&e[i], ctx);
			continue;
		}
		if (key_cmp(ko, kt, oid, typ) > 0)
			break;
		if (i + 1 < n && e[i + 1].kl >= 8) {
			uint64_t nw = u64(e[i + 1].k);
			if (key_cmp(nw & 0x0fffffffffffffffull, (uint32_t)(nw >> 60), oid, typ) < 0)
				continue;
		}
		if (e[i].vl < 8)
			continue;
		r = records_walk(a, v, u64(e[i].v) + rel, rel, oid, typ, fn, ctx, depth + 1);
	}
out:
	free(b);
	free(e);
	return r < 0 ? -1 : r;
}

static int records(struct apfs *a, const struct apfs_vol *v, uint64_t oid, uint32_t typ, rec_fn fn, void *ctx)
{
	return records_walk(a, v, v->root, 0, oid, typ, fn, ctx, 0);
}

/* ディレクトリの中から名前を探す (大文字小文字の違いだけなら、合うものが無い時に使う) */
struct find_ctx {
	const char *name;
	size_t len;
	int hashed;
	uint64_t exact, nocase;
};

static int find_child(const struct ent *e, void *p)
{
	struct find_ctx *c = p;
	const uint8_t *nm;
	size_t nl;
	if (c->hashed) {
		if (e->kl < 12)
			return 0;
		nl = u32(e->k + 8) & 0x3ff;
		nm = e->k + 12;
		if (12 + nl > e->kl)
			return 0;
	} else {
		if (e->kl < 10)
			return 0;
		nl = u16(e->k + 8);
		nm = e->k + 10;
		if (10 + nl > e->kl)
			return 0;
	}
	if (nl == 0 || e->vl < 8)
		return 0;
	nl--; /* 終わりの 0 */
	if (nl != c->len)
		return 0;
	if (!memcmp(nm, c->name, nl)) {
		c->exact = u64(e->v);
		return 1;
	}
	if (!c->nocase && !_strnicmp((const char *)nm, c->name, nl))
		c->nocase = u64(e->v);
	return 0;
}

static uint64_t lookup(struct apfs *a, const struct apfs_vol *v, const char *path)
{
	uint64_t ino = 2;
	const char *p = path;
	while (*p) {
		while (*p == '/')
			p++;
		if (!*p)
			break;
		const char *q = strchr(p, '/');
		size_t len = q ? (size_t)(q - p) : strlen(p);
		struct find_ctx c = {.name = p, .len = len, .hashed = (v->incompat & 9) != 0};
		if (records(a, v, ino, 9, find_child, &c) < 0)
			return 0;
		ino = c.exact ? c.exact : c.nocase;
		if (!ino)
			return 0;
		p += len;
	}
	return ino;
}

struct inode_ctx {
	uint64_t priv, size;
	int found;
};

static int inode_rec(const struct ent *e, void *p)
{
	struct inode_ctx *c = p;
	if (e->vl < 92)
		return 0;
	c->priv = u64(e->v + 8);
	c->size = 0;
	/* xfields: 数 (2)、使った大きさ (2)、頭 (型 1、旗 1、大きさ 2) を数だけ、その後に中身 (8 そろえ)。型 8 が dstream (最初の 8 が大きさ) */
	const uint8_t *x = e->v + 92;
	size_t xl = e->vl - 92;
	if (xl >= 4) {
		unsigned n = u16(x);
		size_t off = 4 + (size_t)n * 4;
		for (unsigned i = 0; i < n && 4 + i * 4 + 4 <= xl; i++) {
			unsigned t = x[4 + i * 4];
			unsigned sz = u16(x + 6 + i * 4);
			if (t == 8 && off + 8 <= xl)
				c->size = u64(x + off);
			off += (sz + 7u) & ~7u;
		}
	}
	c->found = 1;
	return 1;
}

struct extent {
	uint64_t la, len, pb;
};

struct ext_ctx {
	struct extent *ex;
	int n, cap;
};

static int extent_rec(const struct ent *e, void *p)
{
	struct ext_ctx *c = p;
	if (e->kl < 16 || e->vl < 16)
		return 0;
	if (c->n == c->cap) {
		int cap = c->cap ? c->cap * 2 : 16;
		struct extent *nx = realloc(c->ex, sizeof *nx * (size_t)cap);
		if (!nx)
			return -1;
		c->ex = nx;
		c->cap = cap;
	}
	c->ex[c->n].la = u64(e->k + 8);
	c->ex[c->n].len = u64(e->v) & 0x00ffffffffffffffull;
	c->ex[c->n].pb = u64(e->v + 8);
	c->n++;
	return 0;
}

static const struct apfs_vol *find_vol(struct apfs *a, const char *name)
{
	char u[37];
	for (int i = 0; i < a->nvols; i++) {
		apfs_fmt_uuid(a->vols[i].uuid, u);
		if (!strcmp(a->vols[i].name, name) || !_stricmp(u, name))
			return &a->vols[i];
	}
	return NULL;
}

int apfs_get(struct apfs *a, const char *volname, const char *path, const wchar_t *outpath)
{
	const struct apfs_vol *v = find_vol(a, volname);
	if (!v) {
		snprintf(a->err, sizeof a->err, "ボリュームが無い: %s", volname);
		return -1;
	}
	if (v->incompat & 0x20) {
		snprintf(a->err, sizeof a->err, "封印したボリュームのファイルは読まない: %s", volname);
		return -1;
	}
	uint64_t ino = lookup(a, v, path);
	if (!ino) {
		snprintf(a->err, sizeof a->err, "無い: %s", path);
		return -1;
	}
	struct inode_ctx ic = {0};
	if (records(a, v, ino, 3, inode_rec, &ic) < 0 || !ic.found) {
		snprintf(a->err, sizeof a->err, "inode が読めない: %s", path);
		return -1;
	}
	if (ic.size > (64u << 20)) {
		snprintf(a->err, sizeof a->err, "大きすぎる: %s (%llu バイト)", path, (unsigned long long)ic.size);
		return -1;
	}
	struct ext_ctx ec = {0};
	if (records(a, v, ic.priv, 8, extent_rec, &ec) < 0) {
		free(ec.ex);
		snprintf(a->err, sizeof a->err, "extent が読めない: %s", path);
		return -1;
	}
	uint8_t *data = calloc(1, (size_t)ic.size + 1);
	int ok = data != NULL;
	for (int i = 0; ok && i < ec.n; i++) {
		struct extent *x = &ec.ex[i];
		if (x->la >= ic.size)
			continue;
		uint64_t n = x->len;
		if (x->la + n > ic.size)
			n = ic.size - x->la;
		if (x->pb && rd(a, a->off + x->pb * BS, data + x->la, (DWORD)n) < 0)
			ok = 0;
	}
	free(ec.ex);
	if (ok) {
		HANDLE h = CreateFileW(outpath, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
		DWORD w = 0;
		ok = h != INVALID_HANDLE_VALUE && WriteFile(h, data, (DWORD)ic.size, &w, NULL) && w == ic.size;
		if (h != INVALID_HANDLE_VALUE)
			CloseHandle(h);
		if (!ok)
			snprintf(a->err, sizeof a->err, "書けない (%lu)", GetLastError());
	}
	free(data);
	return ok ? 0 : -1;
}

/* ディレクトリの記録の名前を fn に渡す */
struct dir_ctx {
	int hashed;
	void (*fn)(const char *name, void *ctx);
	void *ctx;
};

static int dir_rec(const struct ent *e, void *p)
{
	struct dir_ctx *c = p;
	const uint8_t *nm;
	size_t nl;
	if (c->hashed) {
		if (e->kl < 12)
			return 0;
		nl = u32(e->k + 8) & 0x3ff;
		nm = e->k + 12;
		if (12 + nl > e->kl)
			return 0;
	} else {
		if (e->kl < 10)
			return 0;
		nl = u16(e->k + 8);
		nm = e->k + 10;
		if (10 + nl > e->kl)
			return 0;
	}
	char name[1024];
	if (nl == 0 || nl > sizeof name)
		return 0;
	memcpy(name, nm, nl - 1);
	name[nl - 1] = 0;
	c->fn(name, c->ctx);
	return 0;
}

int apfs_dir(struct apfs *a, uint16_t role, const char *path, void (*fn)(const char *name, void *ctx), void *ctx)
{
	int any = 0;
	for (int i = 0; i < a->nvols; i++) {
		const struct apfs_vol *v = &a->vols[i];
		if (v->role != role || (v->incompat & 0x20))
			continue;
		uint64_t ino = lookup(a, v, path);
		if (!ino)
			continue;
		struct dir_ctx c = {(v->incompat & 9) != 0, fn, ctx};
		if (records(a, v, ino, 9, dir_rec, &c) == 0)
			any = 1;
	}
	return any ? 0 : -1;
}

/* inode の bsd_flags (値の 68 バイト目) */
static int inode_flags_rec(const struct ent *e, void *p)
{
	if (e->vl < 92)
		return 0;
	*(uint32_t *)p = u32(e->v + 68);
	return 1;
}

int apfs_file_extents(struct apfs *a, uint16_t role, const char *path, struct apfs_extent *out, int max, int *n, uint64_t *size)
{
	/* 役の合う封印していないボリュームを順に引く (Data の役のボリュームは、入れた macOS ごとに 1 つずつある) */
	const struct apfs_vol *v = NULL;
	uint64_t ino = 0;
	for (int i = 0; i < a->nvols && !ino; i++)
		if (a->vols[i].role == role && !(a->vols[i].incompat & 0x20) && (ino = lookup(a, &a->vols[i], path)) != 0)
			v = &a->vols[i];
	if (!v) {
		snprintf(a->err, sizeof a->err, "役 %#x のどのボリュームにも無い: %s", role, path);
		return -1;
	}
	struct inode_ctx ic = {0};
	uint32_t bsd = 0;
	if (!ino || records(a, v, ino, 3, inode_rec, &ic) < 0 || !ic.found || records(a, v, ino, 3, inode_flags_rec, &bsd) < 0) {
		snprintf(a->err, sizeof a->err, "無い: %s", path);
		return -1;
	}
	if (bsd & 0x20) {
		snprintf(a->err, sizeof a->err, "圧縮されている (decmpfs): %s", path);
		return -1;
	}
	struct ext_ctx ec = {0};
	if (records(a, v, ic.priv, 8, extent_rec, &ec) < 0) {
		free(ec.ex);
		snprintf(a->err, sizeof a->err, "extent が読めない: %s", path);
		return -1;
	}
	int k = 0;
	for (int i = 0; i < ec.n && k < max; i++)
		out[k++] = (struct apfs_extent){ec.ex[i].la, ec.ex[i].len, ec.ex[i].pb ? a->off + ec.ex[i].pb * BS : 0};
	int all = ec.n <= max;
	free(ec.ex);
	if (!all) {
		snprintf(a->err, sizeof a->err, "extent が多すぎる: %s", path);
		return -1;
	}
	*n = k;
	*size = ic.size;
	return 0;
}

/* スナップショットの名前 (snap_meta の木の型 11 の記録。値の最初の 8 が xid) */
struct snap_ctx {
	uint64_t best_xid;
	char best[256];
	int n;
	int is_upd; /* 1 = com.apple.os.update- (優先), 0 = com.apple.bless. (フォールバック) */
};

static int snap_walk(struct apfs *a, const struct apfs_vol *v, uint64_t oid, struct snap_ctx *c, int depth)
{
	if (depth > MAX_DEPTH)
		return -1;
	uint8_t *b = malloc(BS);
	struct ent *e = malloc(sizeof *e * MAX_ENTS);
	int r = -1;
	if (!b || !e || vnode(a, v, oid, v->snap_type, b) < 0)
		goto out;
	uint16_t fl, lv;
	int n = node_entries(b, &fl, &lv, e, MAX_ENTS);
	if (n < 0)
		goto out;
	r = 0;
	for (int i = 0; i < n && r == 0; i++) {
		if (e[i].kl < 8)
			continue;
		if (lv) {
			if (e[i].vl >= 8)
				r = snap_walk(a, v, u64(e[i].v), c, depth + 1);
			continue;
		}
		if ((u64(e[i].k) >> 60) != 11 || e[i].kl < 10 || e[i].vl < 8)
			continue;
		size_t ln = u16(e[i].k + 8);
		if (10 + ln > e[i].kl)
			continue;
		char nm[256];
		size_t k = 0;
		for (; k < ln && k < sizeof nm - 1 && e[i].k[10 + k]; k++)
			nm[k] = (char)e[i].k[10 + k];
		nm[k] = 0;
		int upd = !strncmp(nm, "com.apple.os.update-", 20);
		int bls = !strncmp(nm, "com.apple.bless.", 16);
		if (!upd && !bls)
			continue;
		uint64_t xid = u64(e[i].v);
		if (!c->n || (upd && !c->is_upd) || (upd == c->is_upd && xid > c->best_xid)) {
			c->best_xid = xid;
			c->is_upd = upd;
			strcpy(c->best, nm);
		}
		c->n++;
	}
out:
	free(b);
	free(e);
	return r;
}

int apfs_bootinfo(struct apfs *a, struct apfs_bootinfo *bi)
{
	memset(bi, 0, sizeof *bi);
	const struct apfs_vol *sv = NULL, *pre = NULL;
	int nsys = 0, npre = 0;
	for (int i = 0; i < a->nvols; i++) {
		if (a->vols[i].role == 0x0001) {
			sv = &a->vols[i];
			nsys++;
		}
		if (a->vols[i].role == 0x0010) {
			pre = &a->vols[i];
			npre++;
		}
	}
	if (nsys != 1) {
		snprintf(a->err, sizeof a->err, "System のボリューム (役 0x0001) が %d 個", nsys);
		return -1;
	}
	static const uint8_t zero[16];
	if (!memcmp(sv->group, zero, 16)) {
		snprintf(a->err, sizeof a->err, "System のボリューム %s にボリュームグループが無い", sv->name);
		return -1;
	}
	if (npre != 1) {
		snprintf(a->err, sizeof a->err, "Preboot のボリューム (役 0x0010) が %d 個", npre);
		return -1;
	}
	struct snap_ctx sc = {0};
	if (sv->snap_tree && snap_walk(a, sv, sv->snap_tree, &sc, 0) < 0)
		return -1;
	if (!sc.n) {
		snprintf(a->err, sizeof a->err, "System のボリューム %s に com.apple.os.update- のスナップショットが無い", sv->name);
		return -1;
	}
	apfs_fmt_uuid(sv->uuid, bi->system);
	apfs_fmt_uuid(sv->group, bi->group);
	apfs_fmt_uuid(pre->uuid, bi->preboot);
	strcpy(bi->snap, sc.best);
	strcpy(bi->name, sv->name);
	bi->nsnap = sc.n;
	return 0;
}

int apfs_vol_dir(struct apfs *a, int vol_idx, const char *path, void (*fn)(const char *name, void *ctx), void *ctx)
{
	if (vol_idx < 0 || vol_idx >= a->nvols)
		return -1;
	const struct apfs_vol *v = &a->vols[vol_idx];
	uint64_t ino = lookup(a, v, path);
	if (!ino)
		return -1;
	struct dir_ctx c = {(v->incompat & 9) != 0, fn, ctx};
	return records(a, v, ino, 9, dir_rec, &c);
}

/* xattr レコード (型 4) から com.apple.decmpfs と com.apple.ResourceFork を読み取る */
struct xattr_ctx {
	int has_decmpfs;
	uint32_t cmp_type;
	uint64_t uncomp_size;
	int has_rfork;
	uint64_t rfork_priv;
	uint64_t rfork_len;
};

static int xattr_rec(const struct ent *e, void *p)
{
	struct xattr_ctx *c = p;
	if (e->kl < 10 || e->vl < 4)
		return 0;
	uint16_t nl = u16(e->k + 8);
	if (nl == 0 || 10 + nl > e->kl)
		return 0;
	const char *nm = (const char *)(e->k + 10);
	size_t nlen = (size_t)nl - 1;
	uint16_t fl = u16(e->v), dl = u16(e->v + 2);
	if (nlen == 17 && !memcmp(nm, "com.apple.decmpfs", 17)) {
		if ((fl & 2) && dl >= 16 && e->vl >= 4 + 16 && !memcmp(e->v + 4, "fpmc", 4)) {
			c->has_decmpfs = 1;
			c->cmp_type = u32(e->v + 8);
			c->uncomp_size = u64(e->v + 12);
		}
	} else if (nlen == 22 && !memcmp(nm, "com.apple.ResourceFork", 22)) {
		if (!(fl & 2) && e->vl >= 20) {
			c->has_rfork = 1;
			c->rfork_priv = u64(e->v + 4);
			c->rfork_len = u64(e->v + 12);
		}
	}
	return 0;
}

/* 封印ボリュームの File Extent Tree (物理 B-tree) から priv_id の extent を収集する */
static int fext_walk(struct apfs *a, uint64_t paddr, uint64_t priv_id, struct ext_ctx *ec, int depth)
{
	if (depth > MAX_DEPTH)
		return -1;
	uint8_t *b = malloc(BS);
	struct ent *e = malloc(sizeof *e * MAX_ENTS);
	int r = -1;
	if (!b || !e || blk(a, paddr, b) < 0)
		goto out;
	uint16_t fl, lv;
	int n = node_entries(b, &fl, &lv, e, MAX_ENTS);
	if (n < 0)
		goto out;
	r = 0;
	for (int i = 0; i < n && r == 0; i++) {
		if (e[i].kl < 8)
			continue;
		uint64_t kp = u64(e[i].k);
		if (lv == 0) {
			if (kp == priv_id)
				r = extent_rec(&e[i], ec);
			continue;
		}
		if (kp > priv_id)
			break;
		if (i + 1 < n && e[i + 1].kl >= 8 && u64(e[i + 1].k) < priv_id)
			continue;
		if (e[i].vl < 8)
			continue;
		r = fext_walk(a, u64(e[i].v), priv_id, ec, depth + 1);
	}
out:
	free(b);
	free(e);
	return r < 0 ? -1 : r;
}

static int write_stream_to_file(struct apfs *a, const struct apfs_vol *v, uint64_t priv_id, uint64_t total_size, const wchar_t *outpath)
{
	struct ext_ctx ec = {0};
	int er = ((v->incompat & 0x20) && v->fext) ? fext_walk(a, v->fext, priv_id, &ec, 0) : records(a, v, priv_id, 8, extent_rec, &ec);
	if (er < 0) {
		free(ec.ex);
		snprintf(a->err, sizeof a->err, "ファイルのブロック情報を読み取れませんでした");
		return -1;
	}
	HANDLE h = CreateFileW(outpath, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
	if (h == INVALID_HANDLE_VALUE) {
		free(ec.ex);
		snprintf(a->err, sizeof a->err, "出力ファイルを作成できませんでした (%lu)", GetLastError());
		return -1;
	}
	const size_t BUF = 4u << 20;
	uint8_t *buf = malloc(BUF);
	int ok = buf != NULL;
	uint64_t written_end = 0;
	for (int i = 0; ok && i < ec.n; i++) {
		struct extent *x = &ec.ex[i];
		if (x->la >= total_size)
			continue;
		uint64_t len = x->len;
		if (x->la + len > total_size)
			len = total_size - x->la;
		LARGE_INTEGER pos = {.QuadPart = (LONGLONG)x->la};
		if (!SetFilePointerEx(h, pos, NULL, FILE_BEGIN)) {
			ok = 0;
			break;
		}
		uint64_t done = 0;
		while (done < len && ok) {
			DWORD chunk = (DWORD)(len - done > BUF ? BUF : len - done);
			if (x->pb) {
				if (rd(a, a->off + x->pb * BS + done, buf, chunk) < 0) {
					ok = 0;
					break;
				}
			} else {
				memset(buf, 0, chunk);
			}
			DWORD w = 0;
			if (!WriteFile(h, buf, chunk, &w, NULL) || w != chunk) {
				ok = 0;
				break;
			}
			done += chunk;
		}
		if (x->la + len > written_end)
			written_end = x->la + len;
	}
	if (ok) {
		LARGE_INTEGER eof = {.QuadPart = (LONGLONG)total_size};
		if (!SetFilePointerEx(h, eof, NULL, FILE_BEGIN) || !SetEndOfFile(h))
			ok = 0;
	}
	free(buf);
	free(ec.ex);
	CloseHandle(h);
	if (!ok && !a->err[0])
		snprintf(a->err, sizeof a->err, "ファイル書き出し中にエラーが発生しました (%lu)", GetLastError());
	return ok ? 0 : -1;
}

static int lzvn_decode(const uint8_t *s, const uint8_t *e, uint8_t *o, uint8_t *oe, uint8_t *os)
{
	size_t D = 0;
	while (s < e) {
		uint32_t c = *s, L = 0, M = 0;
		if (c == 6)
			return o == oe ? 0 : -1;
		if (c == 0x0e || c == 0x16) {
			s++;
			continue;
		}
		if (c == 0xe0) {
			if (e - s < 2)
				return -1;
			L = s[1] + 16u;
			s += 2;
		} else if (c > 0xe0 && c < 0xf0) {
			L = c & 15;
			s++;
		} else if (c == 0xf0) {
			if (e - s < 2)
				return -1;
			M = s[1] + 16u;
			s += 2;
		} else if (c > 0xf0) {
			M = c & 15;
			s++;
		} else if (c >= 0xa0 && c < 0xc0) {
			if (e - s < 3)
				return -1;
			uint16_t v = (uint16_t)(s[1] | (uint16_t)s[2] << 8);
			L = (c >> 3) & 3;
			M = ((c & 7) << 2 | (v & 3)) + 3;
			D = v >> 2;
			s += 3;
		} else if ((c & 0xf0) == 0x70 || (c & 0xf0) == 0xd0) {
			return -1;
		} else {
			L = c >> 6;
			M = ((c >> 3) & 7) + 3;
			if ((c & 7) == 7) {
				if (e - s < 3)
					return -1;
				D = (size_t)(s[1] | (uint16_t)s[2] << 8);
				s += 3;
			} else if ((c & 7) == 6) {
				if (c < 0x40)
					return -1;
				s++;
			} else {
				if (e - s < 2)
					return -1;
				D = ((size_t)(c & 7) << 8) | s[1];
				s += 2;
			}
		}
		if (L > (size_t)(oe - o) || L > (size_t)(e - s))
			return -1;
		memcpy(o, s, L);
		o += L;
		s += L;
		if (M) {
			if (!D || D > (size_t)(o - os) || M > (size_t)(oe - o))
				return -1;
			for (uint32_t i = 0; i < M; i++, o++)
				*o = o[-(ptrdiff_t)D];
		}
	}
	return -1;
}

static int decode_lzvn_fork(const wchar_t *fork_path, const wchar_t *outpath, uint64_t uncomp_size, char *err, size_t errcap)
{
	HANDLE hf = CreateFileW(fork_path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
	if (hf == INVALID_HANDLE_VALUE) {
		snprintf(err, errcap, "圧縮フォークを開けませんでした (%lu)", GetLastError());
		return -1;
	}
	LARGE_INTEGER fsz = {0};
	if (!GetFileSizeEx(hf, &fsz) || fsz.QuadPart < 8 || fsz.QuadPart > (256ll << 20)) {
		CloseHandle(hf);
		snprintf(err, errcap, "圧縮フォークのサイズが不正です");
		return -1;
	}
	uint8_t *in = malloc((size_t)fsz.QuadPart);
	DWORD got = 0;
	int ok = in && ReadFile(hf, in, (DWORD)fsz.QuadPart, &got, NULL) && got == (DWORD)fsz.QuadPart;
	CloseHandle(hf);
	if (!ok) {
		free(in);
		snprintf(err, errcap, "圧縮フォークを読み取れませんでした");
		return -1;
	}
	uint32_t nb = (uint32_t)((uncomp_size + 65535ull) / 65536ull);
	if (nb == 0 || (uint64_t)fsz.QuadPart < (uint64_t)(nb + 1) * 4) {
		free(in);
		snprintf(err, errcap, "LZVN ブロック表が不正です");
		return -1;
	}
	HANDLE ho = CreateFileW(outpath, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
	if (ho == INVALID_HANDLE_VALUE) {
		free(in);
		snprintf(err, errcap, "展開先ファイルを作成できませんでした (%lu)", GetLastError());
		return -1;
	}
	uint8_t *blkbuf = malloc(65536);
	ok = blkbuf != NULL;
	for (uint32_t i = 0; ok && i < nb; i++) {
		uint32_t a0 = u32(in + (size_t)i * 4), a1 = u32(in + (size_t)(i + 1) * 4);
		uint32_t want = (uint32_t)((uncomp_size - (uint64_t)i * 65536ull) < 65536ull ? (uncomp_size - (uint64_t)i * 65536ull) : 65536ull);
		if (a1 < a0 || a1 > (uint32_t)fsz.QuadPart) {
			ok = 0;
			break;
		}
		uint32_t clen = a1 - a0;
		const uint8_t *src = in + a0;
		if (clen == want + 1 && src[0] == 0x06) {
			memcpy(blkbuf, src + 1, want);
		} else if (lzvn_decode(src, src + clen, blkbuf, blkbuf + want, blkbuf) != 0) {
			ok = 0;
			break;
		}
		DWORD w = 0;
		if (!WriteFile(ho, blkbuf, want, &w, NULL) || w != want)
			ok = 0;
	}
	free(blkbuf);
	free(in);
	CloseHandle(ho);
	if (!ok) {
		DeleteFileW(outpath);
		snprintf(err, errcap, "LZVN 透過圧縮の展開に失敗しました");
		return -1;
	}
	return 0;
}

int apfs_extract_file(struct apfs *a, int vol_idx, const char *path, const wchar_t *outpath, const wchar_t *zbmdec_exe)
{
	if (vol_idx < 0 || vol_idx >= a->nvols) {
		snprintf(a->err, sizeof a->err, "ボリューム番号が範囲外です");
		return -1;
	}
	const struct apfs_vol *v = &a->vols[vol_idx];
	uint64_t ino = lookup(a, v, path);
	if (!ino) {
		snprintf(a->err, sizeof a->err, "ファイルが見つかりません: %s", path);
		return -1;
	}
	struct xattr_ctx xc = {0};
	if (records(a, v, ino, 4, xattr_rec, &xc) < 0)
		return -1;
	wchar_t tmp[MAX_PATH + 32];
	swprintf(tmp, sizeof tmp / sizeof tmp[0], L"%ls.part", outpath);

	if (xc.has_decmpfs && xc.has_rfork) {
		wchar_t forkp[MAX_PATH + 32];
		swprintf(forkp, sizeof forkp / sizeof forkp[0], L"%ls.fork", outpath);
		if (write_stream_to_file(a, v, xc.rfork_priv, xc.rfork_len, forkp) < 0) {
			DeleteFileW(forkp);
			return -1;
		}
		int r = -1;
		if (xc.cmp_type == 8) {
			r = decode_lzvn_fork(forkp, tmp, xc.uncomp_size, a->err, sizeof a->err);
		} else if (xc.cmp_type == 14) {
			if (!zbmdec_exe || !zbmdec_exe[0]) {
				snprintf(a->err, sizeof a->err, "zbmdec.exe が指定されていません");
			} else {
				wchar_t cmd[MAX_PATH * 3 + 64];
				swprintf(cmd, sizeof cmd / sizeof cmd[0], L"\"%ls\" \"%ls\" \"%ls\" %llu", zbmdec_exe, forkp, tmp,
					 (unsigned long long)xc.uncomp_size);
				STARTUPINFOW si = {.cb = sizeof si};
				PROCESS_INFORMATION pi = {0};
				if (CreateProcessW(zbmdec_exe, cmd, NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi)) {
					WaitForSingleObject(pi.hProcess, INFINITE);
					DWORD ec = 1;
					GetExitCodeProcess(pi.hProcess, &ec);
					CloseHandle(pi.hThread);
					CloseHandle(pi.hProcess);
					if (ec == 0)
						r = 0;
					else
						snprintf(a->err, sizeof a->err, "zbmdec.exe が終了コード %lu で失敗しました", ec);
				} else {
					snprintf(a->err, sizeof a->err, "zbmdec.exe を起動できませんでした (%lu)", GetLastError());
				}
			}
		} else {
			snprintf(a->err, sizeof a->err, "未対応の透過圧縮形式です (type=%u): %s", xc.cmp_type, path);
		}
		DeleteFileW(forkp);
		if (r != 0) {
			DeleteFileW(tmp);
			return -1;
		}
	} else {
		struct inode_ctx ic = {0};
		if (records(a, v, ino, 3, inode_rec, &ic) < 0 || !ic.found) {
			snprintf(a->err, sizeof a->err, "inode を読み取れませんでした: %s", path);
			return -1;
		}
		if (write_stream_to_file(a, v, ic.priv, ic.size, tmp) < 0) {
			DeleteFileW(tmp);
			return -1;
		}
	}
	if (!MoveFileExW(tmp, outpath, MOVEFILE_REPLACE_EXISTING)) {
		DeleteFileW(tmp);
		snprintf(a->err, sizeof a->err, "出力ファイルを確定できませんでした (%lu)", GetLastError());
		return -1;
	}
	return 0;
}

static uint64_t apfs_fletcher64(const uint8_t *blk4k)
{
	uint64_t s1 = 0, s2 = 0;
	for (size_t o = 8; o < BS; o += 4) {
		s1 = (s1 + (uint64_t)u32(blk4k + o)) % 0xffffffffull;
		s2 = (s2 + s1) % 0xffffffffull;
	}
	uint64_t c1 = 0xffffffffull - ((s1 + s2) % 0xffffffffull);
	uint64_t c2 = 0xffffffffull - ((s1 + c1) % 0xffffffffull);
	return (c2 << 32) | c1;
}

int apfs_patch_volgroup(const wchar_t *img_path, char *err, size_t errcap)
{
	struct apfs a;
	if (apfs_open(&a, img_path) < 0) {
		snprintf(err, errcap, "%s", a.err);
		return -1;
	}
	const struct apfs_vol *sv = NULL, *dv = NULL;
	int ns = 0, nd = 0;
	for (int i = 0; i < a.nvols; i++) {
		if (a.vols[i].role == 0x0001) {
			sv = &a.vols[i];
			ns++;
		} else if (a.vols[i].role == 0x0040) {
			dv = &a.vols[i];
			nd++;
		}
	}
	if (ns != 1 || nd != 1) {
		snprintf(err, errcap, "System/Data ボリューム構成が想定外です (System=%d, Data=%d)", ns, nd);
		apfs_close(&a);
		return -1;
	}
	uint64_t apfs_off = a.off;
	uint64_t spa = sv->sb_paddr, dpa = dv->sb_paddr;
	uint8_t grp[16];
	memcpy(grp, dv->uuid, 16);
	apfs_close(&a);

	HANDLE h = CreateFileW(img_path, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
	if (h == INVALID_HANDLE_VALUE) {
		snprintf(err, errcap, "ボリュームグループ更新のためイメージを開けませんでした (%lu)", GetLastError());
		return -1;
	}
	uint8_t *b = malloc(BS);
	int ok = b != NULL;
	uint64_t pas[2] = {spa, dpa};
	for (int k = 0; ok && k < 2; k++) {
		LARGE_INTEGER pos = {.QuadPart = (LONGLONG)(apfs_off + pas[k] * BS)};
		DWORD got = 0, w = 0;
		if (!SetFilePointerEx(h, pos, NULL, FILE_BEGIN) || !ReadFile(h, b, BS, &got, NULL) || got != BS || memcmp(b + 0x20, "APSB", 4)) {
			ok = 0;
			break;
		}
		if (memcmp(b + 0x3f0, grp, 16) != 0) {
			memcpy(b + 0x3f0, grp, 16);
			uint64_t cs = apfs_fletcher64(b);
			memcpy(b, &cs, 8);
			if (!SetFilePointerEx(h, pos, NULL, FILE_BEGIN) || !WriteFile(h, b, BS, &w, NULL) || w != BS) {
				ok = 0;
				break;
			}
		}
	}
	free(b);
	CloseHandle(h);
	if (!ok) {
		snprintf(err, errcap, "APFS ボリュームグループの書き込みに失敗しました (%lu)", GetLastError());
		return -1;
	}
	return 0;
}
