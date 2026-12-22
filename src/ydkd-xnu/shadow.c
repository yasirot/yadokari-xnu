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
#include "hostdisk.h"
#include "physmem.h"
#include "../xnu-arch/include/ydk_xnu/window.h"
#include "../launcher/apfs.h"
#include "perf.h"
#include "shadow.h"
#include "elog.h"
#include "../a64/tbfix.h"

/* 既定で使うか (環境変数 YDK_DSCVIEW が無い時) */
#ifndef SHADOW_DEFAULT_ON
#define SHADOW_DEFAULT_ON 1
#endif
#define SHADOW_MAGIC "YDKSHAD1"
#define SHADOW_VERSION 1
#define SHADOW_HDR 0x10000ull
#define MAX_SHADOWS 8
#define A64_MAXFILES 96 /* arm64e の cache の組の file の数 (26 は 13、27.3 は 82) */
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
	int direct;   /* YDK_DSCDIRECT=1: 影のファイルを作らず、ディスクのイメージの section を直に map する (下の direct_prepare) */
	/* 版 36 (YDK_DSCBAND=1): 影のファイルを作らず、arch 層が band に page-in させたページを置く (下の shadow_band) */
	int band;
	const volatile uint64_t *band_gpa;
	const volatile uint16_t *band_valid;
	uint32_t band_ngran;
	uint8_t *band_patch; /* 粒ごと: 書き換えがある (書き換えの要るページが全部書き換え済みになるまでビューにしない) */
	uint16_t *band_need; /* 粒ごと: 書き換えの要るページ */
	/*
	 * 書き換えのある粒の写し (12-11): band で揃ったら、その 64KB を RAM の section (ページファイル裏付け) に写して書き換えを当て、そこを
	 * ビューにする。全体の約 2% (macOS で 1,708 粒、最大 107 MB) で、ディスクには書かない。粒ごとの写しの番号 + 1 (0 は書き換えなし)
	 */
	HANDLE band_pc_sec;
	uint8_t *band_pc_view;
	uint32_t *band_pc_slot;
	volatile LONG *band_pc_ready;
	SRWLOCK band_pc_lock;
	/* 粒を初めて使った順 (ビューに置いたか 4KB で置いた時。次の起動でこの順に先に読ませる。BootCache の playlist と同じ考え) */
	volatile LONG *band_used;
	uint32_t *band_ord;
	volatile LONG band_nord;
	uint32_t grp[64];
	int ngrp;
	/*
	 * arm64e の shared cache の影 (2026-12-20。環境変数 YDK_A64_SHADOW=1 と、置き場 YDK_A64_CACHE (ydkd-xnu の --a64 の時は main.c が入れる))。
	 * 写しを作らず、元の file ごとの section をそのまま置く (書き換えが要らない: 変換器がゲストのページを書き換えずに読む)。見出しの mapping の
	 * file は a64_sec の番号、foff は file の中の位置 (64KB にそろわないことがある。placeholder を割れば 4KB の境で置ける)
	 */
	int a64;
	HANDLE a64_sec[A64_MAXFILES];
	const uint8_t *a64_view[A64_MAXFILES];
	uint64_t a64_vsize[A64_MAXFILES];
	/* YDK_A64_TBFIX_K=1: TBFIX のある 64KB の粒 (17 粒) だけ RAM の写しで直し、XNU の共有領域 (ydk_a64_tbfix_k=1) と中身を揃える */
	HANDLE a64_tb_sec;
	uint8_t *a64_tb_view;
	uint32_t a64_tb_n;
#define TB_GRAN_MAX 128
	uint32_t a64_tb_gran[TB_GRAN_MAX];
	uint64_t a64_tb_addr[TB_GRAN_MAX];
	/* YDK_A64_SHADOW_DC=1: arm64e __DATA_CONST / __AUTH_CONST (slide info v5) を SEC_RESERVE RAM 区画で触った粒だけ遅延スライド */
	uint64_t a64_dc_orig[YDK_SHADOW_MAXMAPS];
	volatile LONG *a64_dc_done;
	uint32_t a64_dc_ngran;
	SRWLOCK a64_dc_lock;
} sh[MAX_SHADOWS];
static int nsh;
static SRWLOCK sh_lock = SRWLOCK_INIT;
static char sh_dir[MAX_PATH * 2];
static int sh_enabled;

static int direct_on(void);
static void direct_scan(void);
static void band_order_save(struct shadow *s);
static int band_pc_make(struct shadow *s, uint32_t g);
static int band_pc_is(const struct shadow *s, uint32_t g);
static int band_on(void)
{
	static int v = -1;
	if (v < 0) {
		const char *e = getenv("YDK_DSCBAND");
		v = e && *e == '1';
	}
	return v;
}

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
	/* 直の map (YDK_DSCDIRECT=1) と、写しの無いシミュレーターのキャッシュの影をイメージから埋める (image_fill) ために、いつも引く (十数 ms) */
	direct_scan();
	return 1;
}

/* arm64e の shared cache の影を使うか (環境変数 YDK_A64_SHADOW=1。既定は使わない) */
static int a64_on(void)
{
	static int v = -1;
	if (v < 0) {
		const char *e = getenv("YDK_A64_SHADOW");
		v = e && *e == '1';
	}
	return v;
}
static int a64_tbfix_k_on(void)
{
	static int v = -1;
	if (v < 0) {
		const char *e = getenv("YDK_A64_TBFIX_K");
		v = e && *e == '1';
	}
	return v;
}
static int a64_dc_on(void)
{
	static int v = -1;
	if (v < 0) {
		const char *e = getenv("YDK_A64_SHADOW_DC");
		v = e && *e == '1';
	}
	return v;
}
int shadow_enabled(void)
{
	return sh_enabled || a64_on();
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
/*
 * 12-11 (simshadow): iOS シミュレーターのキャッシュ (dyld_sim_shared_cache_*) は、ゲストの process が普通の私的な mmap で貼り、
 * 書ける mapping も写しの中身のまま見える (カーネルがスライドを当てない。dyld_sim が自分で書く)。環境変数 YDK_SIMSHADOW_RW=1 の時、
 * その書ける mapping (64KB の境から始まるもの) も読むだけで影に入れる。見出しの file の欄の SH_FILE_RAW の印で覚える
 * (見出しの形は変えない。macOS のキャッシュの影は前のまま)
 */
#define SH_FILE_RAW 0x10000u
#define SH_FILE_IDX(f) ((f) & 0xffffu)
/* 1: 64KB の境から始まる書ける mapping (__DATA_CONST)、2: __DATA も (頭の端数を除いて) */
static int sim_rw_on(void)
{
	static int v = -1;
	if (v < 0) {
		const char *e = getenv("YDK_SIMSHADOW_RW");
		v = e && (*e == '1' || *e == '2') ? *e - '0' : 0;
	}
	return v;
}

static int plan(struct shadow *s, const uint32_t *grp, int ngrp)
{
	struct shadow_hdr *h = &s->hdr;
	const char *w0 = ngrp > 0 ? hostfs_file_win(grp[0]) : "";
	int sim_rw = sim_rw_on() && strstr(w0, "dyld_sim_shared_cache") != NULL;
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
			int raw = 0;
			if ((maxp & 2) || slide_size) {
				/* シミュレーターのキャッシュの書ける mapping は、読むだけで入れる (上の sim_rw_on) */
				if (!sim_rw)
					continue;
				raw = 1;
			}
			uint64_t addr = m[0], size = m[1], coff = m[2];
			if (raw && sim_rw_on() >= 2 && (addr & (GRAN - 1))) {
				/*
				 * 12-11: 書ける mapping の 2 つ目 (__DATA) は 64KB の境から始まらない。最初の 64KB の境から後ろを入れる (頭の端数は
				 * 影にしない)。101805 の数えで __DATA の読みの fault は 57 万回
				 */
				uint64_t skip = GRAN - (addr & (GRAN - 1));
				if (size <= skip + GRAN)
					continue;
				addr += skip;
				size -= skip;
				coff += skip;
			}
			if ((addr & (GRAN - 1)) || size < GRAN)
				continue;
			if (h->nmaps == YDK_SHADOW_MAXMAPS)
				break;
			uint32_t i = h->nmaps++;
			h->maps[i].addr = addr;
			h->maps[i].size = (size + 0xfff) & ~0xfffull;
			h->maps[i].foff = foff;
			h->maps[i].cache_off = coff;
			h->maps[i].file = (uint32_t)g | (raw ? SH_FILE_RAW : 0);
			h->maps[i].prot = raw ? YDK_PROT_READ : initp & 7;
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
		m->flags = (s->hdr.maps[i].file & SH_FILE_RAW) ? YDK_SHADOW_MAP_RAW : 0;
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
			if (hostfs_read(grp[SH_FILE_IDX(h->maps[i].file)], h->maps[i].cache_off + o, buf, len) < 0 ||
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

/* 疎な影の埋まった粒の印を <影>.filled に書く (影の中身を書き出してから) */
static void filled_save(struct shadow *s)
{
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
		return;
	}
	eprintf("ydkd-xnu: 疎な影: 埋まった粒 %u (%.1f MB) / %u を残した\n", n, (double)n * 64.0 / 1024.0, ng);
}

/* 埋めた粒の印を残す (ydkd-xnu が終わる前。影の中身を書き出してから印を書く) */
void shadow_finish(void)
{
	for (int i = 0; i < nsh; i++)
		if (sh[i].state == 2 && sh[i].band)
			band_order_save(&sh[i]);
	if (!shadow_sparse_on())
		return;
	for (int i = 0; i < nsh; i++) {
		struct shadow *s = &sh[i];
		if (s->state != 2 || !s->wfile || !s->sim_filled)
			continue;
		filled_save(s);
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

/*
 * 12-11 (YDK_DSCDIRECT=1、internal/design/shared-translation.md の 3.4): iOS シミュレーターのキャッシュは、ゲストのディスクのイメージ
 * (--disk) の Data のボリュームに、圧縮なしで置いてある。影のファイルを作らず、イメージの section を直に map する。
 * - 起動の時にイメージの中のキャッシュのファイルを APFS の読み手 (src/launcher/apfs.c) で引いておき (direct_scan)、組のファイルを
 *   大きさと頭 (0x200) で探す。mapping ごとにまるごと入る extent のイメージの中の位置を見出しの foff にする。入る extent が無い
 *   mapping は使わない
 * - 使う前に、section のビューで頭をもう 1 度比べる (起動の後にゲストがキャッシュを作り直した時など)
 * - 書き換え (hostfs_has_patch) のある粒は埋まっていない粒にして、どの process にもビューで見せない (XNU が書き換えたページを
 *   4KB で map する。YDK_DSCFILL=sim / sparse の決まり)。埋めさせる頼み (shadow_want) は出さない
 * - ゲストの書き込みは hostdisk.c が buffered で書くので、同じファイルの section のビューと食い違わない (Windows の cache manager)
 */
static int direct_on(void)
{
	static int v = -1;
	if (v < 0) {
		const char *e = getenv("YDK_DSCDIRECT");
		v = e && *e == '1';
	}
	return v;
}

#define DIRECT_MAXF 16
#define DIRECT_MAXX 8
static uint64_t direct_oldfoff[YDK_SHADOW_MAXMAPS]; /* 影のファイルの中の位置 (YDK_DSCDIRECT_CHECK で前の影と比べるため) */

/* 先読みの範囲 (direct_prepare か direct_scan が書き、裏のスレッドが読む) */
typedef struct {
	PVOID VirtualAddress;
	SIZE_T NumberOfBytes;
} mrange_t;
#define DIRECT_PF_MAX 64
static mrange_t direct_pf[DIRECT_PF_MAX];
static uint32_t direct_pf_n;
static int direct_pf_started;

/* イメージの section (直の map のビューと先読みが共に使う。ydkd-xnu が終わるまで開いたまま) */
static HANDLE dimg_file = INVALID_HANDLE_VALUE, dimg_sec;
static const uint8_t *dimg_view;
static uint64_t dimg_size;
static char dimg_path[MAX_PATH * 2];

static int direct_open_image(const char *img)
{
	if (dimg_view)
		return strcmp(dimg_path, img) ? -1 : 0;
	HANDLE f = CreateFileA(img, GENERIC_READ | GENERIC_EXECUTE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING,
			       FILE_ATTRIBUTE_NORMAL, NULL);
	LARGE_INTEGER isz = {0};
	HANDLE sec = f != INVALID_HANDLE_VALUE && GetFileSizeEx(f, &isz) ? CreateFileMappingA(f, NULL, PAGE_EXECUTE_READ, 0, 0, NULL) : NULL;
	const uint8_t *view = sec ? MapViewOfFile(sec, FILE_MAP_READ, 0, 0, 0) : NULL;
	if (!view) {
		if (sec)
			CloseHandle(sec);
		if (f != INVALID_HANDLE_VALUE)
			CloseHandle(f);
		return -1;
	}
	dimg_file = f;
	dimg_sec = sec;
	dimg_size = (uint64_t)isz.QuadPart;
	snprintf(dimg_path, sizeof dimg_path, "%s", img);
	dimg_view = view;
	return 0;
}
static DWORD WINAPI direct_pf_thread(void *arg);

/*
 * PrefetchVirtualMemory (Windows 8 から。ビルドの _WIN32_WINNT が低いので名前で引く)。I/O の優先度を下げてから頼む
 * (ydkproc の初めての触りの読みを先に通す)
 */
static DWORD WINAPI direct_pf_thread(void *arg)
{
	(void)arg;
	typedef BOOL(WINAPI * prefetch_fn)(HANDLE, ULONG_PTR, mrange_t *, ULONG);
	prefetch_fn pf = (prefetch_fn)(void *)GetProcAddress(GetModuleHandleA("kernel32.dll"), "PrefetchVirtualMemory");
	if (!pf)
		return 0;
	SetThreadPriority(GetCurrentThread(), THREAD_MODE_BACKGROUND_BEGIN);
	uint64_t total = 0;
	for (uint32_t i = 0; i < direct_pf_n; i++)
		total += direct_pf[i].NumberOfBytes;
	ULONGLONG t0 = GetTickCount64();
	BOOL ok = pf(GetCurrentProcess(), direct_pf_n, direct_pf, 0);
	eprintf("ydkd-xnu: 共有キャッシュの直の map: %.0f MB を先読みした (%s、%llu ms)\n", (double)total / 1048576.0, ok ? "受けた" : "失敗",
		(unsigned long long)(GetTickCount64() - t0));
	SetThreadPriority(GetCurrentThread(), THREAD_MODE_BACKGROUND_END);
	return 0;
}

/*
 * 起動の時 (ゲストがディスクを書き始める前) に、イメージの中のシミュレーターのキャッシュのファイルを引いておく。ゲストが動いている間は
 * APFS の木が書き換わっていて、途中の状態を読んでしまう (12-11 の試しで omap の節が書きかけだった)。
 * /Library/Developer/CoreSimulator/Caches/dyld/<macOS の版>/<ランタイム>/dyld_sim_shared_cache_*
 */
#define DSCAN_MAX 64
static struct {
	uint32_t disk;
	uint64_t size;
	int nex;
	struct apfs_extent ex[DIRECT_MAXX];
	uint8_t hd[0x200];
} dscan[DSCAN_MAX];
static int ndscan;
static struct apfs dscan_a;
static uint32_t dscan_disk;
static char dscan_path[1024];

static void dscan_file(const char *name, void *ctx)
{
	(void)ctx;
	size_t l = strlen(name);
	if (strncmp(name, "dyld_sim_shared_cache_", 22) || (l > 4 && !strcmp(name + l - 4, ".map")) || (l > 6 && !strcmp(name + l - 6, ".atlas")) ||
	    ndscan == DSCAN_MAX)
		return;
	char p[1280];
	snprintf(p, sizeof p, "%s/%s", dscan_path, name);
	struct apfs_extent ex[DIRECT_MAXX];
	int n = 0;
	uint64_t sz = 0;
	if (apfs_file_extents(&dscan_a, 0x40, p, ex, DIRECT_MAXX, &n, &sz) < 0)
		return;
	for (int x = 0; x < n; x++) {
		if (ex[x].la != 0 || !ex[x].off)
			continue;
		LARGE_INTEGER o;
		o.QuadPart = (LONGLONG)ex[x].off;
		DWORD got = 0;
		OVERLAPPED ov = {.Offset = o.LowPart, .OffsetHigh = (DWORD)o.HighPart};
		if (!ReadFile(dscan_a.f, dscan[ndscan].hd, sizeof dscan[ndscan].hd, &got, &ov) || got != sizeof dscan[ndscan].hd)
			return;
		dscan[ndscan].disk = dscan_disk;
		dscan[ndscan].size = sz;
		dscan[ndscan].nex = n;
		memcpy(dscan[ndscan].ex, ex, sizeof ex);
		ndscan++;
		return;
	}
}

static char dscan_sub[32][256];
static int ndscan_sub;
static void dscan_dir(const char *name, void *ctx)
{
	(void)ctx;
	if (ndscan_sub < 32 && name[0] != '.')
		snprintf(dscan_sub[ndscan_sub++], sizeof dscan_sub[0], "%s", name);
}

static void direct_scan(void)
{
	ULONGLONG t0 = GetTickCount64();
	const char *img;
	for (uint32_t d = 0; (img = hostdisk_path(d)) != NULL; d++) {
		wchar_t w[MAX_PATH * 2];
		if (!MultiByteToWideChar(CP_ACP, 0, img, -1, w, MAX_PATH * 2) || apfs_open(&dscan_a, w) < 0)
			continue;
		dscan_disk = d;
		const char *top = "/Library/Developer/CoreSimulator/Caches/dyld";
		ndscan_sub = 0;
		apfs_dir(&dscan_a, 0x40, top, dscan_dir, NULL);
		char vers[32][256];
		int nv = ndscan_sub;
		memcpy(vers, dscan_sub, sizeof vers);
		for (int v = 0; v < nv; v++) {
			char p1[600];
			snprintf(p1, sizeof p1, "%s/%s", top, vers[v]);
			ndscan_sub = 0;
			apfs_dir(&dscan_a, 0x40, p1, dscan_dir, NULL);
			for (int r = 0; r < ndscan_sub; r++) {
				snprintf(dscan_path, sizeof dscan_path, "%s/%s", p1, dscan_sub[r]);
				apfs_dir(&dscan_a, 0x40, dscan_path, dscan_file, NULL);
			}
		}
		apfs_close(&dscan_a);
	}
	eprintf("ydkd-xnu: 共有キャッシュの直の map: イメージの中のシミュレーターのキャッシュのファイル %d 個 (%llu ms)\n", ndscan,
		(unsigned long long)(GetTickCount64() - t0));
	/*
	 * 前の起動でシミュレーターのキャッシュを直に map したなら (印 dscdirect.used)、今から裏で先読みする (同じ section のビューで。
	 * macOS の起動の間に読み終える見込み)。使わなかった起動の後は読まない
	 */
	const char *pf = getenv("YDK_DSCDIRECT_PREFETCH");
	char used = 0;
	if (!direct_on() || ndscan == 0 || (pf && *pf == '0') || hostfs_blob_get("dscdirect.used", &used, 1) != 1 || used != '1')
		return;
	hostfs_blob_put("dscdirect.used", "0", 1); /* 印は 1 回で消す (この起動で使えば direct_prepare がまた付ける) */
	if (direct_open_image(hostdisk_path(dscan[0].disk)) < 0)
		return;
	uint32_t n = 0;
	for (int i = 0; i < ndscan; i++)
		for (int x = 0; x < dscan[i].nex && n < DIRECT_PF_MAX; x++)
			if (dscan[i].disk == dscan[0].disk && dscan[i].ex[x].off && dscan[i].ex[x].off + dscan[i].ex[x].len <= dimg_size) {
				direct_pf[n].VirtualAddress = (void *)(dimg_view + dscan[i].ex[x].off);
				direct_pf[n++].NumberOfBytes = (SIZE_T)dscan[i].ex[x].len;
			}
	direct_pf_n = n;
	direct_pf_started = 1;
	HANDLE th = CreateThread(NULL, 0, direct_pf_thread, NULL, 0, NULL);
	if (th)
		CloseHandle(th);
}
static int direct_prepare(struct shadow *s, const uint32_t *grp, int n)
{
	if (!shadow_sim_on()) {
		eprintf("ydkd-xnu: 共有キャッシュの直の map: YDK_DSCFILL=sim か sparse の時だけ使う。影のファイルで動く\n");
		return -1;
	}
	if (n <= 0 || n > DIRECT_MAXF)
		return -1;
	/* 組のファイルを、起動の時に引いたファイル (direct_scan) から大きさと頭 (0x200) で探す */
	static struct apfs_extent ex[DIRECT_MAXF][DIRECT_MAXX];
	int nex[DIRECT_MAXF];
	const char *img = NULL;
	for (int k = 0; k < n; k++) {
		uint8_t hd[0x200];
		int hit = -1;
		if (hostfs_read(grp[k], 0, hd, sizeof hd) >= 0)
			for (int i = 0; i < ndscan && hit < 0; i++)
				if (dscan[i].size == hostfs_file_size(grp[k]) && !memcmp(dscan[i].hd, hd, sizeof hd) &&
				    (!img || !strcmp(img, hostdisk_path(dscan[i].disk))))
					hit = i;
		if (hit < 0) {
			eprintf("ydkd-xnu: 共有キャッシュの直の map: 組の %d 番目のファイルがイメージの中に見つからない。影のファイルで動く\n", k);
			return -1;
		}
		img = hostdisk_path(dscan[hit].disk);
		memcpy(ex[k], dscan[hit].ex, sizeof ex[k]);
		nex[k] = dscan[hit].nex;
	}
	int ok = direct_open_image(img) == 0;
	HANDLE f = dimg_file, sec = dimg_sec;
	const uint8_t *view = dimg_view;
	LARGE_INTEGER isz;
	isz.QuadPart = (LONGLONG)dimg_size;
	/* 頭をゲストのファイルの見出し (hostfs の写しか見出しのファイル) と比べる */
	for (int k = 0; ok && k < n; k++) {
		uint8_t hd[0x200];
		ok = 0;
		for (int x = 0; x < nex[k]; x++)
			if (ex[k][x].la == 0 && ex[k][x].off && ex[k][x].off + sizeof hd <= (uint64_t)isz.QuadPart)
				ok = hostfs_read(grp[k], 0, hd, sizeof hd) >= 0 && !memcmp(view + ex[k][x].off, hd, sizeof hd);
		if (!ok)
			eprintf("ydkd-xnu: 共有キャッシュの直の map: 組の %d 番目のファイルの頭がイメージの中身と合わない。影のファイルで動く\n", k);
	}
	uint32_t j = 0, dropped = 0;
	for (uint32_t i = 0; ok && i < s->hdr.nmaps; i++) {
		int k = (int)SH_FILE_IDX(s->hdr.maps[i].file);
		uint64_t co = s->hdr.maps[i].cache_off, sz = s->hdr.maps[i].size, fo = 0;
		for (int x = 0; k < n && x < nex[k] && !fo; x++)
			if (ex[k][x].off && ex[k][x].la <= co && co + sz <= ex[k][x].la + ex[k][x].len &&
			    ex[k][x].off + (co - ex[k][x].la) + sz <= (uint64_t)isz.QuadPart)
				fo = ex[k][x].off + (co - ex[k][x].la);
		if (!fo) {
			dropped++;
			continue;
		}
		direct_oldfoff[j] = s->hdr.maps[i].foff;
		s->hdr.maps[j] = s->hdr.maps[i];
		s->hdr.maps[j++].foff = fo;
	}
	if (!ok || !j)
		return -1; /* イメージの section は開いたまま (起動の時の先読みと共に使う) */
	s->hdr.nmaps = j;
	s->hdr.total = (uint64_t)isz.QuadPart;
	s->file = f;
	s->section = sec;
	s->view = view;
	s->view_size = (uint64_t)isz.QuadPart;
	s->direct = 1;
	eprintf("ydkd-xnu: 共有キャッシュの直の map: %s の中の %d 個のファイル、mapping %u 個 (extent に入らず使わない %u 個)\n", img, n, j,
		dropped);
	/* 次の ydkd-xnu の起動で、起動の時から先読みする印 (direct_scan) */
	hostfs_blob_put("dscdirect.used", "1", 1);
	/*
	 * 先読み: target.img は疎なファイルで、section を作り直すと ydkproc の初めての触りが 1 page 7〜11 µs のディスクの読みになる (12-11 に
	 * 測った。Windows の cache に残らない。疎でない shadow file は 0.8 µs)。同じ section の中なら 2 度目から 0.8 µs なので、mapping の全体を
	 * この section のビューで PrefetchVirtualMemory に読ませる。起動の時に先読みを始めていれば (direct_scan) 重ねない。
	 * YDK_DSCDIRECT_PREFETCH=0 で止める
	 */
	const char *pf = getenv("YDK_DSCDIRECT_PREFETCH");
	if (!(pf && *pf == '0') && !direct_pf_started) {
		direct_pf_started = 1;
		direct_pf_n = j;
		for (uint32_t i = 0; i < j; i++) {
			direct_pf[i].VirtualAddress = (void *)(view + s->hdr.maps[i].foff);
			direct_pf[i].NumberOfBytes = (SIZE_T)s->hdr.maps[i].size;
		}
		/* 裏のスレッドで (PrefetchVirtualMemory は読み終わるまで戻らないことがある。12-11 の試しで 11 秒) */
		HANDLE th = CreateThread(NULL, 0, direct_pf_thread, NULL, 0, NULL);
		if (th)
			CloseHandle(th);
	}
	return 0;
}

/* 書き換えの無い粒を「埋まった」にする (直の map。sim_filled を作った後) */
static void direct_fill(struct shadow *s, const uint32_t *grp)
{
	uint32_t holes = 0, filled = 0;
	for (uint32_t i = 0; i < s->desc.nmaps; i++) {
		const struct ydk_shadow_map *m = &s->desc.maps[i];
		if (m->flags & YDK_SHADOW_MAP_DC)
			continue;
		for (uint32_t j = 0; j < s->hdr.nmaps; j++) {
			if (s->hdr.maps[j].addr != m->addr)
				continue;
			uint32_t fi = grp[SH_FILE_IDX(s->hdr.maps[j].file)], ng = (uint32_t)(m->size >> YDK_SHADOW_GRAN_SHIFT);
			for (uint32_t k = 0; k < ng; k++) {
				uint32_t g = m->gbase + k;
				if (hostfs_has_patch(fi, s->hdr.maps[j].cache_off + ((uint64_t)k << YDK_SHADOW_GRAN_SHIFT), GRAN)) {
					holes++;
					continue;
				}
				s->sim_filled[g >> 5] |= (LONG)(1u << (g & 31));
				filled++;
			}
			break;
		}
	}
	eprintf("ydkd-xnu: 共有キャッシュの直の map: 粒 %u を map する、書き換えのある粒 %u は XNU のページで\n", filled, holes);
	/* YDK_DSCDIRECT_CHECK=前の影のファイル: map する粒が前の影 (書き換えを当てた写し) とバイト単位で同じかを 1 度だけ確かめる */
	const char *chk = getenv("YDK_DSCDIRECT_CHECK");
	HANDLE cf = chk && *chk ? CreateFileA(chk, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, NULL, OPEN_EXISTING, 0, NULL)
				: INVALID_HANDLE_VALUE;
	HANDLE cs = cf != INVALID_HANDLE_VALUE ? CreateFileMappingA(cf, NULL, PAGE_READONLY, 0, 0, NULL) : NULL;
	const uint8_t *cv = cs ? MapViewOfFile(cs, FILE_MAP_READ, 0, 0, 0) : NULL;
	if (!cv)
		return;
	LARGE_INTEGER csz = {0};
	GetFileSizeEx(cf, &csz);
	uint64_t same = 0, diff = 0;
	for (uint32_t i = 0; i < s->desc.nmaps; i++) {
		const struct ydk_shadow_map *m = &s->desc.maps[i];
		for (uint32_t j = 0; !(m->flags & YDK_SHADOW_MAP_DC) && j < s->hdr.nmaps; j++) {
			if (s->hdr.maps[j].addr != m->addr)
				continue;
			for (uint32_t k = 0; k < (uint32_t)(m->size >> YDK_SHADOW_GRAN_SHIFT); k++) {
				uint32_t g = m->gbase + k;
				uint64_t o = (uint64_t)k << YDK_SHADOW_GRAN_SHIFT;
				if (!((s->sim_filled[g >> 5] >> (g & 31)) & 1) || direct_oldfoff[j] + o + GRAN > (uint64_t)csz.QuadPart)
					continue;
				if (!memcmp(s->view + s->hdr.maps[j].foff + o, cv + direct_oldfoff[j] + o, GRAN))
					same++;
				else if (diff++ < 8)
					eprintf("ydkd-xnu: 共有キャッシュの直の map の確かめ: 違う粒 %u (mapping %u の %#llx)\n", g, j, (unsigned long long)o);
			}
			break;
		}
	}
	eprintf("ydkd-xnu: 共有キャッシュの直の map の確かめ: 前の影と同じ粒 %llu、違う粒 %llu\n", (unsigned long long)same,
		(unsigned long long)diff);
	UnmapViewOfFile(cv);
	CloseHandle(cs);
	CloseHandle(cf);
}

/*
 * 12-11: 写しの無いシミュレーターのキャッシュの組の疎な影を、イメージ (target.img) の中のファイルの extent から埋める (image_fill)。
 * 写しは消してあるので、見出しが変わる (YDK_SIMSHADOW_RW=1 で書ける mapping を足す、Xcode の更新など) と、前は空の疎な影に置き換わって
 * 影なしに戻っていた (todo の dscupdate)。直の map (YDK_DSCDIRECT=1) で同じ中身を見せる試しは、target.img の section のビューを置く・外す
 * のが 1 回 61.6 / 265.6 µs (影のファイルは 2.1 / 1.9 µs) と重く、書ける mapping を入れると iPad の起動が 42.3 秒になった (222234)。
 * 中身は、ファイルを起動の時に引いた extent (direct_scan) から mapping ごとに 8 MB ずつ読んで影に書く。書き換えのある粒 (rtpatch の
 * 書き換えの当たる所) と extent に入らない粒は埋めない (穴。XNU のページで)。埋めたら <影>.filled を書く。
 * 環境変数 YDK_SHADOW_IMAGE_CHECK=<前の影のファイル> で、同じ番地の mapping の埋めた粒を前の影とバイト単位で比べる
 */
static int dscan_find(uint32_t fi)
{
	uint8_t hd[0x200];
	if (hostfs_read(fi, 0, hd, sizeof hd) < 0)
		return -1;
	for (int i = 0; i < ndscan; i++)
		if (dscan[i].size == hostfs_file_size(fi) && !memcmp(dscan[i].hd, hd, sizeof hd))
			return i;
	return -1;
}

/* ファイルの中の [fo, fo + len) のイメージの中の位置 (1 つの extent に入らなければ 0) */
static uint64_t dscan_off(int i, uint64_t fo, uint64_t len)
{
	for (int x = 0; x < dscan[i].nex; x++) {
		const struct apfs_extent *e = &dscan[i].ex[x];
		if (e->off && e->la <= fo && fo + len <= e->la + e->len)
			return e->off + (fo - e->la);
	}
	return 0;
}

static void image_check(struct shadow *s, const char *old, const char *path)
{
	HANDLE f = CreateFileA(old, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, NULL, OPEN_EXISTING, 0, NULL);
	HANDLE nf = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING, 0, NULL);
	struct shadow_hdr *oh = malloc(sizeof *oh);
	uint8_t *a = malloc(GRAN), *b = malloc(GRAN);
	uint64_t same = 0, diff = 0, nomap = 0;
	if (f == INVALID_HANDLE_VALUE || nf == INVALID_HANDLE_VALUE || !oh || !a || !b || read_file(f, 0, oh, sizeof *oh) < 0 ||
	    memcmp(oh->magic, SHADOW_MAGIC, 8)) {
		eprintf("ydkd-xnu: 影をイメージから埋めた確かめ: 前の影か今の影を読めない: %s\n", old);
		goto out;
	}
	for (uint32_t i = 0; i < s->desc.nmaps; i++) {
		const struct ydk_shadow_map *m = &s->desc.maps[i];
		uint32_t j, o;
		for (j = 0; j < s->hdr.nmaps && s->hdr.maps[j].addr != m->addr; j++)
			;
		for (o = 0; o < oh->nmaps && oh->maps[o].addr != m->addr; o++)
			;
		if ((m->flags & YDK_SHADOW_MAP_DC) || j == s->hdr.nmaps)
			continue;
		uint32_t ng = (uint32_t)(m->size >> YDK_SHADOW_GRAN_SHIFT);
		if (o == oh->nmaps) {
			nomap += ng; /* 前の影に無い mapping (YDK_SIMSHADOW_RW=1 で足した書ける mapping) */
			continue;
		}
		for (uint32_t q = 0; q < ng; q++) {
			uint32_t g = m->gbase + q;
			uint64_t off = (uint64_t)q << YDK_SHADOW_GRAN_SHIFT;
			if (!((s->sim_filled[g >> 5] >> (g & 31)) & 1) || off + GRAN > (oh->maps[o].size & ~(GRAN - 1)))
				continue;
			if (read_file(nf, s->hdr.maps[j].foff + off, a, (DWORD)GRAN) < 0 || read_file(f, oh->maps[o].foff + off, b, (DWORD)GRAN) < 0)
				goto out;
			if (!memcmp(a, b, GRAN))
				same++;
			else if (diff++ < 8)
				eprintf("ydkd-xnu: 影をイメージから埋めた確かめ: 違う粒 %u (mapping %#llx の %#llx)\n", g, (unsigned long long)m->addr,
					(unsigned long long)off);
		}
	}
	eprintf("ydkd-xnu: 影をイメージから埋めた確かめ: 前の影と同じ粒 %llu、違う粒 %llu、前の影に無い mapping の粒 %llu\n", (unsigned long long)same,
		(unsigned long long)diff, (unsigned long long)nomap);
out:
	free(oh);
	free(a);
	free(b);
	if (f != INVALID_HANDLE_VALUE)
		CloseHandle(f);
	if (nf != INVALID_HANDLE_VALUE)
		CloseHandle(nf);
}

static uint32_t image_fill(struct shadow *s, const uint32_t *grp, int n, const char *path)
{
	if (ndscan == 0 || !s->wfile || !s->sim_filled || n <= 0 || n > 64)
		return 0;
	int idx[64];
	for (int k = 0; k < n; k++) {
		idx[k] = dscan_find(grp[k]);
		if (idx[k] < 0 || dscan[idx[k]].disk != dscan[idx[0]].disk) {
			eprintf("ydkd-xnu: 影をイメージから埋める: 組の %d 番目のファイルがイメージの中に見つからない\n", k);
			return 0;
		}
	}
	const char *img = hostdisk_path(dscan[idx[0]].disk);
	HANDLE f = CreateFileA(img, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING,
			       FILE_FLAG_SEQUENTIAL_SCAN, NULL);
	const DWORD blk = 8u << 20;
	uint8_t *buf = malloc(blk);
	if (f == INVALID_HANDLE_VALUE || !buf) {
		eprintf("ydkd-xnu: 影をイメージから埋める: %s を開けない\n", img);
		free(buf);
		if (f != INVALID_HANDLE_VALUE)
			CloseHandle(f);
		return 0;
	}
	ULONGLONG t0 = GetTickCount64();
	uint32_t filled = 0, patched = 0, missing = 0;
	uint64_t bytes = 0;
	int err = 0;
	for (uint32_t i = 0; i < s->desc.nmaps && !err; i++) {
		const struct ydk_shadow_map *m = &s->desc.maps[i];
		uint32_t j;
		for (j = 0; j < s->hdr.nmaps && s->hdr.maps[j].addr != m->addr; j++)
			;
		if ((m->flags & YDK_SHADOW_MAP_DC) || j == s->hdr.nmaps)
			continue;
		int k = (int)SH_FILE_IDX(s->hdr.maps[j].file);
		if (k >= n)
			continue;
		uint64_t co = s->hdr.maps[j].cache_off, fo = s->hdr.maps[j].foff, sz = m->size;
		for (uint64_t o = 0; o < sz && !err; o += blk) {
			DWORD len = (DWORD)(sz - o < blk ? sz - o : blk);
			/* 8 MB を 64KB の粒ごとに読む (粒が 1 つの extent に入らなければ 4KB ずつ。入らないページがあれば埋めない) */
			uint8_t ok[128];
			for (DWORD p = 0; p < len; p += (DWORD)GRAN) {
				uint64_t io = dscan_off(idx[k], co + o + p, GRAN);
				ok[p >> YDK_SHADOW_GRAN_SHIFT] = 1;
				if (io) {
					if (read_file(f, io, buf + p, (DWORD)GRAN) < 0)
						ok[p >> YDK_SHADOW_GRAN_SHIFT] = 0;
					continue;
				}
				for (DWORD q = 0; q < GRAN; q += 4096) {
					uint64_t io4 = dscan_off(idx[k], co + o + p + q, 4096);
					if (!io4 || read_file(f, io4, buf + p + q, 4096) < 0) {
						ok[p >> YDK_SHADOW_GRAN_SHIFT] = 0;
						break;
					}
				}
			}
			if (write_file(s->wfile, fo + o, buf, len) < 0) {
				err = 1;
				break;
			}
			bytes += len;
			for (DWORD p = 0; p < len; p += (DWORD)GRAN) {
				uint32_t g = m->gbase + (uint32_t)((o + p) >> YDK_SHADOW_GRAN_SHIFT);
				if (!ok[p >> YDK_SHADOW_GRAN_SHIFT]) {
					missing++;
					continue;
				}
				if (hostfs_has_patch(grp[k], co + o + p, GRAN)) {
					patched++;
					continue;
				}
				s->sim_filled[g >> 5] |= (LONG)(1u << (g & 31));
				filled++;
			}
		}
	}
	free(buf);
	CloseHandle(f);
	eprintf("ydkd-xnu: 影をイメージから埋めた: %s の中の %d 個のファイルから %.1f MB、埋めた粒 %u、書き換えのある粒 %u と extent に入らない粒 %u は"
		"埋めない (XNU のページで)、%llu ms%s\n",
		img, n, (double)bytes / 1048576.0, filled, patched, missing, (unsigned long long)(GetTickCount64() - t0), err ? "。書けずに止めた" : "");
	if (err) {
		for (uint32_t w = 0; w < (s->desc.ngran + 31) / 32; w++)
			s->sim_filled[w] = 0;
		return 0;
	}
	filled_save(s);
	const char *chk = getenv("YDK_SHADOW_IMAGE_CHECK");
	if (chk && *chk)
		image_check(s, chk, path);
	return filled;
}

/*
 * arm64e の shared cache の組 (YDK_A64_CACHE の置き場の dyld_shared_cache_arm64e と、その後ろの .01 などの file)。本体の UUID (見出しの 0x58) が uuid と
 * 合えば、file の数 (paths があれば道を入れる。本体が [0])。合わなければ 0
 */
static int a64_find(const uint8_t *uuid, char (*paths)[MAX_PATH], int max)
{
	const char *dir = getenv("YDK_A64_CACHE");
	char p[MAX_PATH];
	if (!dir || !*dir || snprintf(p, sizeof p, "%s\\dyld_shared_cache_arm64e", dir) >= (int)sizeof p)
		return 0;
	HANDLE f = CreateFileA(p, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, NULL, OPEN_EXISTING, 0, NULL);
	uint8_t hd[0x68];
	DWORD k = 0;
	const int ok = f != INVALID_HANDLE_VALUE && ReadFile(f, hd, sizeof hd, &k, NULL) && k == sizeof hd && !memcmp(hd, "dyld_v1", 7) && !memcmp(hd + 0x58, uuid, 16);
	if (f != INVALID_HANDLE_VALUE)
		CloseHandle(f);
	if (!ok)
		return 0;
	int n = 0;
	if (paths && max > 0)
		snprintf(paths[n], MAX_PATH, "%s", p);
	n++;
	WIN32_FIND_DATAA fd;
	char pat[MAX_PATH];
	snprintf(pat, sizeof pat, "%s\\dyld_shared_cache_arm64e.*", dir);
	HANDLE h = FindFirstFileA(pat, &fd);
	if (h == INVALID_HANDLE_VALUE)
		return n;
	do {
		const size_t l = strlen(fd.cFileName);
		/* Windows の型は「名前.*」で拡張子の無い本体の名前にも当たる (本体は上で [0] に入れた) */
		if (!_stricmp(fd.cFileName, "dyld_shared_cache_arm64e") || (l > 4 && !strcmp(fd.cFileName + l - 4, ".map")) || (l > 6 && !strcmp(fd.cFileName + l - 6, ".atlas")) ||
		    (l > 8 && !strcmp(fd.cFileName + l - 8, ".symbols")))
			continue;
		if (paths && n < max)
			snprintf(paths[n], MAX_PATH, "%s\\%s", dir, fd.cFileName);
		n++;
	} while (FindNextFileA(h, &fd) && n < A64_MAXFILES + 1); /* 多すぎれば呼んだ側が使わない */
	FindClose(h);
	return n;
}
/* arm64e の slide info v5 (16KB ページ、PAC なし) を 1 ページ分に当てる (XNU vm_shared_region_slide_page_v5 と同じ計算) */
static void a64_dc_slide_16k(uint8_t *page, const uint8_t *blob, uint64_t blob_size, uint32_t pg_idx, uint64_t slide)
{
	if (blob_size < 24)
		return;
	uint32_t ver, psz, cnt;
	uint64_t value_add;
	memcpy(&ver, blob, 4);
	memcpy(&psz, blob + 4, 4);
	memcpy(&cnt, blob + 8, 4);
	memcpy(&value_add, blob + 16, 8);
	if (ver != 5 || psz != 16384 || pg_idx >= cnt || 24ull + (uint64_t)(pg_idx + 1) * 2 > blob_size)
		return;
	uint16_t entry;
	memcpy(&entry, blob + 24 + (uint64_t)pg_idx * 2, 2);
	if (entry == 0xffffu)
		return;
	uint8_t *p = page;
	uint64_t delta = entry;
	do {
		p += delta;
		if ((size_t)(p - page) + 8 > 16384)
			break;
		uint64_t raw;
		memcpy(&raw, p, 8);
		delta = ((raw & 0x7FF0000000000000ull) >> 52) * 8ull;
		uint64_t high8 = (raw << 22) & 0xFF00000000000000ull;
		int is_auth = (raw & (1ull << 63)) != 0;
		uint64_t val = (raw & 0x3FFFFFFFFull) + value_add + slide;
		if (!is_auth)
			val += high8;
		memcpy(p, &val, 8);
	} while (delta != 0);
}

/* arm64e __DATA_CONST / __AUTH_CONST の SEC_RESERVE RAM 区画で、[rel_lo, rel_hi) に掛かる 64KB 粒を遅延コミット＆スライド */
static void a64_dc_ensure(struct shadow *s, uint32_t m, uint64_t rel_lo, uint64_t rel_hi)
{
	if (!s->a64 || !s->dc_on || !s->a64_dc_done || m >= s->dc.nmaps)
		return;
	const uint64_t sz = s->dc.maps[m].size;
	if (rel_lo >= sz)
		return;
	if (rel_hi > sz)
		rel_hi = sz;
	if (rel_hi <= rel_lo)
		rel_hi = rel_lo + 1;
	const uint64_t glo = rel_lo & ~(GRAN - 1);
	const uint64_t ghi = (rel_hi + GRAN - 1) & ~(GRAN - 1);
	const uint32_t g0 = (uint32_t)((s->dc.maps[m].foff + glo) >> YDK_SHADOW_GRAN_SHIFT);
	const uint32_t g1 = (uint32_t)((s->dc.maps[m].foff + ghi) >> YDK_SHADOW_GRAN_SHIFT);
	int need = 0;
	for (uint32_t g = g0; g < g1 && g < s->a64_dc_ngran; g++) {
		if (!((s->a64_dc_done[g >> 5] >> (g & 31)) & 1)) {
			need = 1;
			break;
		}
	}
	if (!need)
		return;
	AcquireSRWLockExclusive(&s->a64_dc_lock);
	const uint32_t f = s->dc.maps[m].file;
	const uint8_t *blob = s->a64_view[f] + s->dc.maps[m].slide_off;
	const uint64_t bsz = s->dc.maps[m].slide_size;
	for (uint32_t g = g0; g < g1 && g < s->a64_dc_ngran; g++) {
		LONG bit = (LONG)(1u << (g & 31));
		if (s->a64_dc_done[g >> 5] & bit)
			continue;
		const uint64_t dst_off = (uint64_t)g << YDK_SHADOW_GRAN_SHIFT;
		const uint64_t map_rel = dst_off - s->dc.maps[m].foff;
		uint8_t *dst = (uint8_t *)(uintptr_t)s->dc_view + dst_off;
		if (!VirtualAlloc(dst, GRAN, MEM_COMMIT, PAGE_READWRITE))
			continue;
		memcpy(dst, s->a64_view[f] + s->dc.maps[m].cache_off + map_rel, GRAN);
		const uint32_t p16_base = (uint32_t)((s->dc.maps[m].addr - s->a64_dc_orig[m] + map_rel) >> 14);
		for (uint32_t q = 0; q < 4; q++)
			a64_dc_slide_16k(dst + (uint64_t)q * 16384, blob, bsz, p16_base + q, s->slide);
		InterlockedOr(&s->a64_dc_done[g >> 5], bit);
	}
	ReleaseSRWLockExclusive(&s->a64_dc_lock);
}

static void a64_dc_prepare(struct shadow *s, int n)
{
	if (!a64_dc_on())
		return;
	struct dc_hdr *dh = &s->dc;
	memset(dh, 0, sizeof *dh);
	memcpy(dh->uuid, s->uuid, 16);
	dh->slide = s->slide;
	s->ndcheck = 0;
	uint64_t foff = 0;
	for (int g = 0; g < n; g++) {
		const uint8_t *v = s->a64_view[g];
		const uint64_t vsz = s->a64_vsize[g];
		uint32_t mo = 0, so = 0, sc = 0;
		memcpy(&mo, v + 16, 4);
		if (mo < 0x140 || vsz < 0x140)
			continue;
		memcpy(&so, v + 0x138, 4);
		memcpy(&sc, v + 0x13c, 4);
		for (uint32_t k = 0; k < sc && k < 64 && dh->nmaps < YDK_SHADOW_MAXMAPS; k++) {
			if ((uint64_t)so + (uint64_t)(k + 1) * 56 > vsz)
				break;
			uint64_t ms[7]; /* addr size fileoff slideoff slidesize flags (maxprot | initprot << 32) */
			memcpy(ms, v + so + (uint64_t)k * 56, 56);
			const uint32_t initp = (uint32_t)(ms[6] >> 32);
			if (!(ms[5] & 4) || !ms[4] || (initp & 2) || ms[3] + ms[4] > vsz || ms[4] < 24)
				continue;
			uint32_t ver = 0, psz = 0, cnt = 0;
			memcpy(&ver, v + ms[3], 4);
			memcpy(&psz, v + ms[3] + 4, 4);
			memcpy(&cnt, v + ms[3] + 8, 4);
			if (ver != 5 || psz != 16384 || 24ull + (uint64_t)cnt * 2 > ms[4])
				continue;
			const uint64_t lo = (ms[0] + GRAN - 1) & ~(GRAN - 1), hi = (ms[0] + ms[1]) & ~(GRAN - 1);
			if (hi < lo + GRAN || ((lo - ms[0]) & 0x3fffull) || ms[2] + (hi - ms[0]) > vsz)
				continue;
			const uint32_t i = dh->nmaps++;
			dh->maps[i].addr = lo;
			dh->maps[i].size = hi - lo;
			dh->maps[i].foff = foff;
			dh->maps[i].cache_off = ms[2] + (lo - ms[0]);
			dh->maps[i].slide_off = ms[3];
			dh->maps[i].slide_size = ms[4];
			dh->maps[i].file = (uint32_t)g;
			dh->maps[i].prot = YDK_PROT_READ;
			s->a64_dc_orig[i] = ms[0];
			foff += hi - lo;
			/* dc_verify の見本: rebase あり 1 枚 + なし 1 枚 (64KB 粒の中) */
			int got_rb = 0, got_nr = 0;
			const uint32_t p0 = (uint32_t)((lo - ms[0]) >> 14);
			const uint32_t p1 = (uint32_t)((hi - ms[0]) >> 14);
			for (uint32_t p = p0; p < p1 && p < cnt && (!got_rb || !got_nr) && s->ndcheck < YDK_SHADOW_MAXCHECK; p++) {
				uint16_t ent;
				memcpy(&ent, v + ms[3] + 24 + (uint64_t)p * 2, 2);
				if (ent == 0xffffu && !got_nr) {
					got_nr = 1;
					s->dcheck[s->ndcheck++] = ms[0] + ((uint64_t)p << 14);
				} else if (ent != 0xffffu && !got_rb) {
					got_rb = 1;
					s->dcheck[s->ndcheck++] = ms[0] + ((uint64_t)p << 14) + (ent & ~0xfffull);
				}
			}
		}
	}
	if (!dh->nmaps || !foff)
		return;
	HANDLE sec = CreateFileMappingA(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE | SEC_RESERVE, (DWORD)(foff >> 32), (DWORD)foff, NULL);
	const uint8_t *view = sec ? MapViewOfFile(sec, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, 0) : NULL;
	if (!view) {
		if (sec)
			CloseHandle(sec);
		return;
	}
	uint32_t ng = (uint32_t)(foff >> YDK_SHADOW_GRAN_SHIFT);
	s->a64_dc_done = calloc((ng + 31) / 32 + 1, sizeof(LONG));
	if (!s->a64_dc_done) {
		UnmapViewOfFile(view);
		CloseHandle(sec);
		return;
	}
	InitializeSRWLock(&s->a64_dc_lock);
	s->a64_dc_ngran = ng;
	s->dc_section = sec;
	s->dc_view = view;
	s->dc_view_size = foff;
	dh->total = foff;
	s->dc_on = 1;
	eprintf("ydkd-xnu: arm64e の __DATA_CONST の影 (v5 遅延スライド): mapping %u 個、%.1f MB 予約、見本 %u\n", dh->nmaps, (double)foff / 1048576.0, s->ndcheck);
}

/*
 * arm64e の影を開く: file ごとに section と ydkd-xnu の中の読むだけのビュー (shadow_same が比べる)。mapping は、読むだけで slide info の無いもの
 * (__TEXT、__LINKEDIT、読むだけの dylddata)。両端を 64KB の境まで削る (粒は番地にそろえる。file の中の位置は 4KB の境のまま)
 */
static DWORD WINAPI a64_build_thread(void *arg)
{
	struct shadow *s = arg;
	char paths[A64_MAXFILES][MAX_PATH];
	ULONGLONG t0 = GetTickCount64();
	const int n = a64_find(s->uuid, paths, A64_MAXFILES);
	int r = n > 0 && n <= A64_MAXFILES ? 0 : -1;
	struct shadow_hdr *h = &s->hdr;
	memset(h, 0, sizeof *h);
	memcpy(h->magic, SHADOW_MAGIC, 8);
	memcpy(h->uuid, s->uuid, 16);
	for (int g = 0; r == 0 && g < n; g++) {
		HANDLE f = CreateFileA(paths[g], GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, NULL, OPEN_EXISTING, 0, NULL);
		LARGE_INTEGER z = {0};
		HANDLE sec = f != INVALID_HANDLE_VALUE && GetFileSizeEx(f, &z) ? CreateFileMappingA(f, NULL, PAGE_READONLY, 0, 0, NULL) : NULL;
		const uint8_t *v = sec ? MapViewOfFile(sec, FILE_MAP_READ, 0, 0, 0) : NULL;
		if (f != INVALID_HANDLE_VALUE)
			CloseHandle(f);
		if (!v || memcmp(v, "dyld_v1", 7)) {
			r = -1;
			break;
		}
		s->a64_sec[g] = sec;
		s->a64_view[g] = v;
		s->a64_vsize[g] = (uint64_t)z.QuadPart;
		uint32_t mo, mc, so = 0, sc = 0;
		memcpy(&mo, v + 16, 4);
		memcpy(&mc, v + 20, 4);
		if (mo >= 0x140) {
			memcpy(&so, v + 0x138, 4);
			memcpy(&sc, v + 0x13c, 4);
		}
		for (uint32_t k = 0; k < mc && k < 64; k++) {
			uint64_t m[4];
			memcpy(m, v + mo + (uint64_t)k * 32, 32);
			const uint32_t maxp = (uint32_t)m[3], initp = (uint32_t)(m[3] >> 32);
			uint64_t slide_size = 0;
			if (so && k < sc)
				memcpy(&slide_size, v + so + (uint64_t)k * 56 + 32, 8);
			if ((maxp & 2) || slide_size)
				continue; /* 書ける所と、起動の時に中身が書き換わる所 (slide info) は影にしない */
			const uint64_t lo = (m[0] + GRAN - 1) & ~(GRAN - 1), hi = (m[0] + m[1]) & ~(GRAN - 1);
			if (hi < lo + GRAN || m[2] + (hi - m[0]) > (uint64_t)z.QuadPart)
				continue;
			if (h->nmaps == YDK_SHADOW_MAXMAPS)
				break;
			const uint32_t i = h->nmaps++;
			h->maps[i].addr = lo;
			h->maps[i].size = hi - lo;
			h->maps[i].foff = m[2] + (lo - m[0]); /* file の中の位置 */
			h->maps[i].cache_off = h->maps[i].foff;
			h->maps[i].file = (uint32_t)g;
			h->maps[i].prot = initp & 7;
		}
	}
	if (r == 0 && !h->nmaps)
		r = -1;
	if (r == 0) {
		a64_dc_prepare(s, n);
		make_desc(s);
	}
	if (r == 0 && a64_tbfix_k_on()) {
		const struct ydk_shadow_desc *d = &s->desc;
		uint32_t ntb = 0, patched = 0;
		uint32_t tb_file[TB_GRAN_MAX];
		uint64_t tb_foff[TB_GRAN_MAX];
		unsigned nf;
		const struct tb_fix *fix = tb_table(s->uuid, &nf); /* cache の版ごとの表 */
		for (size_t k = 0; k < nf && ntb < TB_GRAN_MAX; k++) {
			const uint64_t va = fix[k].va, ga = va & ~(GRAN - 1);
			uint32_t mi = UINT32_MAX, hi = UINT32_MAX;
			for (uint32_t i = 0; i < d->nmaps; i++)
				if (va >= d->maps[i].addr && va + fix[k].n * 4ull <= d->maps[i].addr + d->maps[i].size) {
					mi = i;
					break;
				}
			if (mi == UINT32_MAX)
				continue;
			for (uint32_t j = 0; j < h->nmaps; j++)
				if (h->maps[j].addr == d->maps[mi].addr) {
					hi = j;
					break;
				}
			if (hi == UINT32_MAX)
				continue;
			const uint32_t f = h->maps[hi].file;
			const uint64_t fo = h->maps[hi].foff + (va - h->maps[hi].addr);
			if (fo + fix[k].n * 4ull > s->a64_vsize[f] || memcmp(s->a64_view[f] + fo, fix[k].old, fix[k].n * 4))
				continue;
			uint32_t sl = 0;
			while (sl < ntb && s->a64_tb_addr[sl] != ga)
				sl++;
			if (sl == ntb) {
				s->a64_tb_addr[ntb] = ga;
				s->a64_tb_gran[ntb] = d->maps[mi].gbase + (uint32_t)((ga - d->maps[mi].addr) >> YDK_SHADOW_GRAN_SHIFT);
				tb_file[ntb] = f;
				tb_foff[ntb] = h->maps[hi].foff + (ga - h->maps[hi].addr);
				ntb++;
			}
		}
		if (ntb > 0) {
			const uint64_t sz = (uint64_t)ntb * GRAN;
			HANDLE sec = CreateFileMappingA(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, (DWORD)(sz >> 32), (DWORD)sz, NULL);
			uint8_t *v = sec ? MapViewOfFile(sec, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, 0) : NULL;
			if (v) {
				for (uint32_t sl = 0; sl < ntb; sl++)
					memcpy(v + (uint64_t)sl * GRAN, s->a64_view[tb_file[sl]] + tb_foff[sl], GRAN);
				for (size_t k = 0; k < nf; k++) {
					const uint64_t va = fix[k].va, ga = va & ~(GRAN - 1);
					for (uint32_t sl = 0; sl < ntb; sl++)
						if (s->a64_tb_addr[sl] == ga) {
							uint32_t *w = (uint32_t *)(void *)(v + (uint64_t)sl * GRAN + (va - ga));
							if (!memcmp(w, fix[k].old, fix[k].n * 4)) {
								for (uint32_t m = 0; m < fix[k].n; m++)
									if (fix[k].put[m] != fix[k].old[m])
										w[m] = fix[k].put[m];
								patched++;
							}
							break;
						}
				}
				s->a64_tb_sec = sec;
				s->a64_tb_view = v;
				MemoryBarrier();
				s->a64_tb_n = ntb;
				eprintf("ydkd-xnu: arm64e の影 TBFIX: %u か所 (%u 粒、%.1f KB) を RAM の写しで直した\n", patched, ntb, (double)sz / 1024.0);
			} else if (sec) {
				CloseHandle(sec);
			}
		}
	}
	s->build_ms = GetTickCount64() - t0;
	if (r == 0)
		eprintf("ydkd-xnu: arm64e の shared cache の影を使う: %s ほか %d 個 (%llu ms、mapping %u 個、粒 %u)\n", paths[0], n - 1,
			(unsigned long long)s->build_ms, s->desc.nmaps, s->desc.ngran);
	else
		eprintf("ydkd-xnu: arm64e の shared cache の影を使えない (file %d 個)\n", n);
	InterlockedExchange(&s->state, r == 0 ? 2 : -1);
	return 0;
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
	s->ngrp = n > 0 ? (n < 64 ? n : 64) : 0;
	memcpy(s->grp, grp, sizeof(uint32_t) * (size_t)s->ngrp);
	int sim_group = n > 0 && strstr(hostfs_file_win(grp[0]), "dyld_sim_shared_cache") != NULL;
	if (r == 0 && direct_on() && sim_group && direct_prepare(s, grp, n) == 0)
		snprintf(path, sizeof path, "%s (直の map)", hostdisk_path(0) ? hostdisk_path(0) : "");
	if (r == 0 && !sim_group && band_on()) {
		/* band: 影のファイルを作らない。arch 層が shadow_band で表を渡すまでは、全部の粒が埋まっていない (XNU のページで) */
		struct physmem_range pr[1];
		if (physmem_ram_ranges(pr, 1) >= 1 && pr[0].section) {
			s->band = 1;
			s->section = (HANDLE)pr[0].section;
			snprintf(path, sizeof path, "band (ゲストの物理メモリ)");
		} else {
			eprintf("ydkd-xnu: 共有キャッシュの band: 物理メモリのセクションが分からない。影のファイルで動く\n");
		}
	}
	if (r == 0 && !s->direct && !s->band) {
		s->hdr.complete = 1;
		reused = valid(path, &s->hdr);
		s->hdr.complete = 0;
		if (!reused) {
			clean_stale(path);
			/*
			 * 疎な影 (YDK_DSCFILL=sparse) でも、組の全部のファイルに写しがあれば写しから丸ごと作る (12-11、simshadow)。
			 * iPad のキャッシュはゲストが共有領域として貼らないので、dscfill (共有領域の vnode から読ませる) で埋まらない。
			 * 丸ごとの影は疎でないので、sparse_open が全部埋まっているとみなす
			 */
			/* シミュレーターのキャッシュの組だけ (macOS の組は前のとおり疎な影。OS の更新の後に 5〜6 GB を丸ごと作らない。advisor、12-11) */
			int all_copies = n > 0 && strstr(hostfs_file_win(grp[0]), "dyld_sim_shared_cache") != NULL;
			for (int k = 0; k < n; k++)
				all_copies &= hostfs_file_has_copy(grp[k]);
			int sparse = shadow_sparse_on() && !all_copies;
			eprintf("ydkd-xnu: 共有キャッシュの影を作る: %s (mapping %u 個、%.1f MB%s)\n", path, s->hdr.nmaps,
				(double)s->hdr.total / 1048576.0,
				sparse ? "、疎なファイル。中身はゲストが埋める" : shadow_sparse_on() ? "、写しがあるので写しから丸ごと" : "");
			r = sparse ? sparse_create(s, path) : build(s, grp, path);
			if (r == 0 && !sparse) {
				/*
				 * 丸ごと作った影に、前の影の「埋まった粒」の印を残さない (12-11: 印が残ると sparse_open がそれを読み、全部を
				 * 埋まっていない粒 (穴) とみなした)
				 */
				char fpath[MAX_PATH * 2 + 16];
				snprintf(fpath, sizeof fpath, "%s.filled", path);
				DeleteFileA(fpath);
			}
		}
	}
	if (r == 0 && !s->direct && !s->band)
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
		if (s->direct && s->sim_filled)
			direct_fill(s, grp);
		else if (s->band)
			; /* 埋まったかは arch 層の表 (shadow_filled) */
		else if (shadow_sparse_on() && s->sim_filled) {
			sparse_open(s, path); /* 書く口と、前の起動で埋めた粒の印 */
			/* シミュレーターのキャッシュの組で 1 粒も埋まっていなければ、イメージの中のファイルから埋める (上の image_fill) */
			uint32_t nf = 0;
			for (uint32_t w = 0; w < (s->desc.ngran + 31) / 32; w++)
				nf += (uint32_t)__builtin_popcount((uint32_t)s->sim_filled[w]);
			if (sim_group && nf == 0)
				image_fill(s, grp, n, path);
		}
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

/* 表の k 番目のページ (YDK_SHADOW_PAGEMAPS 個ずつ) を渡す形に写す */
static void desc_page(const struct ydk_shadow_desc *d, uint32_t k, struct ydk_shadow_page *p)
{
	const uint32_t at = k * YDK_SHADOW_PAGEMAPS;
	memset(p, 0, sizeof *p);
	memcpy(p->uuid, d->uuid, 16);
	p->ngran = d->ngran;
	p->nmaps = d->nmaps <= at ? 0 : d->nmaps - at < YDK_SHADOW_PAGEMAPS ? d->nmaps - at : YDK_SHADOW_PAGEMAPS;
	memcpy(p->maps, d->maps + (p->nmaps ? at : 0), p->nmaps * sizeof p->maps[0]);
	p->total = d->nmaps > YDK_SHADOW_PAGEMAPS ? d->nmaps : 0;
	p->ncheck = d->ncheck;
	memcpy(p->check, d->check, sizeof p->check);
}

int32_t shadow_open(const uint8_t *uuid, uint64_t slide, struct ydk_shadow_page *page, uint64_t *stats)
{
	if (!sh_enabled && !a64_on())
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
		const int x86 = sh_enabled && nsh < MAX_SHADOWS && hostfs_dsc_group(uuid, grp, 64) > 0;
		const int a64 = !x86 && a64_on() && nsh < MAX_SHADOWS && a64_find(uuid, NULL, 0) > 0;
		if (!x86 && !a64) {
			ReleaseSRWLockExclusive(&sh_lock);
			return -1; /* 表のそろった共有キャッシュでない (取り込み中のものは後でまた) */
		}
		memcpy(sh[i].uuid, uuid, 16);
		sh[i].slide = slide;
		sh[i].state = 1;
		sh[i].a64 = a64;
		nsh++;
		HANDLE th = CreateThread(NULL, 0, a64 ? a64_build_thread : build_thread, &sh[i], 0, NULL);
		if (th)
			CloseHandle(th);
		else
			sh[i].state = -1;
	}
	struct shadow *s = &sh[i];
	int32_t r = s->state == 2 ? i + 1 : s->state == 1 ? 0 : -1;
	if (r > 0) {
		const uint32_t k = (uintptr_t)stats < 16 ? (uint32_t)(uintptr_t)stats : 0; /* YDK_SHADOW_PAGE: 続きのページ */
		desc_page(&s->desc, k, page);
		if (stats && !k)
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
/*
 * band: 番地の物理番地 (band でない、まだ表が無いなら UINT64_MAX)。sec を聞かれたらそのセクションの中の位置を返す。view を聞かれたら
 * physmap (ydkd-xnu の中のゲストの物理メモリ) と物理番地を返す
 */
static uint64_t band_locate(struct shadow *s, uint64_t addr, uint32_t *prot, HANDLE *sec, const uint8_t **view, uint64_t *vsize)
{
	if (!s->band_gpa)
		return UINT64_MAX;
	for (uint32_t i = 0; i < s->desc.nmaps; i++) {
		const struct ydk_shadow_map *m = &s->desc.maps[i];
		if (addr < m->addr || addr >= m->addr + m->size || (m->flags & YDK_SHADOW_MAP_DC))
			continue;
		uint32_t g = m->gbase + (uint32_t)((addr - m->addr) >> YDK_SHADOW_GRAN_SHIFT);
		if (band_pc_is(s, g)) {
			/* 書き換えのある粒: RAM の写し (書き換え済み) */
			uint64_t o = ((uint64_t)(s->band_pc_slot[g] - 1) << YDK_SHADOW_GRAN_SHIFT) + ((addr - m->addr) & (GRAN - 1));
			if (prot)
				*prot = m->prot;
			if (view) {
				*view = s->band_pc_view;
				*vsize = (uint64_t)s->band_pc_slot[g] << YDK_SHADOW_GRAN_SHIFT;
			}
			if (sec)
				*sec = s->band_pc_sec;
			return o;
		}
		uint64_t gpa = g < s->band_ngran ? s->band_gpa[g] : 0;
		if (!gpa)
			return UINT64_MAX;
		uint64_t pa = gpa + ((addr - m->addr) & (GRAN - 1));
		if (prot)
			*prot = m->prot;
		if (view) {
			*view = (const uint8_t *)(uintptr_t)YDK_PHYSMAP_BASE;
			*vsize = physmem_size();
		}
		if (sec) {
			static struct physmem_range pr[1024];
			static int npr = -1;
			if (npr < 0)
				npr = physmem_ram_ranges(pr, 1024);
			for (int k = 0; k < npr; k++)
				if (pa >= pr[k].pa && pa < pr[k].pa + pr[k].size) {
					*sec = (HANDLE)pr[k].section;
					return pa - pr[k].pa;
				}
			return UINT64_MAX;
		}
		return pa;
	}
	return UINT64_MAX;
}

static uint64_t locate(struct shadow *s, uint64_t addr, uint32_t *prot, HANDLE *sec, const uint8_t **view, uint64_t *vsize)
{
	/*
	 * band: 本体の mapping は band で引く。__DATA_CONST (別のファイルの影) は下の dc の表で引く (12-11: 前は band で引けずに
	 * shadow_same が「違う」と答え、arch 層が __DATA_CONST の影を切って、その読みが全部 XNU まで来ていた)
	 */
	if (s->a64) { /* file ごとの section。ydkproc には読むだけで置く (実行は変換したコードがする) */
		if (s->a64_tb_n) {
			const uint64_t ga = addr & ~(GRAN - 1);
			for (uint32_t k = 0; k < s->a64_tb_n; k++)
				if (s->a64_tb_addr[k] == ga) {
					if (prot)
						*prot = YDK_PROT_READ;
					if (sec)
						*sec = s->a64_tb_sec;
					if (view)
						*view = s->a64_tb_view, *vsize = (uint64_t)s->a64_tb_n * GRAN;
					return (uint64_t)k * GRAN + (addr - ga);
				}
		}
		for (uint32_t i = 0; i < s->hdr.nmaps; i++)
			if (addr >= s->hdr.maps[i].addr && addr < s->hdr.maps[i].addr + s->hdr.maps[i].size) {
				const uint32_t f = s->hdr.maps[i].file;
				if (prot)
					*prot = s->hdr.maps[i].prot & ~(uint32_t)YDK_PROT_EXEC;
				if (sec)
					*sec = s->a64_sec[f];
				if (view)
					*view = s->a64_view[f], *vsize = s->a64_vsize[f];
				return s->hdr.maps[i].foff + (addr - s->hdr.maps[i].addr);
			}
		goto dc;
	}
	if (s->band) {
		uint64_t r = band_locate(s, addr, prot, sec, view, vsize);
		if (r != UINT64_MAX)
			return r;
		goto dc;
	}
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
dc:
	for (uint32_t i = 0; s->dc_on && i < s->dc.nmaps; i++) {
		if (addr >= s->dc.maps[i].addr && addr < s->dc.maps[i].addr + s->dc.maps[i].size) {
			if (s->a64)
				a64_dc_ensure(s, i, addr - s->dc.maps[i].addr, (addr - s->dc.maps[i].addr) + 1);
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

void shadow_prepare(int32_t sid, uint64_t addr, uint64_t size)
{
	struct shadow *s = get(sid);
	if (!s || !s->a64 || !s->dc_on || !size)
		return;
	for (uint32_t i = 0; i < s->dc.nmaps; i++) {
		if (addr >= s->dc.maps[i].addr && addr < s->dc.maps[i].addr + s->dc.maps[i].size) {
			a64_dc_ensure(s, i, addr - s->dc.maps[i].addr, (addr - s->dc.maps[i].addr) + size);
			return;
		}
	}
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

int shadow_is_a64(int32_t sid)
{
	struct shadow *s = get(sid);
	return s && s->a64;
}

HANDLE shadow_section(int32_t sid)
{
	struct shadow *s = get(sid);
	return s ? (s->a64 ? s->a64_sec[0] : s->section) : NULL;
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
			*g = SH_FILE_IDX(h->maps[i].file);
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

/* desc の mapping i の中身のファイル (hostfs の番号 = DSC_REF の番号) とその中の位置。band に入れないなら 0 */
static int desc_src(const struct shadow *s, uint32_t i, uint32_t *file, uint64_t *cache_off)
{
	const struct ydk_shadow_map *m = &s->desc.maps[i];
	if (m->flags & (YDK_SHADOW_MAP_DC | YDK_SHADOW_MAP_RAW))
		return 0;
	for (uint32_t j = 0; j < s->hdr.nmaps; j++)
		if (s->hdr.maps[j].addr == m->addr && SH_FILE_IDX(s->hdr.maps[j].file) < (uint32_t)s->ngrp) {
			*file = s->grp[SH_FILE_IDX(s->hdr.maps[j].file)];
			*cache_off = s->hdr.maps[j].cache_off;
			return 1;
		}
	return 0;
}

int32_t shadow_band(int32_t sid, uint64_t gpa, uint64_t valid, uint32_t ngran, uint64_t maps)
{
	struct shadow *s = get(sid);
	if (!s || !s->band || ngran != s->desc.ngran || !gpa || !valid || !maps)
		return -1;
	uint64_t *mo = (uint64_t *)(uintptr_t)maps;
	for (uint32_t i = 0; i < s->desc.nmaps; i++) {
		uint32_t f = 0;
		uint64_t co = 0;
		int ok = desc_src(s, i, &f, &co);
		mo[2 * i] = ok ? f : UINT64_MAX;
		mo[2 * i + 1] = ok ? co : 0;
	}
	if (!s->band_patch) {
		uint8_t *p = calloc(ngran + 1, 1);
		s->band_need = calloc(ngran + 1, sizeof(uint16_t));
		uint32_t np = 0;
		for (uint32_t i = 0; p && s->band_need && i < s->desc.nmaps; i++) {
			const struct ydk_shadow_map *m = &s->desc.maps[i];
			uint32_t f = 0;
			uint64_t co = 0;
			if (!desc_src(s, i, &f, &co))
				continue;
			for (uint32_t k = 0; k < (uint32_t)(m->size >> YDK_SHADOW_GRAN_SHIFT); k++) {
				uint64_t o = co + ((uint64_t)k << YDK_SHADOW_GRAN_SHIFT);
				if (!hostfs_has_patch(f, o, GRAN))
					continue;
				p[m->gbase + k] = 1;
				np++;
				/* 書き換えの要るページ (この粒をビューにするには、arch 層がそのページを書き換え済みにしている要がある) */
				for (uint32_t pg = 0; pg < 16; pg++)
					if (hostfs_has_patch(f, o + (uint64_t)pg * 4096, 4096))
						s->band_need[m->gbase + k] |= (uint16_t)(1u << pg);
			}
		}
		s->band_patch = p;
		eprintf("ydkd-xnu: 共有キャッシュの band: 粒 %u のうち書き換えのある粒 %u は XNU のページで\n", ngran, np);
	}
	if (!s->band_ord) {
		s->band_used = calloc((ngran + 31) / 32 + 1, sizeof(LONG));
		s->band_ord = calloc(ngran + 1, sizeof(uint32_t));
	}
	/* 書き換えのある粒の写しの置き場 (YDK_DSCBAND_PATCHCOPY=0 で使わない) */
	const char *pce = getenv("YDK_DSCBAND_PATCHCOPY");
	if (!s->band_pc_slot && s->band_patch && !(pce && *pce == '0')) {
		uint32_t np = 0;
		uint32_t *slot = calloc(ngran + 1, sizeof(uint32_t));
		for (uint32_t g = 0; slot && g < ngran; g++)
			if (s->band_patch[g])
				slot[g] = ++np;
		uint64_t sz = (uint64_t)np << YDK_SHADOW_GRAN_SHIFT;
		HANDLE sec = np ? CreateFileMappingA(INVALID_HANDLE_VALUE, NULL, PAGE_EXECUTE_READWRITE, (DWORD)(sz >> 32), (DWORD)sz, NULL) : NULL;
		uint8_t *v = sec ? MapViewOfFile(sec, FILE_MAP_WRITE | FILE_MAP_READ, 0, 0, 0) : NULL;
		if (v) {
			InitializeSRWLock(&s->band_pc_lock);
			s->band_pc_ready = calloc((ngran + 31) / 32 + 1, sizeof(LONG));
			s->band_pc_sec = sec;
			s->band_pc_view = v;
			MemoryBarrier();
			s->band_pc_slot = slot;
			eprintf("ydkd-xnu: 共有キャッシュの band: 書き換えのある粒 %u 個の写しの置き場 (%.0f MB、触った分だけ RAM)\n", np,
				(double)sz / 1048576.0);
		} else {
			free(slot);
			if (sec)
				CloseHandle(sec);
		}
	}
	/* valid の 3 つ目の ngran 個: 書き換えの要るページの印を arch 層に渡す (ydk_band_ready が穴の粒を置き直してよいかを見る) */
	if (s->band_need)
		memcpy((uint16_t *)(uintptr_t)valid + 2 * (size_t)ngran, s->band_need, (size_t)ngran * sizeof(uint16_t));
	s->band_valid = (const volatile uint16_t *)(uintptr_t)valid;
	s->band_ngran = ngran;
	MemoryBarrier();
	s->band_gpa = (const volatile uint64_t *)(uintptr_t)gpa;
	return 0;
}

/*
 * 書き換えのある粒 g の RAM の写しを作る (揃った band の 64KB を写し、ページごとに書き換えを当てる)。できていれば 1。
 * band のページの中には XNU が実行の時にもう書き換えたものもある (hostfs_page_patch は元の中身でないページには当てない)。
 * 書き換えの表に無い syscall の形 (-2) があれば作らない (穴のまま、XNU のページで)
 */
static int band_pc_make(struct shadow *s, uint32_t g)
{
	LONG bit = (LONG)(1u << (g & 31));
	if (s->band_pc_ready[g >> 5] & bit)
		return 1;
	uint32_t f = 0;
	uint64_t co = 0;
	int ok = 0;
	for (uint32_t i = 0; i < s->desc.nmaps && !ok; i++) {
		const struct ydk_shadow_map *m = &s->desc.maps[i];
		if (g < m->gbase || g >= m->gbase + (uint32_t)(m->size >> YDK_SHADOW_GRAN_SHIFT) || !desc_src(s, i, &f, &co))
			continue;
		co += (uint64_t)(g - m->gbase) << YDK_SHADOW_GRAN_SHIFT;
		ok = 1;
	}
	if (!ok)
		return 0;
	AcquireSRWLockExclusive(&s->band_pc_lock);
	int r = (s->band_pc_ready[g >> 5] & bit) != 0;
	if (!r) {
		uint8_t *dst = s->band_pc_view + ((uint64_t)(s->band_pc_slot[g] - 1) << YDK_SHADOW_GRAN_SHIFT);
		memcpy(dst, (const void *)(uintptr_t)(YDK_PHYSMAP_BASE + s->band_gpa[g]), GRAN);
		uint64_t fsize = hostfs_file_size(f);
		int bad = 0;
		for (uint32_t p = 0; p < 16; p++)
			bad |= hostfs_page_patch((uint64_t)(uintptr_t)(dst + (uint64_t)p * 4096), co + (uint64_t)p * 4096, fsize) == -2;
		if (!bad) {
			InterlockedOr(&s->band_pc_ready[g >> 5], bit);
			r = 1;
		}
	}
	ReleaseSRWLockExclusive(&s->band_pc_lock);
	return r;
}

/* 粒 g が書き換えのある粒の RAM の写しでビューにするものか */
static int band_pc_is(const struct shadow *s, uint32_t g)
{
	return s->band_pc_slot && g < s->band_ngran && s->band_pc_slot[g] && (s->band_pc_ready[g >> 5] & (LONG)(1u << (g & 31)));
}

int shadow_band_why(int32_t sid, uint32_t g)
{
	struct shadow *s = get(sid);
	if (!s || !s->band)
		return 0;
	if (!s->band_gpa || g >= s->band_ngran)
		return 2;
	if (s->band_patch && s->band_patch[g])
		return 1;
	if (!s->band_gpa[g])
		return 3;
	return s->band_valid[g] == 0xffff ? 5 : 4;
}

int shadow_is_band(int32_t sid)
{
	struct shadow *s = get(sid);
	return s && s->band;
}

int shadow_band_ready(int32_t sid)
{
	struct shadow *s = get(sid);
	return s && s->band && s->band_gpa != NULL;
}

/* 前の起動で揃った粒の並び (blob dscband-<UUID>.order。shadow_finish が書く)。数を返し、*out は呼び手が free */
static void band_order_name(const struct shadow *s, char *nm, size_t n)
{
	char u[33];
	hex16(u, s->uuid);
	u[16] = 0; /* blob の名前は 32 文字まで (hostfs.c の blob_path) */
	snprintf(nm, n, "dscband-%s.order", u);
}

size_t shadow_band_order(int32_t sid, uint32_t **out)
{
	struct shadow *s = get(sid);
	*out = NULL;
	if (!s || !s->band)
		return 0;
	char nm[96];
	band_order_name(s, nm, sizeof nm);
	size_t cap = (size_t)s->desc.ngran * 4;
	uint32_t *g = malloc(cap + 4);
	int64_t r = g ? hostfs_blob_get(nm, g, cap) : -1;
	if (r <= 0) {
		free(g);
		return 0;
	}
	*out = g;
	return (size_t)r / 4;
}

/* uproc.c から: 粒 [g0, g0 + n) をこの process で使った (ビューに置いた、4KB で置いた)。システムで初めてなら順に覚える */
void shadow_band_use(int32_t sid, uint32_t g0, uint32_t n)
{
	struct shadow *s = get(sid);
	if (!s || !s->band || !s->band_used || !s->band_ord)
		return;
	for (uint32_t g = g0; g < g0 + n && g < s->band_ngran; g++) {
		LONG bit = (LONG)(1u << (g & 31));
		if (s->band_used[g >> 5] & bit)
			continue;
		if (InterlockedOr(&s->band_used[g >> 5], bit) & bit)
			continue;
		LONG i = InterlockedIncrement(&s->band_nord) - 1;
		if ((uint32_t)i < s->band_ngran)
			s->band_ord[i] = g;
	}
}

static void band_order_save(struct shadow *s)
{
	if (!s->band || !s->band_gpa || !s->band_valid)
		return;
	uint32_t *g = malloc((size_t)s->band_ngran * 4 + 4);
	uint8_t *seen = calloc(s->band_ngran + 1, 1);
	size_t n = 0;
	/*
	 * 初めて使った順に、使った粒を全部 (揃っていなくても、書き換えがあっても) 先に並べ、使った順に入らなかった揃った粒を後ろに足す。
	 * 前は揃った粒だけで、揃わなかった粒をいつまでも読ませず、その粒が起動の間ずっと揃わなかった (201256)
	 */
	uint32_t nord = s->band_ord ? (uint32_t)s->band_nord : 0;
	for (uint32_t k = 0; g && seen && k < nord && k < s->band_ngran; k++) {
		uint32_t i = s->band_ord[k];
		if (i < s->band_ngran && !seen[i]) {
			g[n++] = i;
			seen[i] = 1;
		}
	}
	for (uint32_t i = 0; g && seen && i < s->band_ngran; i++)
		if (!seen[i] && s->band_gpa[i] && s->band_valid[i] == 0xffff) {
			g[n++] = i;
			seen[i] = 1;
		}
	/*
	 * 前の一覧の残りを後ろに足す (12-11: 前の 1 回の起動の分だけにすると、シミュレーターを使わなかった起動の次では、その分が抜けて
	 * iPad の起動が 29.8 → 36.5 秒になった。影のファイルはすべての起動の分を足し合わせて持っていた)。band の置き場 (3 GB = 4.8 万粒) まで
	 */
	uint32_t *prev = NULL;
	size_t np = g && seen ? shadow_band_order((int32_t)(s - sh) + 1, &prev) : 0;
	const size_t cap = 48000;
	for (size_t k = 0; k < np && n < cap; k++)
		if (prev[k] < s->band_ngran && !seen[prev[k]]) {
			g[n++] = prev[k];
			seen[prev[k]] = 1;
		}
	free(prev);
	free(seen);
	if (n > cap)
		n = cap;
	char nm[96];
	band_order_name(s, nm, sizeof nm);
	if (g && n && hostfs_blob_put(nm, g, n * 4) == 0)
		eprintf("ydkd-xnu: 共有キャッシュの band: 揃った粒 %zu 個 (%.1f MB) を次の起動のために残した\n", n, (double)n * 64.0 / 1024.0);
	free(g);
}

int shadow_break(int32_t sid, uint32_t g)
{
	struct shadow *s = get(sid);
	if (s && s->a64 && s->a64_tb_n && g > 0) {
		for (uint32_t k = 0; k < s->a64_tb_n; k++)
			if (s->a64_tb_gran[k] == g || s->a64_tb_gran[k] == g - 1)
				return 1;
		return 0;
	}
	if (!s || !s->band || !s->band_gpa || g == 0 || g >= s->band_ngran)
		return 0;
	/* 書き換えのある粒の写しは別のセクションなので、その前後でビューを分ける */
	if (band_pc_is(s, g) || band_pc_is(s, g - 1))
		return 1;
	return s->band_gpa[g] != s->band_gpa[g - 1] + GRAN;
}

int shadow_filled(int32_t sid, uint32_t g)
{
	struct shadow *s = get(sid);
	if (s && s->band) {
		if (!s->band_gpa || g >= s->band_ngran || !s->band_gpa[g] || s->band_valid[g] != 0xffff)
			return 0;
		if (s->band_patch && s->band_patch[g] && s->band_pc_slot)
			return band_pc_make(s, g); /* 書き換えのある粒: RAM の写しに書き換えを当ててビューにする */
		if (s->band_patch && s->band_patch[g]) {
			/* 書き換えのある粒: 書き換えの要るページが全部、arch 層で書き換え済み (valid の後ろの ngran 個の印) ならビューにする */
			uint16_t need = s->band_need ? s->band_need[g] : 0xffff;
			return need && (s->band_valid[s->band_ngran + g] & need) == need;
		}
		return 1;
	}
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
	if (!s || !s->sim_wanted || s->direct || shadow_filled(sid, g))
		return 0;
	/* band: 表が来る前は頼まない。書き換えのある粒は、RAM の写しを使う時だけ頼む (それ以外は読ませてもビューにしない) */
	if (s->band && (!s->band_gpa || g >= s->band_ngran || (s->band_patch && s->band_patch[g] && !s->band_pc_slot)))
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
	if (s && s->sim_filled && !s->direct && !s->band)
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
