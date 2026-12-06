/*
 * SPDX-License-Identifier: MIT
 *
 * ydkd-xnu: 共有キャッシュのビュー (影)。internal/design/shared-cache-view.md の「影のファイル」。
 *
 * dyld の共有キャッシュのうち、書き込めず slide info も無い mapping (__TEXT と __LINKEDIT) は、スライドにもプロセスにも
 * 依らない。その中身に hostfs の書き換え (syscall、%gs、sidt のトランポリン。パッチ 0009 がゲストのページに当てるのと
 * 同じ表) を当てた写しを 1 度だけファイルに書き出し (影のファイル)、PAGE_EXECUTE_READ の区画にする。uproc.c が、その
 * 区画を各 ydkproc の共有領域の番地に 64MB の塊ごとのビューで置く (ushadow_sync)。XNU はビューを知らない。
 *
 * - 既定で使う (環境変数 YDK_DSCVIEW=0 で使わない)
 * - 置き場所: --shadowdir (無ければ環境変数 YDK_SHADOW_DIR、YDK_PATCH_CACHE (YDK_DSCVIEW=1 の時だけ)、最初の
 *   --patchdir の親の shadow の順。
 *   どれも無い (--hostdir だけの起動) なら使わない)。
 *   --patchdir、--rtpatch、--hostdir の中に置かない (hostfs が共有キャッシュと取り違える。walk と walk_patch は拡張子
 *   .ydkshadow を飛ばす)
 * - 名前は dsc-<UUID>.ydkshadow。頭の 64KB に見出し (YDKSHAD1、UUID、書き換えの表のハッシュ、mapping の表)。合わなければ
 *   作り直す。一時のファイルに書いてから名前を変える
 * - 作るのは、arch 層が初めてその UUID を shadow_open した時、別のスレッドで。できるまでは 0 を返す (影なしで動く)
 */
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "hostfs.h"
#include "perf.h"
#include "shadow.h"
#include "elog.h"

/* 既定で使うか (環境変数 YDK_DSCVIEW が無い時) */
#ifndef SHADOW_DEFAULT_ON
#define SHADOW_DEFAULT_ON 1
#endif
#define SHADOW_MAGIC "YDKSHAD1"
#define SHADOW_VERSION 1
#define SHADOW_HDR 0x10000ull
#define MAX_SHADOWS 8
#define GRAN (1ull << YDK_SHADOW_GRAN_SHIFT)

struct shadow_hdr {
	char magic[8];
	uint32_t version, nmaps;
	uint8_t uuid[16];
	uint64_t digest;
	uint64_t total;
	uint32_t complete, pad;
	struct {
		uint64_t addr, size, foff, cache_off; /* size は 4KB に切り上げた全体 */
		uint32_t file, prot;                  /* file は組の中の番号 (0 が本体) */
	} maps[YDK_SHADOW_MAXMAPS];
};

static struct shadow {
	uint8_t uuid[16];
	volatile LONG state; /* 0 まだ、1 作っている、2 使える、-1 使えない */
	HANDLE file, section;
	const uint8_t *view; /* ydkd-xnu の中の読むだけのビュー (比べるため) */
	uint64_t view_size;
	struct shadow_hdr hdr;
	struct ydk_shadow_desc desc;
	uint64_t *stats; /* arch 層の数の欄 */
	uint64_t build_ms;
	/*
	 * 版 26: スライドを当てた __DATA_CONST の影 (別のファイル dsc-<UUID>-dc.ydkshadow)。中身は slide で決まるので、
	 * 作った時のスライドを見出しに持ち、違えばこのファイルだけ作り直す。環境変数 YDK_DSCVIEW_DC=1 の時だけ
	 */
	uint64_t slide;
	int dc_on;
	HANDLE dc_file, dc_section;
	const uint8_t *dc_view;
	uint64_t dc_view_size;
	struct dc_hdr {
		char magic[8];
		uint32_t version, nmaps;
		uint8_t uuid[16];
		uint64_t slide, digest, total;
		uint32_t complete, pad;
		struct {
			uint64_t addr, size, foff, cache_off, slide_off, slide_size;
			uint32_t file, prot;
		} maps[YDK_SHADOW_MAXMAPS];
	} dc;
	uint32_t ndcheck;
	uint64_t dcheck[YDK_SHADOW_MAXCHECK];
	/* YDK_DSCWS=1: 触ったページの印 (影のファイルの中の位置の 4KB ごと。[0] 本体、[1] __DATA_CONST)。今まで と 今 */
	uint32_t *ws_cum[2], *ws_now[2];
	uint64_t ws_npg[2];
	/* YDK_DSCFILL=sim: desc の粒の番号ごとの「埋まった」「頼んだ」の印 (本体の mapping だけ。__DATA_CONST はいつも埋まった) */
	volatile LONG *sim_filled, *sim_wanted;
	HANDLE wfile; /* YDK_DSCFILL=sparse: 影のファイルに埋めた粒を書く口 */
} sh[MAX_SHADOWS];
static int nsh;
static SRWLOCK sh_lock = SRWLOCK_INIT;
static char sh_dir[MAX_PATH * 2];
static int sh_enabled;

int shadow_init(const char *dir)
{
	/* 既定で使う (SHADOW_DEFAULT_ON)。環境変数 YDK_DSCVIEW=0 で使わない、1 で使う */
	const char *e = getenv("YDK_DSCVIEW");
	if (e && *e == '0')
		return 0;
	if (!(e && *e == '1') && !SHADOW_DEFAULT_ON)
		return 0;
	if (!dir || !*dir) {
		/* --hostdir だけの起動 (--patchdir が無い) は、置き場所を言われた時だけ使う (macOS 15 のキャッシュは 4 GB を超える) */
		if (e && *e == '1')
			eprintf("ydkd-xnu: 共有キャッシュのビュー (YDK_DSCVIEW=1): 影の置き場所が決まらない (--shadowdir)。使わない\n");
		return 0;
	}
	snprintf(sh_dir, sizeof sh_dir, "%s", dir);
	for (char *p = sh_dir; *p; p++)
		if (*p == '/')
			*p = '\\';
	CreateDirectoryA(sh_dir, NULL);
	DWORD a = GetFileAttributesA(sh_dir);
	if (a == INVALID_FILE_ATTRIBUTES || !(a & FILE_ATTRIBUTE_DIRECTORY)) {
		eprintf("ydkd-xnu: 共有キャッシュのビュー: 影の置き場所を作れない: %s。使わない\n", sh_dir);
		return 0;
	}
	sh_enabled = 1;
	eprintf("ydkd-xnu: 共有キャッシュのビューを使う (影の置き場所 %s。YDK_DSCVIEW=0 で使わない)\n", sh_dir);
	return 1;
}

int shadow_enabled(void)
{
	return sh_enabled;
}

static void hex16(char *o, const uint8_t *u)
{
	for (int i = 0; i < 16; i++)
		sprintf(o + 2 * i, "%02X", u[i]);
}

static int read_file(HANDLE h, uint64_t off, void *buf, DWORD len)
{
	OVERLAPPED ov = {0};
	ov.Offset = (DWORD)off;
	ov.OffsetHigh = (DWORD)(off >> 32);
	DWORD n = 0;
	return ReadFile(h, buf, len, &n, &ov) && n == len ? 0 : -1;
}

static int write_file(HANDLE h, uint64_t off, const void *buf, DWORD len)
{
	OVERLAPPED ov = {0};
	ov.Offset = (DWORD)off;
	ov.OffsetHigh = (DWORD)(off >> 32);
	DWORD n = 0;
	return WriteFile(h, buf, len, &n, &ov) && n == len ? 0 : -1;
}

/*
 * 組のヘッダーから影にする mapping を決め、見出しを作る。0 か -1。影にするのは、書き込めない (maxProt に書き込みが無い)、
 * slide info の無い、64KB の境から始まる mapping
 */
static int plan(struct shadow *s, const uint32_t *grp, int ngrp)
{
	struct shadow_hdr *h = &s->hdr;
	memset(h, 0, sizeof *h);
	memcpy(h->magic, SHADOW_MAGIC, 8);
	h->version = SHADOW_VERSION;
	memcpy(h->uuid, s->uuid, 16);
	uint64_t dg = 0xcbf29ce484222325ull;
	uint64_t foff = SHADOW_HDR;
	for (int g = 0; g < ngrp; g++) {
		uint32_t fi = grp[g];
		dg = (dg ^ hostfs_patch_digest(fi)) * 0x100000001b3ull;
		uint8_t hd[0x200];
		if (hostfs_read(fi, 0, hd, sizeof hd) < 0 || memcmp(hd, "dyld_v1", 7))
			return -1;
		uint32_t mo, mc, so = 0, sc = 0;
		memcpy(&mo, hd + 16, 4);
		memcpy(&mc, hd + 20, 4);
		if (mo >= 0x140) {
			memcpy(&so, hd + 0x138, 4);
			memcpy(&sc, hd + 0x13c, 4);
		}
		for (uint32_t k = 0; k < mc && k < 64; k++) {
			uint64_t m[4];
			if (hostfs_read(fi, mo + (uint64_t)k * 32, m, 32) < 0)
				return -1;
			uint32_t maxp = (uint32_t)m[3], initp = (uint32_t)(m[3] >> 32);
			uint64_t slide_size = 0;
			if (so && k < sc) {
				uint64_t ms[7]; /* dyld_cache_mapping_and_slide_info: addr size fileoff slideoff slidesize flags prot */
				if (hostfs_read(fi, so + (uint64_t)k * 56, ms, 56) < 0)
					return -1;
				slide_size = ms[4];
			}
			if ((maxp & 2) || slide_size || (m[0] & (GRAN - 1)) || m[1] < GRAN)
				continue;
			if (h->nmaps == YDK_SHADOW_MAXMAPS)
				break;
			uint32_t i = h->nmaps++;
			h->maps[i].addr = m[0];
			h->maps[i].size = (m[1] + 0xfff) & ~0xfffull;
			h->maps[i].foff = foff;
			h->maps[i].cache_off = m[2];
			h->maps[i].file = (uint32_t)g;
			h->maps[i].prot = initp & 7;
			foff = (foff + h->maps[i].size + GRAN - 1) & ~(GRAN - 1);
			dg = (dg ^ m[0]) * 0x100000001b3ull;
			dg = (dg ^ m[1]) * 0x100000001b3ull;
			dg = (dg ^ m[2]) * 0x100000001b3ull;
		}
	}
	h->digest = dg;
	h->total = foff;
	return h->nmaps ? 0 : -1;
}

/* 見出しから arch 層に渡す表を作る (粒の数で YDK_SHADOW_MAXGRAN = 8GB まで) */
static void make_desc(struct shadow *s)
{
	struct ydk_shadow_desc *d = &s->desc;
	memset(d, 0, sizeof *d);
	memcpy(d->uuid, s->uuid, 16);
	uint32_t g = 0;
	for (uint32_t i = 0; i < s->hdr.nmaps; i++) {
		uint64_t sz = s->hdr.maps[i].size & ~(GRAN - 1);
		if (!sz || g + (sz >> YDK_SHADOW_GRAN_SHIFT) > YDK_SHADOW_MAXGRAN)
			continue;
		struct ydk_shadow_map *m = &d->maps[d->nmaps++];
		m->addr = s->hdr.maps[i].addr;
		m->size = sz;
		m->prot = s->hdr.maps[i].prot;
		m->gbase = g;
		g += (uint32_t)(sz >> YDK_SHADOW_GRAN_SHIFT);
	}
	/* 版 26: スライドを当てた __DATA_CONST (別のファイル) と見本 */
	for (uint32_t i = 0; s->dc_on && i < s->dc.nmaps && d->nmaps < YDK_SHADOW_MAXMAPS; i++) {
		uint64_t sz = s->dc.maps[i].size & ~(GRAN - 1);
		if (!sz || g + (sz >> YDK_SHADOW_GRAN_SHIFT) > YDK_SHADOW_MAXGRAN)
			continue;
		struct ydk_shadow_map *m = &d->maps[d->nmaps++];
		m->addr = s->dc.maps[i].addr;
		m->size = sz;
		m->prot = s->dc.maps[i].prot;
		m->gbase = g;
		m->flags = YDK_SHADOW_MAP_DC;
		g += (uint32_t)(sz >> YDK_SHADOW_GRAN_SHIFT);
	}
	if (s->dc_on) {
		d->ncheck = s->ndcheck;
		memcpy(d->check, s->dcheck, sizeof(d->check));
	}
	d->ngran = g;
}

static void path_of(const struct shadow *s, char *p, size_t n)
{
	char u[33];
	hex16(u, s->uuid);
	snprintf(p, n, "%s\\dsc-%s.ydkshadow", sh_dir, u);
}

/* 前に作った影が今の表と合うか。合えば 1 */
static int valid(const char *path, const struct shadow_hdr *want)
{
	HANDLE f = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, NULL, OPEN_EXISTING, 0, NULL);
	if (f == INVALID_HANDLE_VALUE)
		return 0;
	struct shadow_hdr h;
	LARGE_INTEGER sz;
	int ok = read_file(f, 0, &h, sizeof h) == 0 && GetFileSizeEx(f, &sz) && !memcmp(h.magic, SHADOW_MAGIC, 8) &&
		 h.version == SHADOW_VERSION && h.complete == 1 && !memcmp(h.uuid, want->uuid, 16) && h.digest == want->digest &&
		 h.nmaps == want->nmaps && h.total == want->total && (uint64_t)sz.QuadPart == want->total &&
		 !memcmp(h.maps, want->maps, sizeof h.maps);
	CloseHandle(f);
	return ok;
}

/* 書き換えを当てた写しを書く。0 か -1 */
static int build(struct shadow *s, const uint32_t *grp, const char *path)
{
	char tmp[MAX_PATH * 2 + 32];
	snprintf(tmp, sizeof tmp, "%s.%lu.tmp", path, (unsigned long)GetCurrentProcessId());
	HANDLE f = CreateFileA(tmp, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
	if (f == INVALID_HANDLE_VALUE) {
		eprintf("ydkd-xnu: 影のファイルを作れない: %s (err=%lu)\n", tmp, GetLastError());
		return -1;
	}
	const DWORD blk = 8u << 20;
	uint8_t *buf = malloc(blk);
	int r = buf ? 0 : -1;
	for (uint32_t i = 0; r == 0 && i < s->hdr.nmaps; i++) {
		const struct shadow_hdr *h = &s->hdr;
		for (uint64_t o = 0; r == 0 && o < h->maps[i].size; o += blk) {
			DWORD len = (DWORD)(h->maps[i].size - o < blk ? h->maps[i].size - o : blk);
			if (hostfs_read(grp[h->maps[i].file], h->maps[i].cache_off + o, buf, len) < 0 ||
			    write_file(f, h->maps[i].foff + o, buf, len) < 0)
				r = -1;
		}
	}
	/* 最後の mapping の後ろの詰め物 (大きさを total に) */
	LARGE_INTEGER end;
	end.QuadPart = (LONGLONG)s->hdr.total;
	if (r == 0 && (!SetFilePointerEx(f, end, NULL, FILE_BEGIN) || !SetEndOfFile(f)))
		r = -1;
	s->hdr.complete = 1;
	if (r == 0 && write_file(f, 0, &s->hdr, sizeof s->hdr) < 0)
		r = -1;
	free(buf);
	CloseHandle(f);
	if (r == 0 && !MoveFileExA(tmp, path, MOVEFILE_REPLACE_EXISTING)) {
		/* ほかの ydkd-xnu が同じものを作って開いている: そちらが合っていれば使う */
		r = valid(path, &s->hdr) ? 0 : -1;
		DeleteFileA(tmp);
	} else if (r < 0) {
		eprintf("ydkd-xnu: 影のファイルを書けない: %s (err=%lu)\n", tmp, GetLastError());
		DeleteFileA(tmp);
	}
	return r;
}

/*
 * YDK_DSCFILL=sparse (12-06、影を小さくする段 2): 影を写しから作らず、空の疎なファイル (大きさと見出しだけ) を置き、ゲストが読んだ
 * 中身 (dscfill.c、page_patch に通したもの) を触った粒だけ書く。埋まった粒の印は <影>.filled に残し (shadow_finish)、次の起動で読む。
 * 埋まっていない粒は sim の決まりどおりビューに入れない (穴の 0 をどのプロセスにも見せない)。ディスクは触った粒の分だけになる
 */
static struct shadow *get(int32_t sid);
static int sparse_mode = -1;
int shadow_sparse_on(void)
{
	if (sparse_mode < 0) {
		const char *e = getenv("YDK_DSCFILL");
		sparse_mode = e && !strcmp(e, "sparse");
	}
	return sparse_mode;
}

static int sparse_create(struct shadow *s, const char *path)
{
	char tmp[MAX_PATH * 2 + 32], fp[MAX_PATH * 2 + 16];
	snprintf(tmp, sizeof tmp, "%s.%lu.tmp", path, (unsigned long)GetCurrentProcessId());
	HANDLE f = CreateFileA(tmp, GENERIC_READ | GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
	if (f == INVALID_HANDLE_VALUE) {
		eprintf("ydkd-xnu: 疎な影のファイルを作れない: %s (err=%lu)\n", tmp, GetLastError());
		return -1;
	}
	DWORD br = 0;
	int r = DeviceIoControl(f, FSCTL_SET_SPARSE, NULL, 0, NULL, 0, &br, NULL) ? 0 : -1;
	LARGE_INTEGER end;
	end.QuadPart = (LONGLONG)s->hdr.total;
	if (r == 0 && (!SetFilePointerEx(f, end, NULL, FILE_BEGIN) || !SetEndOfFile(f)))
		r = -1;
	s->hdr.complete = 1;
	if (r == 0 && write_file(f, 0, &s->hdr, sizeof s->hdr) < 0)
		r = -1;
	CloseHandle(f);
	snprintf(fp, sizeof fp, "%s.filled", path);
	DeleteFileA(fp); /* 前の影の印は使わない */
	if (r == 0 && !MoveFileExA(tmp, path, MOVEFILE_REPLACE_EXISTING))
		r = -1;
	if (r < 0) {
		eprintf("ydkd-xnu: 疎な影のファイルを作れない: %s (err=%lu)\n", path, GetLastError());
		DeleteFileA(tmp);
	}
	return r;
}

/* 埋まった粒の印のファイルの見出し */
struct filled_hdr {
	char magic[8];
	uint64_t digest, total;
	uint32_t ngran, pad;
};
#define FILLED_MAGIC "YDKFILL1"

/* 書く口を開き、前の起動の印を読む。印のファイルが無く、影が疎でない (写しから作った丸ごとの影) なら全部埋まっている */
static void sparse_open(struct shadow *s, const char *path)
{
	s->wfile = CreateFileA(path, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING,
			       FILE_ATTRIBUTE_NORMAL, NULL);
	if (s->wfile == INVALID_HANDLE_VALUE) {
		eprintf("ydkd-xnu: 疎な影に書く口を開けない (埋めた粒は書かない): %s (err=%lu)\n", path, GetLastError());
		s->wfile = NULL;
	}
	uint32_t ng = s->desc.ngran, nw = (ng + 31) / 32;
	char fp[MAX_PATH * 2 + 16];
	snprintf(fp, sizeof fp, "%s.filled", path);
	HANDLE h = CreateFileA(fp, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
	struct filled_hdr fh;
	uint32_t n = 0;
	if (h != INVALID_HANDLE_VALUE) {
		if (read_file(h, 0, &fh, sizeof fh) == 0 && !memcmp(fh.magic, FILLED_MAGIC, 8) && fh.digest == s->hdr.digest &&
		    fh.total == s->hdr.total && fh.ngran == ng) {
			uint32_t *w = malloc((size_t)nw * 4);
			if (w && read_file(h, sizeof fh, w, nw * 4) == 0)
				for (uint32_t i = 0; i < nw; i++) {
					s->sim_filled[i] = (LONG)w[i];
					n += (uint32_t)__builtin_popcount(w[i]);
				}
			free(w);
		}
		CloseHandle(h);
		eprintf("ydkd-xnu: 疎な影: 前の起動で埋めた粒 %u (%.1f MB) / %u\n", n, (double)n * 64.0 / 1024.0, ng);
		return;
	}
	DWORD a = GetFileAttributesA(path);
	if (a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_SPARSE_FILE)) {
		for (uint32_t i = 0; i < nw; i++)
			s->sim_filled[i] = (LONG)(i + 1 < nw || !(ng & 31) ? 0xffffffffu : (1u << (ng & 31)) - 1);
		eprintf("ydkd-xnu: 疎な影: 写しから作った丸ごとの影なので、全部埋まっているとして使う (%u 粒)\n", ng);
	}
}

/* 埋めた粒の中身を影のファイルに書く (dscfill.c。sparse の時) */
int shadow_fill_write(int32_t sid, uint64_t foff, const void *p, uint64_t len)
{
	struct shadow *s = get(sid);
	if (!s || !s->wfile || foff + len > s->hdr.total)
		return -1;
	return write_file(s->wfile, foff, p, (DWORD)len);
}

/* 埋めた粒の印を残す (ydkd-xnu が終わる前。影の中身を書き出してから印を書く) */
void shadow_finish(void)
{
	if (!shadow_sparse_on())
		return;
	for (int i = 0; i < nsh; i++) {
		struct shadow *s = &sh[i];
		if (s->state != 2 || !s->wfile || !s->sim_filled)
			continue;
		FlushFileBuffers(s->wfile);
		char path[MAX_PATH * 2 + 64], fp[MAX_PATH * 2 + 80], tmp[MAX_PATH * 2 + 96];
		path_of(s, path, sizeof path);
		snprintf(fp, sizeof fp, "%s.filled", path);
		snprintf(tmp, sizeof tmp, "%s.tmp", fp);
		uint32_t ng = s->desc.ngran, nw = (ng + 31) / 32, n = 0;
		struct filled_hdr fh = {.digest = s->hdr.digest, .total = s->hdr.total, .ngran = ng};
		memcpy(fh.magic, FILLED_MAGIC, 8);
		HANDLE h = CreateFileA(tmp, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
		int ok = h != INVALID_HANDLE_VALUE && write_file(h, 0, &fh, sizeof fh) == 0;
		for (uint32_t k = 0; ok && k < nw; k++) {
			uint32_t w = (uint32_t)s->sim_filled[k];
			n += (uint32_t)__builtin_popcount(w);
			ok = write_file(h, sizeof fh + (uint64_t)k * 4, &w, 4) == 0;
		}
		if (h != INVALID_HANDLE_VALUE)
			CloseHandle(h);
		if (!ok || !MoveFileExA(tmp, fp, MOVEFILE_REPLACE_EXISTING)) {
			DeleteFileA(tmp);
			eprintf("ydkd-xnu: 疎な影の印を書けない: %s\n", fp);
			continue;
		}
		eprintf("ydkd-xnu: 疎な影: 埋まった粒 %u (%.1f MB) / %u を残した\n", n, (double)n * 64.0 / 1024.0, ng);
	}
}
static int open_view(struct shadow *s, const char *path)
{
	s->file = CreateFileA(path, GENERIC_READ | GENERIC_EXECUTE, FILE_SHARE_READ | FILE_SHARE_DELETE | (shadow_sparse_on() ? FILE_SHARE_WRITE : 0), NULL,
			      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
	if (s->file == INVALID_HANDLE_VALUE)
		return -1;
	s->section = CreateFileMappingA(s->file, NULL, PAGE_EXECUTE_READ, 0, 0, NULL);
	s->view = s->section ? MapViewOfFile(s->section, FILE_MAP_READ, 0, 0, 0) : NULL;
	if (!s->view) {
		eprintf("ydkd-xnu: 影のファイルを区画にできない: %s (err=%lu)\n", path, GetLastError());
		return -1;
	}
	s->view_size = s->hdr.total;
	return 0;
}

/*
 * 前に作りかけで終わった一時のファイル (<名前>.<pid>.tmp) を消す。ydkd-xnu が作り終える前に終わると残る (macOS 15 の
 * キャッシュでは 4 GB を超える)。その pid のプロセスが生きていれば (別の ydkd-xnu が作っている途中) 残す
 */
static void clean_stale(const char *path)
{
	char pat[MAX_PATH * 2 + 16];
	snprintf(pat, sizeof pat, "%s.*.tmp", path);
	const char *dir_end = strrchr(path, '\\');
	size_t dl = dir_end ? (size_t)(dir_end - path + 1) : 0;
	WIN32_FIND_DATAA fd;
	HANDLE fh = FindFirstFileA(pat, &fd);
	if (fh == INVALID_HANDLE_VALUE)
		return;
	do {
		const char *dot = strstr(fd.cFileName, ".ydkshadow.");
		unsigned long pid = dot ? strtoul(dot + 11, NULL, 10) : 0;
		HANDLE ph = pid ? OpenProcess(SYNCHRONIZE, FALSE, (DWORD)pid) : NULL;
		int alive = ph && WaitForSingleObject(ph, 0) == WAIT_TIMEOUT;
		if (ph)
			CloseHandle(ph);
		if (alive || pid == GetCurrentProcessId())
			continue;
		char full[MAX_PATH * 3];
		snprintf(full, sizeof full, "%.*s%s", (int)dl, path, fd.cFileName);
		if (DeleteFileA(full))
			eprintf("ydkd-xnu: 作りかけの影のファイルを消した: %s\n", full);
	} while (FindNextFileA(fh, &fd));
	FindClose(fh);
}

/* ---- 版 26: スライドを当てた __DATA_CONST ---- */
#define SHDC_MAGIC "YDKSHDC1"
#define SHDC_VERSION 1
#define SLIDE_PAGE_ATTR_EXTRA 0x8000
#define SLIDE_PAGE_ATTR_NO_REBASE 0x4000
#define SLIDE_PAGE_ATTR_END 0x8000

struct slide_info_v2 {
	uint32_t version, page_size, page_starts_offset, page_starts_count, page_extras_offset, page_extras_count;
	uint64_t delta_mask, value_add;
};

static int dc_wanted(void)
{
	const char *e = getenv("YDK_DSCVIEW_DC");
	return e && *e == '1';
}

/* 1 ページの鎖をたどってスライドを当てる (slide info v2。カーネルの vm_shared_region_slide_page と同じ手順) */
static void dc_chain(uint8_t *page, uint32_t off, const struct slide_info_v2 *si, uint64_t slide)
{
	const uint64_t dmask = si->delta_mask, vmask = ~dmask;
	unsigned shift = (unsigned)__builtin_ctzll(dmask) - 2;
	for (;;) {
		if (off + 8 > si->page_size)
			return;
		uint64_t raw;
		memcpy(&raw, page + off, 8);
		uint32_t delta = (uint32_t)((raw & dmask) >> shift);
		uint64_t v = raw & vmask;
		if (v != 0)
			v += si->value_add + slide;
		memcpy(page + off, &v, 8);
		if (delta == 0)
			return;
		off += delta;
	}
}

/* buf (mapping の中身、size バイト) に slide info (blob) を当てる。0 か -1 */
static int dc_apply(uint8_t *buf, uint64_t size, const uint8_t *blob, uint64_t blob_size, uint64_t slide)
{
	struct slide_info_v2 si;
	if (blob_size < sizeof si)
		return -1;
	memcpy(&si, blob, sizeof si);
	if (si.version != 2 || si.page_size != 4096 || si.delta_mask == 0 ||
	    si.page_starts_offset + (uint64_t)si.page_starts_count * 2 > blob_size ||
	    si.page_extras_offset + (uint64_t)si.page_extras_count * 2 > blob_size)
		return -1;
	const uint16_t *starts = (const uint16_t *)(blob + si.page_starts_offset);
	const uint16_t *extras = (const uint16_t *)(blob + si.page_extras_offset);
	for (uint32_t i = 0; i < si.page_starts_count && (uint64_t)(i + 1) * 4096 <= size; i++) {
		uint16_t ps = starts[i];
		uint8_t *page = buf + (uint64_t)i * 4096;
		if (ps == SLIDE_PAGE_ATTR_NO_REBASE)
			continue;
		if (ps & SLIDE_PAGE_ATTR_EXTRA) {
			for (uint32_t j = ps & 0x3fff; j < si.page_extras_count; j++) {
				uint16_t e = extras[j];
				dc_chain(page, (uint32_t)(e & 0x3fff) * 4, &si, slide);
				if (e & SLIDE_PAGE_ATTR_END)
					break;
			}
		} else {
			dc_chain(page, (uint32_t)ps * 4, &si, slide);
		}
	}
	return 0;
}

/* 見本を足す (EXTRA、NO_REBASE、ふつうのページを mapping ごとに 1 つずつ) */
static void dc_pick_checks(struct shadow *s, uint64_t addr, uint64_t size, const uint8_t *blob, uint64_t blob_size)
{
	struct slide_info_v2 si;
	if (blob_size < sizeof si)
		return;
	memcpy(&si, blob, sizeof si);
	if (si.page_starts_offset + (uint64_t)si.page_starts_count * 2 > blob_size)
		return;
	const uint16_t *starts = (const uint16_t *)(blob + si.page_starts_offset);
	int got[3] = {0, 0, 0};
	for (uint32_t i = 0; i < si.page_starts_count && (uint64_t)(i + 1) * 4096 <= size; i++) {
		uint16_t ps = starts[i];
		int k = ps == SLIDE_PAGE_ATTR_NO_REBASE ? 1 : (ps & SLIDE_PAGE_ATTR_EXTRA) ? 0 : 2;
		/* 64KB の粒の最後の 4KB に足りない所 (影にしない) は避ける */
		if (got[k] || (uint64_t)(i + 1) * 4096 > (size & ~(GRAN - 1)) || s->ndcheck >= YDK_SHADOW_MAXCHECK)
			continue;
		got[k] = 1;
		s->dcheck[s->ndcheck++] = addr + (uint64_t)i * 4096;
	}
}

/* 組のヘッダーから __DATA_CONST (CONST_DATA の印、slide info v2、初めは読むだけ、64KB の境) を選ぶ。0 か -1 */
static int dc_plan(struct shadow *s, const uint32_t *grp, int ngrp)
{
	struct dc_hdr *h = &s->dc;
	memset(h, 0, sizeof *h);
	memcpy(h->magic, SHDC_MAGIC, 8);
	h->version = SHDC_VERSION;
	memcpy(h->uuid, s->uuid, 16);
	h->slide = s->slide;
	s->ndcheck = 0;
	uint64_t dg = 0xcbf29ce484222325ull ^ s->slide;
	uint64_t foff = SHADOW_HDR;
	for (int g = 0; g < ngrp; g++) {
		uint32_t fi = grp[g];
		uint8_t hd[0x200];
		if (hostfs_read(fi, 0, hd, sizeof hd) < 0 || memcmp(hd, "dyld_v1", 7))
			return -1;
		uint32_t mo, so = 0, sc = 0;
		memcpy(&mo, hd + 16, 4);
		if (mo < 0x140)
			continue;
		memcpy(&so, hd + 0x138, 4);
		memcpy(&sc, hd + 0x13c, 4);
		for (uint32_t k = 0; k < sc && k < 64; k++) {
			uint64_t ms[7]; /* addr size fileoff slideoff slidesize flags (maxprot | initprot << 32) */
			if (hostfs_read(fi, so + (uint64_t)k * 56, ms, 56) < 0)
				return -1;
			uint32_t initp = (uint32_t)(ms[6] >> 32);
			if (!(ms[5] & 4) || !ms[4] || (initp & 2) || (ms[0] & (GRAN - 1)) || ms[1] < GRAN)
				continue;
			if (h->nmaps == YDK_SHADOW_MAXMAPS)
				break;
			uint32_t ver = 0;
			if (hostfs_read(fi, ms[3], &ver, 4) < 0 || ver != 2)
				continue;
			uint32_t i = h->nmaps++;
			h->maps[i].addr = ms[0];
			h->maps[i].size = (ms[1] + 0xfff) & ~0xfffull;
			h->maps[i].foff = foff;
			h->maps[i].cache_off = ms[2];
			h->maps[i].slide_off = ms[3];
			h->maps[i].slide_size = ms[4];
			h->maps[i].file = (uint32_t)g;
			h->maps[i].prot = initp & 7;
			foff = (foff + h->maps[i].size + GRAN - 1) & ~(GRAN - 1);
			for (int q = 0; q < 5; q++)
				dg = (dg ^ ms[q]) * 0x100000001b3ull;
			uint8_t *blob = malloc(ms[4]);
			if (blob && hostfs_read(fi, ms[3], blob, (DWORD)ms[4]) == 0)
				dc_pick_checks(s, ms[0], h->maps[i].size, blob, ms[4]);
			free(blob);
		}
	}
	h->digest = dg;
	h->total = foff;
	return h->nmaps ? 0 : -1;
}

static int dc_valid(const char *path, const struct dc_hdr *want)
{
	HANDLE f = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, NULL, OPEN_EXISTING, 0, NULL);
	if (f == INVALID_HANDLE_VALUE)
		return 0;
	struct dc_hdr h;
	LARGE_INTEGER sz;
	int ok = read_file(f, 0, &h, sizeof h) == 0 && GetFileSizeEx(f, &sz) && !memcmp(h.magic, SHDC_MAGIC, 8) &&
		 h.version == SHDC_VERSION && h.complete == 1 && !memcmp(h.uuid, want->uuid, 16) && h.slide == want->slide &&
		 h.digest == want->digest && h.nmaps == want->nmaps && h.total == want->total &&
		 (uint64_t)sz.QuadPart == want->total && !memcmp(h.maps, want->maps, sizeof h.maps);
	CloseHandle(f);
	return ok;
}

/* スライドを当てた写しを書く。0 か -1 */
static int dc_build(struct shadow *s, const uint32_t *grp, const char *path)
{
	char tmp[MAX_PATH * 2 + 32];
	snprintf(tmp, sizeof tmp, "%s.%lu.tmp", path, (unsigned long)GetCurrentProcessId());
	HANDLE f = CreateFileA(tmp, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
	if (f == INVALID_HANDLE_VALUE)
		return -1;
	int r = 0;
	for (uint32_t i = 0; r == 0 && i < s->dc.nmaps; i++) {
		uint64_t sz = s->dc.maps[i].size, bs = s->dc.maps[i].slide_size;
		uint8_t *buf = malloc(sz), *blob = malloc(bs);
		if (!buf || !blob || sz > 0xffffffffull || hostfs_read(grp[s->dc.maps[i].file], s->dc.maps[i].cache_off, buf, (DWORD)sz) < 0 ||
		    hostfs_read(grp[s->dc.maps[i].file], s->dc.maps[i].slide_off, blob, (DWORD)bs) < 0 ||
		    dc_apply(buf, sz, blob, bs, s->dc.slide) < 0 || write_file(f, s->dc.maps[i].foff, buf, (DWORD)sz) < 0)
			r = -1;
		free(buf);
		free(blob);
	}
	LARGE_INTEGER end;
	end.QuadPart = (LONGLONG)s->dc.total;
	if (r == 0 && (!SetFilePointerEx(f, end, NULL, FILE_BEGIN) || !SetEndOfFile(f)))
		r = -1;
	s->dc.complete = 1;
	if (r == 0 && write_file(f, 0, &s->dc, sizeof s->dc) < 0)
		r = -1;
	CloseHandle(f);
	if (r == 0 && !MoveFileExA(tmp, path, MOVEFILE_REPLACE_EXISTING)) {
		r = dc_valid(path, &s->dc) ? 0 : -1;
		DeleteFileA(tmp);
	} else if (r < 0) {
		DeleteFileA(tmp);
	}
	return r;
}

/* __DATA_CONST の影を用意する (使えれば dc_on を立てる)。失敗しても本体の影は使える */
static void dc_prepare(struct shadow *s, const uint32_t *grp, int ngrp)
{
	if (!dc_wanted())
		return;
	char path[MAX_PATH * 2 + 64], u[33];
	hex16(u, s->uuid);
	snprintf(path, sizeof path, "%s\\dsc-%s-dc.ydkshadow", sh_dir, u);
	ULONGLONG t0 = GetTickCount64();
	if (dc_plan(s, grp, ngrp) < 0) {
		eprintf("ydkd-xnu: __DATA_CONST の影: 使える mapping が無い (slide info v2 でない?)\n");
		return;
	}
	s->dc.complete = 1;
	int reused = dc_valid(path, &s->dc);
	s->dc.complete = 0;
	if (!reused) {
		clean_stale(path);
		if (dc_build(s, grp, path) < 0) {
			eprintf("ydkd-xnu: __DATA_CONST の影を作れない: %s\n", path);
			return;
		}
	}
	s->dc_file = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL,
				 NULL);
	if (s->dc_file == INVALID_HANDLE_VALUE)
		return;
	s->dc_section = CreateFileMappingA(s->dc_file, NULL, PAGE_READONLY, 0, 0, NULL);
	s->dc_view = s->dc_section ? MapViewOfFile(s->dc_section, FILE_MAP_READ, 0, 0, 0) : NULL;
	if (!s->dc_view)
		return;
	s->dc_view_size = s->dc.total;
	s->dc_on = 1;
	eprintf("ydkd-xnu: __DATA_CONST の影を使う: %s (%s、%llu ms、mapping %u 個、スライド %#llx、見本 %u)\n", path,
		reused ? "前に作ったもの" : "作った", (unsigned long long)(GetTickCount64() - t0), s->dc.nmaps,
		(unsigned long long)s->dc.slide, s->ndcheck);
}

static DWORD WINAPI build_thread(void *arg)
{
	struct shadow *s = arg;
	uint32_t grp[64];
	int n = hostfs_dsc_group(s->uuid, grp, 64);
	char path[MAX_PATH * 2 + 64];
	path_of(s, path, sizeof path);
	ULONGLONG t0 = GetTickCount64();
	int r = n > 0 ? plan(s, grp, n) : -1;
	int reused = 0;
	if (r == 0) {
		s->hdr.complete = 1;
		reused = valid(path, &s->hdr);
		s->hdr.complete = 0;
		if (!reused) {
			clean_stale(path);
			eprintf("ydkd-xnu: 共有キャッシュの影を作る: %s (mapping %u 個、%.1f MB%s)\n", path, s->hdr.nmaps,
				(double)s->hdr.total / 1048576.0, shadow_sparse_on() ? "、疎なファイル。中身はゲストが埋める" : "");
			r = shadow_sparse_on() ? sparse_create(s, path) : build(s, grp, path);
		}
	}
	if (r == 0)
		r = open_view(s, path);
	if (r == 0)
		dc_prepare(s, grp, n);
	if (r == 0)
		hostfs_dsc_manifest_save(s->uuid); /* 写しを消しても組と影の見出しを作れるように (hostfs.c の dsc_manifest_load_all) */
	if (r == 0)
		make_desc(s);
	if (r == 0 && shadow_sim_on()) {
		size_t w = (s->desc.ngran + 31) / 32 + 1;
		s->sim_filled = calloc(w, sizeof(LONG));
		s->sim_wanted = calloc(w, sizeof(LONG));
		if (shadow_sparse_on() && s->sim_filled)
			sparse_open(s, path); /* 書く口と、前の起動で埋めた粒の印 */
	}
	if (r == 0 && shadow_ws_on()) {
		/* 状態を 2 にする (下の InterlockedExchange) 前に置く。読む側は get で 2 を見てから使う */
		s->ws_npg[0] = s->hdr.total >> 12;
		s->ws_npg[1] = s->dc_on ? s->dc.total >> 12 : 0;
		for (int k = 0; k < 2; k++) {
			size_t w = (size_t)((s->ws_npg[k] + 31) >> 5) + 1;
			s->ws_cum[k] = calloc(w, 4);
			s->ws_now[k] = calloc(w, 4);
		}
	}
	s->build_ms = GetTickCount64() - t0;
	if (r == 0)
		eprintf("ydkd-xnu: 共有キャッシュの影を使う: %s (%s、%llu ms、mapping %u 個、粒 %u)\n", path,
			reused ? "前に作ったもの" : "作った", (unsigned long long)s->build_ms, s->desc.nmaps, s->desc.ngran);
	else
		eprintf("ydkd-xnu: 共有キャッシュの影を使えない (UUID の組 %d)\n", n);
	InterlockedExchange(&s->state, r == 0 ? 2 : -1);
	return 0;
}

int32_t shadow_open(const uint8_t *uuid, uint64_t slide, struct ydk_shadow_desc *desc, uint64_t *stats)
{
	if (!sh_enabled)
		return -1;
	AcquireSRWLockExclusive(&sh_lock);
	int i;
	for (i = 0; i < nsh; i++)
		if (!memcmp(sh[i].uuid, uuid, 16))
			break;
	/*
	 * 版 26: __DATA_CONST の中身はスライドで決まる。同じ起動の中で別のスライドの共有領域が来たら (前の共有領域が
	 * 捨てられた後など)、使っている影のファイルを書き換えられないので、その共有領域には影を使わない
	 */
	if (i < nsh && sh[i].dc_on && sh[i].slide != slide) {
		static volatile LONG logged;
		if (!InterlockedExchange(&logged, 1))
			eprintf("ydkd-xnu: 共有キャッシュの影: スライドが違う共有領域 (%#llx。影は %#llx) には使わない\n",
				(unsigned long long)slide, (unsigned long long)sh[i].slide);
		ReleaseSRWLockExclusive(&sh_lock);
		return -1;
	}
	if (i == nsh) {
		uint32_t grp[64];
		if (nsh == MAX_SHADOWS || hostfs_dsc_group(uuid, grp, 64) <= 0) {
			ReleaseSRWLockExclusive(&sh_lock);
			return -1; /* 表のそろった共有キャッシュでない (取り込み中のものは後でまた) */
		}
		memcpy(sh[i].uuid, uuid, 16);
		sh[i].slide = slide;
		sh[i].state = 1;
		nsh++;
		HANDLE th = CreateThread(NULL, 0, build_thread, &sh[i], 0, NULL);
		if (th)
			CloseHandle(th);
		else
			sh[i].state = -1;
	}
	struct shadow *s = &sh[i];
	int32_t r = s->state == 2 ? i + 1 : s->state == 1 ? 0 : -1;
	if (r > 0) {
		*desc = s->desc;
		if (stats)
			s->stats = stats;
	}
	ReleaseSRWLockExclusive(&sh_lock);
	return r;
}

static struct shadow *get(int32_t sid)
{
	if (sid <= 0 || sid > nsh || sh[sid - 1].state != 2)
		return NULL;
	return &sh[sid - 1];
}

/*
 * スライド前の番地 addr の、影のファイルの中の位置。影の外なら UINT64_MAX。prot に保護、sec にその区画、view に
 * ydkd-xnu の中のビュー (版 26: __DATA_CONST は別のファイル)
 */
static uint64_t locate(struct shadow *s, uint64_t addr, uint32_t *prot, HANDLE *sec, const uint8_t **view, uint64_t *vsize)
{
	for (uint32_t i = 0; i < s->hdr.nmaps; i++) {
		if (addr >= s->hdr.maps[i].addr && addr < s->hdr.maps[i].addr + s->hdr.maps[i].size) {
			if (prot)
				*prot = s->hdr.maps[i].prot;
			if (sec)
				*sec = s->section;
			if (view)
				*view = s->view, *vsize = s->view_size;
			return s->hdr.maps[i].foff + (addr - s->hdr.maps[i].addr);
		}
	}
	for (uint32_t i = 0; s->dc_on && i < s->dc.nmaps; i++) {
		if (addr >= s->dc.maps[i].addr && addr < s->dc.maps[i].addr + s->dc.maps[i].size) {
			if (prot)
				*prot = s->dc.maps[i].prot;
			if (sec)
				*sec = s->dc_section;
			if (view)
				*view = s->dc_view, *vsize = s->dc_view_size;
			return s->dc.maps[i].foff + (addr - s->dc.maps[i].addr);
		}
	}
	return UINT64_MAX;
}

uint64_t shadow_foff(int32_t sid, uint64_t addr, uint32_t *prot)
{
	struct shadow *s = get(sid);
	return s ? locate(s, addr, prot, NULL, NULL, NULL) : UINT64_MAX;
}

uint64_t shadow_locate(int32_t sid, uint64_t addr, uint32_t *prot, HANDLE *sec)
{
	struct shadow *s = get(sid);
	return s ? locate(s, addr, prot, sec, NULL, NULL) : UINT64_MAX;
}

HANDLE shadow_section(int32_t sid)
{
	struct shadow *s = get(sid);
	return s ? s->section : NULL;
}

const struct ydk_shadow_desc *shadow_desc(int32_t sid)
{
	struct shadow *s = get(sid);
	return s ? &s->desc : NULL;
}

/* ---- dscfill.c (共有キャッシュの中身をゲストに読ませる) のため ---- */

int32_t shadow_sid_of(const uint8_t uuid[16])
{
	AcquireSRWLockShared(&sh_lock);
	int32_t r = 0;
	for (int i = 0; i < nsh; i++)
		if (!memcmp(sh[i].uuid, uuid, 16) && sh[i].state == 2)
			r = i + 1;
	ReleaseSRWLockShared(&sh_lock);
	return r;
}

int shadow_main_map(int32_t sid, uint32_t i, uint64_t *foff, uint64_t *size)
{
	struct shadow *s = get(sid);
	if (!s || i >= s->hdr.nmaps)
		return -1;
	*foff = s->hdr.maps[i].foff;
	*size = s->hdr.maps[i].size;
	return 0;
}

int shadow_src(int32_t sid, uint64_t foff, uint32_t *g, uint64_t *cache_off, uint64_t *left)
{
	struct shadow *s = get(sid);
	for (uint32_t i = 0; s && i < s->hdr.nmaps; i++) {
		const struct shadow_hdr *h = &s->hdr;
		if (foff >= h->maps[i].foff && foff < h->maps[i].foff + h->maps[i].size) {
			*g = h->maps[i].file;
			*cache_off = h->maps[i].cache_off + (foff - h->maps[i].foff);
			*left = h->maps[i].foff + h->maps[i].size - foff;
			return 0;
		}
	}
	return -1;
}

int shadow_cmp(int32_t sid, uint64_t foff, const void *p, uint64_t len, uint32_t *at)
{
	struct shadow *s = get(sid);
	if (!s || !s->view || foff + len > s->view_size)
		return -1;
	const uint8_t *a = s->view + foff, *b = p;
	for (uint64_t k = 0; k < len; k++)
		if (a[k] != b[k]) {
			if (at)
				*at = (uint32_t)k;
			return 0;
		}
	return 1;
}

/* ---- YDK_DSCFILL=sim: メモリの影の決まりごとを、今のファイルの影の上で試す (dscfill.c、uproc.c) ---- */
static int sim_mode = -1;
static volatile LONG64 sim_same_unfilled; /* 埋まっていない粒に shadow_same が来た (本物の区画なら読めない) */

int shadow_sim_on(void)
{
	if (sim_mode < 0) {
		const char *e = getenv("YDK_DSCFILL");
		sim_mode = e && (!strcmp(e, "sim") || !strcmp(e, "sparse"));
	}
	return sim_mode;
}

/* desc の粒 g の mapping の番号 (desc の)。無ければ -1 */
static int gran_map(const struct shadow *s, uint32_t g)
{
	for (uint32_t i = 0; i < s->desc.nmaps; i++) {
		const struct ydk_shadow_map *m = &s->desc.maps[i];
		if (g >= m->gbase && g < m->gbase + (uint32_t)(m->size >> YDK_SHADOW_GRAN_SHIFT))
			return (int)i;
	}
	return -1;
}

int shadow_filled(int32_t sid, uint32_t g)
{
	struct shadow *s = get(sid);
	if (!s || !s->sim_filled)
		return 1;
	int i = gran_map(s, g);
	if (i < 0 || (s->desc.maps[i].flags & YDK_SHADOW_MAP_DC))
		return 1;
	return (s->sim_filled[g >> 5] >> (g & 31)) & 1;
}

int shadow_want(int32_t sid, uint32_t g)
{
	struct shadow *s = get(sid);
	if (!s || !s->sim_wanted || shadow_filled(sid, g))
		return 0;
	LONG bit = (LONG)(1u << (g & 31));
	return !(InterlockedOr(&s->sim_wanted[g >> 5], bit) & bit);
}

int shadow_claimed(int32_t sid, uint32_t g)
{
	struct shadow *s = get(sid);
	if (shadow_filled(sid, g))
		return 1;
	return s && s->sim_wanted && ((s->sim_wanted[g >> 5] >> (g & 31)) & 1);
}

void shadow_set_filled(int32_t sid, uint32_t g)
{
	struct shadow *s = get(sid);
	if (s && s->sim_filled)
		InterlockedOr(&s->sim_filled[g >> 5], (LONG)(1u << (g & 31)));
}

int shadow_gran_unit(int32_t sid, uint32_t g, uint32_t unit_grans, uint32_t *u0, uint32_t *un, uint64_t *foff)
{
	struct shadow *s = get(sid);
	int i = s ? gran_map(s, g) : -1;
	if (i < 0 || (s->desc.maps[i].flags & YDK_SHADOW_MAP_DC))
		return -1;
	const struct ydk_shadow_map *m = &s->desc.maps[i];
	uint32_t ng = (uint32_t)(m->size >> YDK_SHADOW_GRAN_SHIFT), k = g - m->gbase;
	*u0 = m->gbase + k / unit_grans * unit_grans;
	*un = m->gbase + ng - *u0 < unit_grans ? m->gbase + ng - *u0 : unit_grans;
	/* 本体の影の中の位置 (desc の mapping は見出しの mapping と同じ番地) */
	for (uint32_t j = 0; foff && j < s->hdr.nmaps; j++)
		if (s->hdr.maps[j].addr == m->addr) {
			*foff = s->hdr.maps[j].foff + ((uint64_t)k << YDK_SHADOW_GRAN_SHIFT);
			return 0;
		}
	return foff ? -1 : 0;
}

uint64_t shadow_sim_same_unfilled(void)
{
	return (uint64_t)sim_same_unfilled;
}

uint64_t shadow_arch_stat(int32_t sid, int k)
{
	struct shadow *s = get(sid);
	return s && s->stats && k >= 0 && k < YDK_SHADOW_NSTATS ? s->stats[k] : 0;
}

static volatile LONG64 perf_same_n, perf_same_diff;

int32_t shadow_same(int32_t sid, uint64_t addr, uint64_t page)
{
	struct shadow *s = get(sid);
	const uint8_t *view = NULL;
	uint64_t vsize = 0;
	uint64_t o = s ? locate(s, addr & ~0xfffull, NULL, NULL, &view, &vsize) : UINT64_MAX;
	if (o == UINT64_MAX || !view || o + 4096 > vsize)
		return 0;
	if (s->sim_filled) {
		/* 埋まっていない粒 (本物の区画なら未コミットで読めない) に来た回数。答えは今のファイルのまま */
		uint64_t a = addr & ~0xfffull;
		for (uint32_t i = 0; i < s->desc.nmaps; i++) {
			const struct ydk_shadow_map *m = &s->desc.maps[i];
			if (a >= m->addr && a < m->addr + m->size && !(m->flags & YDK_SHADOW_MAP_DC)) {
				uint32_t g = m->gbase + (uint32_t)((a - m->addr) >> YDK_SHADOW_GRAN_SHIFT);
				if (!((s->sim_filled[g >> 5] >> (g & 31)) & 1))
					InterlockedIncrement64(&sim_same_unfilled);
				break;
			}
		}
	}
	int same = !memcmp(view + o, (const void *)(uintptr_t)page, 4096);
	if (ydk_perf) {
		InterlockedIncrement64(&perf_same_n);
		if (!same)
			InterlockedIncrement64(&perf_same_diff);
	}
	if (!same) {
		static volatile LONG logged;
		if (InterlockedIncrement(&logged) <= 16) {
			const uint8_t *a = view + o, *b = (const uint8_t *)(uintptr_t)page;
			int k = 0;
			while (k < 4096 && a[k] == b[k])
				k++;
			eprintf("ydkd-xnu: 共有キャッシュの影とゲストのページが違う: 番地 %#llx (スライド前) +%#x: 影 %02x、ゲスト %02x\n",
				(unsigned long long)(addr & ~0xfffull), k, k < 4096 ? a[k] : 0, k < 4096 ? b[k] : 0);
		}
	}
	return same;
}

static const char *const stat_names[YDK_SHADOW_NSTATS] = {
	"置いた pmap", "置く時に任せたページ", "置く時に穴にした粒", "比べて同じ", "比べて違う (穴)", "remove の口 (掛かった)",
	"protect の口 (掛かった)", "protect の口 (穴にした)", "穴にした粒 (口)", "影をやめた pmap", "fork の子に置いた",
	"地図を壊す時に省いた口", "UUID が違う / まだ", "スライドが 64KB でない", "触って置いた単位", "単位を置けなかった", "よく触る単位を先に置いた",
	"ホストが穴を足して写し直した単位", "その写し直しの時間 (ns)", ""};

void shadow_perf_dump(void)
{
	for (int i = 0; i < nsh; i++) {
		struct shadow *s = &sh[i];
		char u[33];
		hex16(u, s->uuid);
		eprintf("ydkd-xnu: perf: 共有キャッシュの影 %s: 状態 %ld、作る / 開く %llu ms\n", u, (long)s->state,
			(unsigned long long)s->build_ms);
		if (s->stats)
			for (int k = 0; k < YDK_SHADOW_NSTATS; k++)
				if (stat_names[k][0])
					eprintf("ydkd-xnu: perf:   arch 層 %s: %llu\n", stat_names[k], (unsigned long long)s->stats[k]);
	}
	eprintf("ydkd-xnu: perf: 影とゲストのページの比べ %lld 回 (違う %lld)\n", (long long)perf_same_n, (long long)perf_same_diff);
}

/* ---- YDK_DSCWS=1: ydkproc が触った影のページの数え (shadow.h) ---- */
static int ws_flag = -1;

int shadow_ws_on(void)
{
	if (ws_flag < 0) {
		const char *e = getenv("YDK_DSCWS");
		ws_flag = e && *e == '1';
	}
	return ws_flag;
}

void shadow_ws_mark(int32_t sid, uint64_t addr, int now)
{
	struct shadow *s = get(sid);
	if (!s || !s->ws_cum[0])
		return;
	HANDLE sec = NULL;
	uint64_t o = locate(s, addr & ~0xfffull, NULL, &sec, NULL, NULL);
	int k = sec == s->section ? 0 : 1;
	if (o == UINT64_MAX || (o >> 12) >= s->ws_npg[k])
		return;
	uint64_t p = o >> 12;
	LONG bit = (LONG)(1u << (p & 31));
	InterlockedOr((volatile LONG *)&s->ws_cum[k][p >> 5], bit);
	if (now)
		InterlockedOr((volatile LONG *)&s->ws_now[k][p >> 5], bit);
}

void shadow_ws_now_clear(void)
{
	for (int i = 0; i < nsh; i++)
		for (int k = 0; k < 2; k++)
			if (sh[i].state == 2 && sh[i].ws_now[k])
				memset(sh[i].ws_now[k], 0, (size_t)((sh[i].ws_npg[k] + 31) >> 5) * 4);
}

/* bm の p0 から npg ページを upg ページの粒に分け、印のある粒の数 */
static uint64_t ws_units(const uint32_t *bm, uint64_t p0, uint64_t npg, uint64_t upg)
{
	uint64_t n = 0;
	for (uint64_t b = 0; b < npg; b += upg) {
		uint64_t e = b + upg < npg ? b + upg : npg;
		for (uint64_t p = p0 + b; p < p0 + e; p++)
			if ((bm[p >> 5] >> (p & 31)) & 1) {
				n++;
				break;
			}
	}
	return n;
}

#define WS_NU 5
static const uint64_t ws_unit_pg[WS_NU] = {1, 16, 64, 512, 16384}; /* 4KB 64KB 256KB 2MB 64MB */

/* 1 つの mapping (k 区画の foff から size バイト) の粒ごとの MB を line に足す。合計にも足す */
static int ws_line(char *line, size_t cap, const uint32_t *bm, uint64_t foff, uint64_t size, double *sum)
{
	int n = 0;
	static const char *const un[WS_NU] = {"4KB", "64KB", "256KB", "2MB", "64MB"};
	for (int u = 0; u < WS_NU; u++) {
		uint64_t c = ws_units(bm, foff >> 12, size >> 12, ws_unit_pg[u]);
		double mb = (double)c * (double)ws_unit_pg[u] * 4096.0 / 1048576.0;
		sum[u] += mb;
		n += snprintf(line + n, cap - (size_t)n, "%s%s %.1f", u ? "、" : "", un[u], mb);
	}
	return n;
}

static void ws_dump(struct shadow *s, const char *label)
{
	const char *dir = getenv("YDK_DSCWS_OUT");
	if (!dir || !*dir)
		return;
	char safe[48], u[33], path[MAX_PATH * 2];
	int j = 0;
	for (const char *p = label; *p && j < (int)sizeof safe - 1; p++)
		safe[j++] = (char)(((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || (*p >= '0' && *p <= '9') || *p == '-') ? *p : '_');
	safe[j] = 0;
	hex16(u, s->uuid);
	snprintf(path, sizeof path, "%s\\dscws-%.8s-%s.bin", dir, u, safe);
	FILE *f = fopen(path, "wb");
	if (!f) {
		eprintf("ydkd-xnu: 影の触った量: 書けない %s\n", path);
		return;
	}
	/* 見出し: YDKDSCWS、版、mapping の数、mapping ごと (番地、大きさ、位置、区画 0/1、保護)、区画ごとのページ数。続けて ビット表 */
	uint32_t hv[2] = {1, s->hdr.nmaps + (s->dc_on ? s->dc.nmaps : 0)};
	fwrite("YDKDSCWS", 1, 8, f);
	fwrite(hv, 4, 2, f);
	for (uint32_t i = 0; i < s->hdr.nmaps; i++) {
		uint64_t m[3] = {s->hdr.maps[i].addr, s->hdr.maps[i].size, s->hdr.maps[i].foff};
		uint32_t q[2] = {0, s->hdr.maps[i].prot};
		fwrite(m, 8, 3, f);
		fwrite(q, 4, 2, f);
	}
	for (uint32_t i = 0; s->dc_on && i < s->dc.nmaps; i++) {
		uint64_t m[3] = {s->dc.maps[i].addr, s->dc.maps[i].size, s->dc.maps[i].foff};
		uint32_t q[2] = {1, s->dc.maps[i].prot};
		fwrite(m, 8, 3, f);
		fwrite(q, 4, 2, f);
	}
	fwrite(s->ws_npg, 8, 2, f);
	for (int k = 0; k < 2; k++)
		if (s->ws_npg[k]) {
			fwrite(s->ws_cum[k], 4, (size_t)((s->ws_npg[k] + 31) >> 5), f);
			fwrite(s->ws_now[k], 4, (size_t)((s->ws_npg[k] + 31) >> 5), f);
		}
	fclose(f);
}

void shadow_ws_report(const char *label, int with_now)
{
	FILETIME c, x, k, u, now;
	double up = 0;
	if (GetProcessTimes(GetCurrentProcess(), &c, &x, &k, &u)) {
		GetSystemTimeAsFileTime(&now);
		ULARGE_INTEGER a = {.LowPart = c.dwLowDateTime, .HighPart = c.dwHighDateTime};
		ULARGE_INTEGER b = {.LowPart = now.dwLowDateTime, .HighPart = now.dwHighDateTime};
		up = (double)(b.QuadPart - a.QuadPart) / 1e7;
	}
	for (int i = 0; i < nsh; i++) {
		struct shadow *s = &sh[i];
		if (s->state != 2 || !s->ws_cum[0])
			continue;
		char uu[33];
		hex16(uu, s->uuid);
		uint64_t *st = s->stats;
		eprintf("ydkd-xnu: 影の触った量 [%s] 起動から %.0f 秒、影 %.8s: arch 層の 置く時に穴にした粒 %llu、穴にした粒 (口) %llu、"
			"影をやめた pmap %llu、UUID が違う / まだ %llu、スライドが 64KB でない %llu\n", label, up, uu,
			(unsigned long long)(st ? st[2] : 0), (unsigned long long)(st ? st[8] : 0), (unsigned long long)(st ? st[9] : 0),
			(unsigned long long)(st ? st[12] : 0), (unsigned long long)(st ? st[13] : 0));
		for (int w = with_now ? 1 : 0; w >= 0; w--) {
			double sum[WS_NU] = {0};
			char line[512];
			for (uint32_t m = 0; m < s->hdr.nmaps; m++) {
				ws_line(line, sizeof line, w ? s->ws_now[0] : s->ws_cum[0], s->hdr.maps[m].foff, s->hdr.maps[m].size, sum);
				eprintf("ydkd-xnu: 影の触った量 [%s] %s %s %#llx (%llu MB、組の %u): %s MB\n", label, w ? "今" : "今まで",
					(s->hdr.maps[m].prot & YDK_PROT_EXEC) ? "r-x" : "r--", (unsigned long long)s->hdr.maps[m].addr,
					(unsigned long long)(s->hdr.maps[m].size >> 20), s->hdr.maps[m].file, line);
			}
			for (uint32_t m = 0; s->dc_on && m < s->dc.nmaps; m++) {
				ws_line(line, sizeof line, w ? s->ws_now[1] : s->ws_cum[1], s->dc.maps[m].foff, s->dc.maps[m].size, sum);
				eprintf("ydkd-xnu: 影の触った量 [%s] %s __DATA_CONST %#llx (%llu MB、組の %u): %s MB\n", label,
					w ? "今" : "今まで", (unsigned long long)s->dc.maps[m].addr, (unsigned long long)(s->dc.maps[m].size >> 20),
					s->dc.maps[m].file, line);
			}
			eprintf("ydkd-xnu: 影の触った量 [%s] %s 合計: 4KB %.1f、64KB %.1f、256KB %.1f、2MB %.1f、64MB %.1f MB\n", label,
				w ? "今" : "今まで", sum[0], sum[1], sum[2], sum[3], sum[4]);
		}
		ws_dump(s, label);
	}
}
