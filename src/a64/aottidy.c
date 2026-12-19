/*
 * SPDX-License-Identifier: MIT
 *
 * a64.aot の詰め直し (ydkd-xnu の側)。書くのは後ろへの追記だけなので、同じページを書き直した前の塊が溜まる。今の表が指す塊だけを新しいファイルに
 * 写し、書き終えてから名前を入れ替える。
 *
 * - ydkproc は塊の中をビューのまま指すので、使っている間は動かせない。やるのは、macOS を起こしてから最初の arm64 の ydkproc を作るまでの間に 1 回だけ
 *   (uproc.c の a64_spare_init が a64_aot_tidy_wait で待つ)。ほかに開いている者がいれば (同じファイルの、別の ydkd-xnu) 何もしない
 * - 途中で止まっても、元のファイルはそのまま。書きかけの .new は、次の時に作り直す
 * - 中身が KEEP を超えていたら、よく使うページの一覧にあるものと、後から書いたものを残す
 */
#include "aottidy.h"
#include "aot_file.h"
#include "../ydkd-xnu/elog.h"
#include <stdio.h>
#include <stdlib.h>

#ifndef KEEP
#define KEEP ((u64)1 << 30)
#endif
#define MIN_GROWN ((u64)256 << 20) /* 前の詰め直しから、これだけ (か、その時の半分の大きい方) 増えたら詰め直す */
#define WIN ((u32)32 << 20)

struct live {
	u64 hash, off, to;
	u32 size;
	u8 hot;
};
struct win {
	HANDLE f;
	u8 *buf;
	u64 at, end; /* at から読んである。end はファイルの used */
	u32 len;
};

static int rd(HANDLE f, u64 off, void *p, u32 n)
{
	OVERLAPPED o = {.Offset = (DWORD)off, .OffsetHigh = (DWORD)(off >> 32)};
	DWORD k = 0;
	return ReadFile(f, p, n, &k, &o) && k == n;
}
static int wr(HANDLE f, u64 off, const void *p, u32 n)
{
	OVERLAPPED o = {.Offset = (DWORD)off, .OffsetHigh = (DWORD)(off >> 32)};
	DWORD k = 0;
	return WriteFile(f, p, n, &k, &o) && k == n;
}
/* [off, off + n)。番地の順に呼ぶ */
static const u8 *win_get(struct win *w, u64 off, u32 n)
{
	if (n > WIN || off + n > w->end)
		return NULL;
	if (off < w->at || off + n > w->at + w->len) {
		u32 len = w->end - off < WIN ? (u32)(w->end - off) : WIN;
		w->len = 0;
		if (!rd(w->f, off, w->buf, len))
			return NULL;
		w->at = off;
		w->len = len;
	}
	return w->buf + (off - w->at);
}
/* 使える塊なら返す */
static const struct chunk *chunk_at(struct win *w, const struct live *l)
{
	const struct chunk *c = (const struct chunk *)(const void *)win_get(w, l->off, sizeof *c);
	if (!c || c->magic != CHUNK_MAGIC || c->size < sizeof *c || c->size > CHUNK_MAX || (u64)c->code_off + c->code_size > c->size)
		return NULL;
	u32 size = c->size;
	c = (const struct chunk *)(const void *)win_get(w, l->off, size);
	if (!c || c->body != CHUNK_PAGE || size < CHUNK_PAGE || hash64(&c->nblk, size - offsetof(struct chunk, nblk)) != c->check || hash64(c + 1, 4096) != l->hash)
		return NULL;
	return c;
}
static int by_off(const void *a, const void *b)
{
	u64 x = ((const struct live *)a)->off, y = ((const struct live *)b)->off;
	return x < y ? -1 : x > y;
}
static int by_hash(const void *a, const void *b)
{
	u64 x = *(const u64 *)a, y = *(const u64 *)b;
	return x < y ? -1 : x > y;
}
static double ms_since(LARGE_INTEGER t0)
{
	LARGE_INTEGER t, f;
	QueryPerformanceCounter(&t);
	QueryPerformanceFrequency(&f);
	return (double)(t.QuadPart - t0.QuadPart) * 1000 / (double)f.QuadPart;
}

/* 1: 詰め直した、0: 要らないか、今はできない、-1: 途中でだめになった (元のファイルはそのまま) */
int a64_aot_tidy(const char *path, int force, char *msg, size_t msglen)
{
	struct head h = {0};
	struct hot *hot = NULL;
	struct slot *tab = NULL;
	struct live *lv = NULL;
	struct win w = {0};
	u8 *out = NULL;
	char tmp[MAX_PATH + 8];
	int r = 0;
	LARGE_INTEGER t0;
	QueryPerformanceCounter(&t0);
	msg[0] = 0;
	/* 読み書きで開いている者がいれば開けず、開いている間は誰も開けない */
	HANDLE f = CreateFileA(path, GENERIC_READ, FILE_SHARE_DELETE, NULL, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, NULL), g = INVALID_HANDLE_VALUE;
	if (f == INVALID_HANDLE_VALUE)
		return 0;
	LARGE_INTEGER z;
	if (!rd(f, 0, &h, sizeof h) || h.magic != AOT_MAGIC || h.slots != SLOTS || !GetFileSizeEx(f, &z) || h.used > (u64)z.QuadPart || h.used < DATA_OFF)
		goto out;
	u64 was = h.used, grown = h.packed / 2 > MIN_GROWN ? h.packed / 2 : MIN_GROWN;
	if (!force && h.used < h.packed + grown)
		goto out;
	r = -1;
	if (snprintf(tmp, sizeof tmp, "%s.new", path) >= (int)sizeof tmp)
		goto out;
	const u32 hot_len = (u32)(DATA_OFF - HOT_OFF);
	hot = VirtualAlloc(NULL, hot_len, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
	tab = VirtualAlloc(NULL, SLOTS * sizeof *tab, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
	lv = VirtualAlloc(NULL, SLOTS * sizeof *lv, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
	w = (struct win){.f = f, .buf = VirtualAlloc(NULL, WIN, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE), .end = h.used};
	out = VirtualAlloc(NULL, WIN, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
	if (!hot || !tab || !lv || !w.buf || !out || !rd(f, HOT_OFF, hot, hot_len) || !rd(f, 4096, tab, SLOTS * sizeof *tab))
		goto out;
	u32 n = 0, kept = 0, bad = 0;
	for (u32 k = 0; k < SLOTS; k++)
		if (tab[k].hash && tab[k].off >= DATA_OFF && !(tab[k].off & 63))
			lv[n++] = (struct live){.hash = tab[k].hash, .off = tab[k].off};
	qsort(lv, n, sizeof *lv, by_off);
	u64 from = 0; /* 一覧に無いものは、ここより後ろに書いたものだけを残す */
	if (h.used - DATA_OFF > KEEP) {
		static u64 hh[HOT_N];
		u32 nh = hot->n < 0 ? 0 : hot->n > HOT_N ? HOT_N : (u32)hot->n;
		for (u32 k = 0; k < nh; k++)
			hh[k] = hot->list[k].hash;
		qsort(hh, nh, sizeof *hh, by_hash);
		u64 sum = 0;
		for (u32 k = 0; k < n; k++) {
			const struct chunk *c = chunk_at(&w, &lv[k]);
			lv[k].size = c ? (c->size + 63) & ~63u : 0;
			lv[k].hot = nh && bsearch(&lv[k].hash, hh, nh, sizeof *hh, by_hash) != NULL;
			sum += lv[k].hot ? lv[k].size : 0;
		}
		u32 k = n;
		for (; k > 0 && (lv[k - 1].hot || sum + lv[k - 1].size <= KEEP); k--)
			sum += lv[k - 1].hot ? 0 : lv[k - 1].size;
		from = k ? lv[k - 1].off + 1 : 0;
	}
	g = CreateFileA(tmp, GENERIC_READ | GENERIC_WRITE | DELETE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
	if (g == INVALID_HANDLE_VALUE)
		goto out;
	memset(tab, 0, SLOTS * sizeof *tab);
	u64 at = DATA_OFF;
	u32 fill = 0;
	for (u32 k = 0; k < n; k++) {
		if (lv[k].off < from && !lv[k].hot)
			continue;
		const struct chunk *c = chunk_at(&w, &lv[k]);
		if (!c) {
			bad++;
			continue;
		}
		u32 s = (u32)(lv[k].hash >> 40) & (SLOTS - 1), t = 0, sz = (c->size + 63) & ~63u;
		for (; t < 256 && tab[s].hash; t++)
			s = (s + 1) & (SLOTS - 1);
		if (t == 256)
			continue;
		if (fill + sz > WIN) {
			if (!wr(g, at, out, fill))
				goto out;
			at += fill;
			fill = 0;
		}
		tab[s] = (struct slot){lv[k].hash, at + fill};
		memcpy(out + fill, c, c->size);
		memset(out + fill + c->size, 0, sz - c->size);
		fill += sz;
		kept++;
	}
	if (fill && !wr(g, at, out, fill))
		goto out;
	at += fill;
	h.used = h.packed = at;
	LARGE_INTEGER e = {.QuadPart = (LONGLONG)((at + GROW - 1) / GROW * GROW)};
	if (!wr(g, HOT_OFF, hot, hot_len) || !wr(g, 4096, tab, SLOTS * sizeof *tab) || !SetFilePointerEx(g, e, NULL, FILE_BEGIN) || !SetEndOfFile(g) ||
	    !wr(g, 0, &h, sizeof h) || !FlushFileBuffers(g))
		goto out;
	CloseHandle(g);
	g = INVALID_HANDLE_VALUE;
	CloseHandle(f);
	f = INVALID_HANDLE_VALUE;
	if (!MoveFileExA(tmp, path, MOVEFILE_REPLACE_EXISTING)) {
		DeleteFileA(tmp);
		goto out;
	}
	r = 1;
	snprintf(msg, msglen, "a64.aot を詰め直した: %llu → %llu MB (ページ %u 枚、残さなかった %u、壊れていた %u)、%.0f ms", (unsigned long long)(was >> 20), (unsigned long long)(at >> 20), kept, n - kept - bad,
		 bad, ms_since(t0));
out:;
	DWORD err = GetLastError();
	if (g != INVALID_HANDLE_VALUE) {
		CloseHandle(g);
		DeleteFileA(tmp);
	}
	if (r < 0)
		snprintf(msg, msglen, "a64.aot を詰め直せなかった (%lu)。前のまま使う", err);
	if (f != INVALID_HANDLE_VALUE)
		CloseHandle(f);
	void *const all[] = {hot, tab, lv, w.buf, out};
	for (int k = 0; k < 5; k++)
		if (all[k])
			VirtualFree(all[k], 0, MEM_RELEASE);
	return r;
}

/* --- ydkd-xnu から: 起動と並んで裏で 1 回 --- */
static HANDLE tidy_th;
static char tidy_path[MAX_PATH];
static DWORD WINAPI tidy_main(void *arg)
{
	(void)arg;
	char msg[256];
	const char *e = getenv("YDK_A64_AOT_TIDY"); /* 0: しない、2: 増えていなくても (試験) */
	a64_aot_tidy(tidy_path, e && *e == '2', msg, sizeof msg);
	if (msg[0])
		eprintf("ydkd-xnu: %s\n", msg);
	return 0;
}
void a64_aot_tidy_start(void)
{
	const char *p = getenv("YDK_A64_AOT"), *e = getenv("YDK_A64_AOT_TIDY");
	if (!p || !*p || !strcmp(p, "0") || (e && *e == '0') || strlen(p) >= sizeof tidy_path)
		return;
	strcpy(tidy_path, p);
	tidy_th = CreateThread(NULL, 0, tidy_main, NULL, 0, NULL);
}
void a64_aot_tidy_wait(void)
{
	if (!tidy_th)
		return;
	WaitForSingleObject(tidy_th, INFINITE);
	CloseHandle(tidy_th);
	tidy_th = NULL;
}
