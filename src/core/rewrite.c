/*
 * SPDX-License-Identifier: MIT
 *
 * コード領域の表と syscall 命令の書き換え (core.h)。
 *
 * - 領域は [lo, hi) の範囲で、書き換えた syscall 命令の番地を昇順に持つ。VEH が int3 を見たら、その番地が
 *   どこかの領域の表にあるかを二分探索で調べる
 * - 書き換えは x86dec の線形スイープで命令の境にある `0F 05` (長さ 2) だけを `CC 90` にする。プレフィックスの付いた
 *   syscall は今は書き換えず、数だけ数える (ゲストがそこで syscall を実行すると NT のカーネルに入ってしまうので、
 *   見つけたらログに出す)
 * - 速い経路 (int3 を通らずトランポリンへ jmp する。yadokari の fast.c) はまだ無い。Darwin の libsyscall の並びは
 *   `movl $NR,%eax; movq %rcx,%r10; syscall` で、Linux と違う (設計書 4.3)
 *
 * 表を変えるのは読み込みと munmap のときだけなので、SRW ロックで守る (VEH は共有で読む)。
 */
#include <stdlib.h>
#include <string.h>
#include "core.h"
#include "x86dec.h"

struct region {
	u64 lo, hi;
	u64 *sites;
	size_t n, cap;
};

#define MAX_REGIONS 4096
static struct region regions[MAX_REGIONS];
static size_t nregions;
static SRWLOCK lock = SRWLOCK_INIT;

static struct region *find_region(u64 va)
{
	for (size_t i = 0; i < nregions; i++)
		if (va >= regions[i].lo && va < regions[i].hi)
			return &regions[i];
	return NULL;
}

int core_region_add(u64 lo, u64 hi)
{
	if (lo >= hi)
		return -1;
	AcquireSRWLockExclusive(&lock);
	int r = -1;
	for (size_t i = 0; i < nregions; i++)
		if (lo < regions[i].hi && regions[i].lo < hi) {
			core_log("コード領域 [%#llx, %#llx) が既存の [%#llx, %#llx) と重なる", (unsigned long long)lo,
				 (unsigned long long)hi, (unsigned long long)regions[i].lo, (unsigned long long)regions[i].hi);
			goto out;
		}
	if (nregions == MAX_REGIONS) {
		core_log("コード領域が多すぎる (%d)", MAX_REGIONS);
		goto out;
	}
	regions[nregions++] = (struct region){lo, hi, NULL, 0, 0};
	r = 0;
out:
	ReleaseSRWLockExclusive(&lock);
	return r;
}

void core_region_remove(u64 lo, u64 hi)
{
	AcquireSRWLockExclusive(&lock);
	for (size_t i = 0; i < nregions;) {
		if (lo < regions[i].hi && regions[i].lo < hi) {
			free(regions[i].sites);
			regions[i] = regions[--nregions];
		} else {
			i++;
		}
	}
	ReleaseSRWLockExclusive(&lock);
}

struct sweep_ctx {
	u8 *p;
	u64 va;
	size_t n;
	struct region *rg;
	struct core_rw_stats *st;
	int oom;
};

static void on_insn(uint64_t addr, int len, int flags, void *arg)
{
	struct sweep_ctx *s = arg;
	if (len < 0) {
		s->st->undecodable++;
		return;
	}
	if (!(flags & X86_F_SYSCALL))
		return;
	size_t off = (size_t)(addr - s->va);
	u8 *q = s->p + off + (size_t)len - 2;
	if (len != 2 || q[0] != 0x0f || q[1] != 0x05) {
		s->st->skipped++;
		core_log("書き換えない syscall: %#llx (長さ %d)", (unsigned long long)addr, len);
		return;
	}
	struct region *rg = s->rg;
	if (rg->n == rg->cap) {
		size_t cap = rg->cap ? rg->cap * 2 : 64;
		u64 *ns = realloc(rg->sites, cap * sizeof *ns);
		if (!ns) {
			s->oom = 1;
			return;
		}
		rg->sites = ns;
		rg->cap = cap;
	}
	q[0] = 0xcc; /* int3 */
	q[1] = 0x90; /* nop */
	rg->sites[rg->n++] = addr;
	s->st->syscalls++;
}

static int cmp_u64(const void *a, const void *b)
{
	u64 x = *(const u64 *)a, y = *(const u64 *)b;
	return x < y ? -1 : x > y;
}

/*
 * 線形スイープは、命令の間のデータ (jump table など) を命令と読んでずれ、その後ろの syscall を見落とすことがある
 * (Apple の dyld の ___fcntl が _fcntl の jump table の直後にあり、見落として NT の syscall が走った)。Darwin の
 * syscall の口の強い並びは、スイープと関係なく書き換える: 49 89 ca 0f 05 (mov %rcx,%r10; syscall) と
 * 49 89 ca b8 imm32 0f 05 (imm32 の上の 1 バイトが 0〜4)。ydkd-xnu の hostfs.c と同じ
 */
static int strong_syscall(const u8 *p, size_t o)
{
	if (o >= 3 && p[o - 3] == 0x49 && p[o - 2] == 0x89 && p[o - 1] == 0xca)
		return 1;
	if (o >= 8 && p[o - 8] == 0x49 && p[o - 7] == 0x89 && p[o - 6] == 0xca && p[o - 5] == 0xb8 && p[o - 1] <= 4)
		return 1;
	return 0;
}

int core_rewrite(u8 *p, size_t n, u64 va, struct core_rw_stats *st)
{
	struct core_rw_stats dummy = {0};
	if (!st)
		st = &dummy;
	AcquireSRWLockExclusive(&lock);
	struct region *rg = find_region(va);
	int r = -1;
	if (!rg || va + n > rg->hi) {
		core_log("書き換える範囲 [%#llx, +%#zx) がコード領域に入っていない", (unsigned long long)va, n);
		goto out;
	}
	struct sweep_ctx s = {p, va, n, rg, st, 0};
	x86_sweep(p, n, va, on_insn, &s);
	if (s.oom) {
		core_log("書き換えた番地の表を確保できない");
		goto out;
	}
	/* スイープが見落とした強い並び (書き換えた所は CC 90 になっているので 2 度は数えない) */
	for (size_t o = 0; o + 1 < n; o++) {
		if (p[o] != 0x0f || p[o + 1] != 0x05 || !strong_syscall(p, o))
			continue;
		on_insn(va + o, 2, X86_F_SYSCALL, &s);
		if (s.oom) {
			core_log("書き換えた番地の表を確保できない");
			goto out;
		}
		core_log("スイープが見落とした syscall を書き換えた: %#llx", (unsigned long long)(va + o));
	}
	qsort(rg->sites, rg->n, sizeof *rg->sites, cmp_u64);
	r = 0;
out:
	ReleaseSRWLockExclusive(&lock);
	return r;
}

int core_is_syscall_site(u64 va)
{
	int found = 0;
	AcquireSRWLockShared(&lock);
	struct region *rg = find_region(va);
	if (rg) {
		size_t lo = 0, hi = rg->n;
		while (lo < hi) {
			size_t mid = (lo + hi) / 2;
			if (rg->sites[mid] < va)
				lo = mid + 1;
			else
				hi = mid;
		}
		found = lo < rg->n && rg->sites[lo] == va;
	}
	ReleaseSRWLockShared(&lock);
	return found;
}

int core_in_region(u64 va)
{
	AcquireSRWLockShared(&lock);
	int r = find_region(va) != NULL;
	ReleaseSRWLockShared(&lock);
	return r;
}
