/*
 * SPDX-License-Identifier: MIT
 *
 * 置いたページ (4KB の番地) の集まりと、そのページに置いたもの (物理番地と保護) の控え。uproc.c (ydkproc に置いた
 * ページ) と physmem.c (カーネルの窓に置いたページ) が使う。開番地法 (0 は空き、1 は消した印。番地は 64KB 以上の
 * 4KB の倍数)。錠は呼ぶ側が持つ。
 *
 * 控え (val): PS_VAL(pa, prot) は「このビューは物理番地 pa を保護 prot で置いてある」と確かめた時だけ書く。0 は
 * 分からない (置くのに失敗したかもしれないなど)。arch 層の同期は、範囲の PTE のあるページを全部置き直す形なので、
 * 中身の変わっていないページを外して置き直していた (MapViewOfFile3 は 1 回 4 µs 余り)。控えが同じなら置き直さない
 */
#ifndef YDKD_PAGESET_H
#define YDKD_PAGESET_H

#include <stdint.h>
#include <stdlib.h>

#define PS_VAL(pa, prot) (((pa) & ~0xfffull) | 0x800u | ((uint64_t)(prot) & 0x7u))

struct pageset {
	uint64_t *slot;
	uint64_t *val;
	size_t cap, n, used; /* used は n と消した印の数 */
};

static inline size_t ps_hash(uint64_t va, size_t cap)
{
	return (size_t)(((va >> 12) * 0x9E3779B97F4A7C15ull) >> 20) & (cap - 1);
}

/* va の欄の番号 (無ければ SIZE_MAX) */
static inline size_t ps_find(const struct pageset *s, uint64_t va)
{
	if (!s || !s->n)
		return SIZE_MAX;
	for (size_t i = ps_hash(va, s->cap), k = 0; k < s->cap; k++, i = (i + 1) & (s->cap - 1)) {
		if (s->slot[i] == va)
			return i;
		if (s->slot[i] == 0)
			return SIZE_MAX;
	}
	return SIZE_MAX;
}

static inline int ps_has(const struct pageset *s, uint64_t va)
{
	return ps_find(s, va) != SIZE_MAX;
}

/* 控え (無ければ 0) */
static inline uint64_t ps_val(const struct pageset *s, uint64_t va)
{
	size_t i = ps_find(s, va);
	return i == SIZE_MAX ? 0 : s->val[i];
}

static inline int ps_grow(struct pageset *s, size_t cap)
{
	uint64_t *old = s->slot, *oldv = s->val;
	size_t ocap = s->cap;
	uint64_t *nw = calloc(cap, sizeof *nw), *nv = calloc(cap, sizeof *nv);
	if (!nw || !nv) {
		free(nw);
		free(nv);
		return -1;
	}
	s->slot = nw;
	s->val = nv;
	s->cap = cap;
	s->used = s->n;
	for (size_t j = 0; j < ocap; j++) {
		uint64_t v = old[j];
		if (v <= 1)
			continue;
		size_t i = ps_hash(v, cap);
		while (nw[i])
			i = (i + 1) & (cap - 1);
		nw[i] = v;
		nv[i] = oldv ? oldv[j] : 0;
	}
	free(old);
	free(oldv);
	return 0;
}

/* va を入れ、控えを val にする (0 は分からない) */
static inline int ps_set(struct pageset *s, uint64_t va, uint64_t val)
{
	if ((s->used + 1) * 2 > s->cap && ps_grow(s, s->cap ? (s->n * 4 > s->cap ? s->cap * 2 : s->cap) : 4096) < 0)
		return -1;
	size_t tomb = SIZE_MAX, i = ps_hash(va, s->cap);
	for (size_t k = 0; k < s->cap; k++, i = (i + 1) & (s->cap - 1)) {
		if (s->slot[i] == va) {
			s->val[i] = val;
			return 0;
		}
		if (s->slot[i] == 1 && tomb == SIZE_MAX)
			tomb = i;
		if (s->slot[i] == 0)
			break;
	}
	if (tomb != SIZE_MAX) {
		i = tomb;
	} else {
		s->used++;
	}
	s->slot[i] = va;
	s->val[i] = val;
	s->n++;
	return 0;
}

static inline int ps_add(struct pageset *s, uint64_t va)
{
	return ps_set(s, va, 0);
}

static inline void ps_del(struct pageset *s, uint64_t va)
{
	size_t i = ps_find(s, va);
	if (i != SIZE_MAX) {
		s->slot[i] = 1;
		s->val[i] = 0;
		s->n--;
	}
}

/* [lo, hi) に置いたページがあるか。del なら、あったものを集まりから外す */
#define PS_PROBE_MAX 512
static inline int ps_range(struct pageset *s, uint64_t lo, uint64_t hi, int del)
{
	if (!s || !s->n || hi <= lo)
		return 0;
	int any = 0;
	if ((hi - lo) >> 12 <= PS_PROBE_MAX) {
		for (uint64_t va = lo & ~0xfffull; va < hi; va += 0x1000) {
			if (ps_has(s, va)) {
				any = 1;
				if (!del)
					return 1;
				ps_del(s, va);
			}
		}
		return any;
	}
	for (size_t j = 0; j < s->cap; j++) {
		uint64_t v = s->slot[j];
		if (v > 1 && v >= lo && v < hi) {
			any = 1;
			if (!del)
				return 1;
			s->slot[j] = 1;
			s->val[j] = 0;
			s->n--;
		}
	}
	return any;
}

/* 控えを全部消す (置いたことは覚えたまま。保護を変える範囲が大きい時など) */
static inline void ps_forget_vals(struct pageset *s, uint64_t lo, uint64_t hi)
{
	if (!s || !s->n || hi <= lo)
		return;
	if ((hi - lo) >> 12 <= PS_PROBE_MAX) {
		for (uint64_t va = lo & ~0xfffull; va < hi; va += 0x1000) {
			size_t i = ps_find(s, va);
			if (i != SIZE_MAX)
				s->val[i] = 0;
		}
		return;
	}
	for (size_t j = 0; j < s->cap; j++)
		if (s->slot[j] > 1 && s->slot[j] >= lo && s->slot[j] < hi)
			s->val[j] = 0;
}

/* src の [lo, hi) のうち控えのあるページを dst に入れる (控えは 1)。src からは外さない */
static inline void ps_copy_known(const struct pageset *src, struct pageset *dst, uint64_t lo, uint64_t hi)
{
	if (!src || !src->n || !dst || hi <= lo)
		return;
	if ((hi - lo) >> 12 <= PS_PROBE_MAX) {
		for (uint64_t va = lo & ~0xfffull; va < hi; va += 0x1000)
			if (ps_val(src, va))
				(void)ps_set(dst, va, 1);
		return;
	}
	for (size_t j = 0; j < src->cap; j++)
		if (src->slot[j] > 1 && src->slot[j] >= lo && src->slot[j] < hi && src->val[j])
			(void)ps_set(dst, src->slot[j], 1);
}

static inline void ps_free(struct pageset *s)
{
	if (!s)
		return;
	free(s->slot);
	free(s->val);
	s->slot = s->val = NULL;
	s->cap = s->n = s->used = 0;
}

#endif
