/*
 * SPDX-License-Identifier: MIT
 *
 * ydkd-xnu: ホストのファイルを裏に持つ ramfs のファイル (hostfs.h)。internal/design/x1-plan.md の「X3」と「2: %gs の
 * トランポリン」。
 *
 * 読むたびに Windows のファイルから読み、ファイルごとの「パッチ」(ファイルの中の位置と、置き換えるバイト列) を重ねて
 * 返す。パッチは 3 種類:
 * - syscall 命令 (0F 05) を int3; nop (CC 90) に (ydkproc / デバッガーの口が syscall として扱う)
 * - %gs を使う命令を jmp rel32 にし、命令の外の 0 の塊 (image の間の詰め物など) にトランポリンを置く。トランポリンは
 *   TEB の ArbitraryUserPointer (%gs:0x28) からスレッドの TSD の基点を読み、元の命令の operand をそこからの番地にして
 *   実行し、命令の次へ jmp で戻る
 * - 5 バイトより短い %gs の命令などは、先頭の 0x65 を int3 に (カーネルの user_ydk.c が真似る)
 * - sidt (0F 01 /1) を jmp rel32 にし、トランポリンが operand に本物の XNU の形の値 (IDT の大きさ 0x1000 + CPU の番号。
 *   CPU は 0) を即値の mov で書く (gstramp.h の sidt_plan)。libdispatch などは下 12 ビットを CPU の番号として使い、
 *   Windows の IDT の 0xfff のままでは CPU ごとの領域の外を読んで落ちる。5 バイトより短い sidt は後ろの命令を
 *   トランポリンに写して 5 バイトにする。できないもの (jump table の中を除く) は先頭の 0x0F を int3 にし、カーネルの
 *   user_ydk.c が真似る
 *
 * 命令の境は x86dec の線形スイープで決め、LC_FUNCTION_STARTS の関数の先頭ごとにやり直す (jump table などのデータの
 * 後ろでずれたデコードを、次の関数まで持ち越さない。x1-plan.md の段取りの 3)。%gs の候補は、関数の中の jump table
 * (table_hint) に入るものと、TSD を読み書きする形 (gstramp.h の gs_tsd_shaped) でないものを書き換えない (どちらも
 * 段取り 3 の監査で屑と分かった。exp/e10-gs-scan/gsaudit.c)。
 */
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include "../core/core.h"
#include "../core/x86dec.h"
#include "hostfs.h"
#include "physmem.h"
#include "gstramp.h"
#include "gsabs.h"
#include "perf.h"
#include "ushared.h"
#include "elog.h"
#include "uproc.h"
#include "../xnu-arch/include/ydk_xnu/window.h"
#include <intrin.h>

#define SYS_B8 ((size_t)1 << 62) /* dec_list の sys の印 */
/* dec_list の sys の印: 直前の 2 命令が mov $imm32,%eax と mov %rcx,%r10 (順はどちらでも) で、syscall と合わせて 10 バイト */
#define SYS_W10 ((size_t)1 << 61)
#define SYS_FLAGS (SYS_B8 | SYS_W10)

#define MH_MAGIC_64 0xfeedfacfu
#define FAT_MAGIC_BE 0xbebafecau /* cafebabe を little endian で読んだ値 */
#define CPU_TYPE_X86_64 0x01000007u
#define LC_SEGMENT_64 0x19u
#define LC_FUNCTION_STARTS 0x26u
#define S_ATTR_PURE_INSTRUCTIONS 0x80000000u
#define S_ATTR_SOME_INSTRUCTIONS 0x00000400u

/*
 * スレッドの TSD の基点を置く TEB の欄: TlsSlots[63] (ydkproc が起動の直後に TlsAlloc で予約する)。x1-plan.md の
 * 「レビューの反映」の P1-6 (ArbitraryUserPointer は DLL の読み込みで書き換わるので使わない)
 */
/*
 * パッチを作る処理の版 (保存するファイルの名前に入れる。作り方を変えたら上げる。6: 関数の先頭でスイープをやり直す。
 * 7: SSE の mov (gstramp.c) を書き換える。8: %gs は jump table の中と TSD の形でないものを書き換えない。
 * 9: 段取り 3 と 4 を合わせた (SSE の形は 4 の広い表)。10: syscall のトランポリン (速い経路)。12: sidt のトランポリン。
 * 13: 置き場所が足りない %gs は形に依らず int3 (ydkproc の VEH が真似る)
 */
#define GEN_VERSION 13

/*
 * %gs のトランポリンを作るか。既定は作る (YDK_GS_TRAMP=0 で作らない。x1-plan.md の段取りの 5)。ホストが TEB の
 * TlsSlots[63] に TSD の基点を書く (ydkproc と uproc.c)
 */
static int gs_enabled(void)
{
	static int v = -1;
	if (v < 0) {
		const char *e = getenv("YDK_GS_TRAMP");
		v = !(e && *e == '0');
	}
	return v;
}

/*
 * syscall のトランポリン (速い経路) を作るか。既定は作る (YDK_SYS_TRAMP=0 で作らず、すべて int3; nop)。TEB に TSD を
 * 写す形 (YDK_TSD_MIRROR=1) では、トラップのたびの突き合わせを飛ばすので作らない。internal/design/x1-plan.md の
 * 「syscall の速い経路」
 */
static int sys_enabled(void)
{
	static int v = -1;
	if (v < 0) {
		const char *e = getenv("YDK_SYS_TRAMP"), *m = getenv("YDK_TSD_MIRROR");
		v = !(e && *e == '0') && !(m && *m == '1');
	}
	return v;
}

/*
 * sidt のトランポリンを作るか。既定は作る (YDK_SIDT_TRAMP=0 で作らず、すべて int3。internal/design/x1-plan.md の「sidt の
 * トランポリン」)
 */
static int sidt_enabled(void)
{
	static int v = -1;
	if (v < 0) {
		const char *e = getenv("YDK_SIDT_TRAMP");
		v = !(e && *e == '0');
	}
	return v;
}

/*
 * 5 バイトより短い %gs の命令 (今は int3 にしてカーネルが真似る) を、隣の命令 1 つか 2 つと一緒にトランポリンへ移して
 * jmp rel32 にするか (YDK_GS_MOVE=1。共有キャッシュだけ。internal/todo/decisions-2026-12-04.md の「打つ時の引っかかり」:
 * AttributeGraph の mov %rdx,%gs:(%rcx) などが 1 字あたり十数回 int3 になり、1 回 0.3〜65 ms)。表の名前に gm1 が付く
 */
static int gsmove_enabled(void)
{
	static int v = -1;
	if (v < 0) {
		const char *e = getenv("YDK_GS_MOVE");
		v = e && *e == '1';
	}
	return v;
}

/*
 * 調べの記録 (環境変数 YDK_HOSTFS_DUMP=<名前>。exp/e10-gs-scan/gsaudit.c が読む): すべての判断 (syscall と %gs の
 * 候補ごと) と命令のセクションを <名前>.txt に、セクションごとのスイープの区切り (セクションの先頭からの位置、u32) を
 * <名前>.rng に書く。記録するときは共有キャッシュのパッチの表を読まず、書かない。YDK_HOSTFS_NOFS=1 は関数の先頭での
 * やり直しをやめる (前と比べるため。記録するときだけ効く)
 */
static FILE *dump_txt, *dump_rng;

static int dumping(void)
{
	static int v = -1;
	if (v < 0) {
		const char *e = getenv("YDK_HOSTFS_DUMP");
		v = 0;
		if (e && *e) {
			char path[MAX_PATH * 2];
			snprintf(path, sizeof path, "%s.txt", e);
			dump_txt = fopen(path, "w");
			snprintf(path, sizeof path, "%s.rng", e);
			dump_rng = fopen(path, "wb");
			v = dump_txt && dump_rng;
			if (!v)
				core_log("hostfs: 調べの記録を書けない: %s", e);
		}
	}
	return v;
}

static int fstarts_enabled(void)
{
	static int v = -1; /* 関数の先頭ごとに呼ぶので、環境変数は 1 度だけ見る */
	if (v < 0) {
		const char *e = getenv("YDK_HOSTFS_NOFS");
		v = !(dumping() && e && *e == '1');
	}
	return v;
}

struct hpatch {
	uint64_t off;
	uint32_t len, blob;
};

#define MAX_PATCH_LEN 64 /* パッチ 1 つの長さの最大 (hostfs_read が前から掛かるパッチを探す幅) */

/* トランポリンを置ける 0 の塊 (ファイルの中の位置。[off, end) のうち cur から先が空き) */
struct gap {
	uint64_t off, end, cur;
};

/* ファイルの中の範囲と、その元の中身 (共有キャッシュの組のヘッダーなど。hostfs_read が覚え、写しの無い起動で答える) */
struct hrange {
	uint64_t off, len;
	uint8_t *p;
};

struct hfile {
	char *guest;
	char *win;
	HANDLE h;
	uint64_t size;
	struct hpatch *pt; /* 位置の昇順、重ならない */
	size_t npt, ptcap;
	uint8_t *blob;
	size_t blen, bcap;
	struct gap *gaps; /* 位置の昇順 */
	size_t ngaps, gcap, gcur;
	uint8_t gsabs;      /* 1: 置き場所が足りない %gs を低い番地の置き場で受けてよい (gsabs.h。単体の Mach-O だけ) */
	uint32_t gsabs_used; /* そうしたサイトの数 (表の頭に gsabs.bin の世代を書く) */
	uint32_t gsabs_could; /* 置き場を使わずに int3 にした、7 バイト以上でページの中に収まるサイト (モードを切って作った表の印) */
	uint8_t gsabs_allow; /* 1: 取り込みのファイル (rt_scan_file)。表にして page_patch が物理ページを覚えるので、置き場を使ってよい */
	/*
	 * 共有キャッシュの組のファイルの、hostfs_read で読んだ範囲の元の中身 (12-06、写しを消す段)。写しのある起動で覚えて見出しのファイル
	 * (.ydkdsch) に書き、写しの無い起動ではそこから読んで答える (h は INVALID_HANDLE_VALUE)。dsc_rec: 写しのある組のファイル (覚える)
	 */
	struct hrange *rg;
	size_t nrg, rgcap;
	uint8_t dsc_rec;
};

#define MAX_HFILES 32768
static struct hfile files[MAX_HFILES];
static struct ydk_hfile table[MAX_HFILES];
static uint32_t nfiles;

/*
 * メモリに持ったファイル (取り込みの途中。12-06、todo の firstfast): 送られた中身をディスクに書かずに調べるため、hfile の h に
 * 「下 2 ビットが 2 の値」としてこの箱の番地を入れる (本物のハンドルは 4 の倍数、INVALID_HANDLE_VALUE は下 2 ビットが 3)
 */
struct memfile {
	uint8_t *p;
	uint64_t size;
};
static struct memfile *memfile_of(HANDLE h)
{
	return ((uintptr_t)h & 3) == 2 ? (struct memfile *)((uintptr_t)h & ~(uintptr_t)3) : NULL;
}
static HANDLE memfile_handle(struct memfile *m)
{
	return (HANDLE)((uintptr_t)m | 2);
}
/* hfile の h を閉じる (メモリのファイルなら中身を返す) */
static void hclose(HANDLE h)
{
	struct memfile *m = memfile_of(h);
	if (m) {
		VirtualFree(m->p, 0, MEM_RELEASE);
		free(m);
	} else if (h != INVALID_HANDLE_VALUE) {
		CloseHandle(h);
	}
}

static int read_at(HANDLE h, uint64_t off, void *buf, uint64_t len, uint64_t *got)
{
	struct memfile *m = memfile_of(h);
	if (m) {
		uint64_t n = off >= m->size ? 0 : (m->size - off < len ? m->size - off : len);
		if (n)
			memcpy(buf, m->p + off, n);
		*got = n;
		return 0;
	}
	uint8_t *p = buf;
	uint64_t done = 0;
	while (done < len) {
		OVERLAPPED ov = {0};
		ov.Offset = (DWORD)(off + done);
		ov.OffsetHigh = (DWORD)((off + done) >> 32);
		DWORD want = (DWORD)(len - done > 0x40000000 ? 0x40000000 : len - done), n = 0;
		if (!ReadFile(h, p + done, want, &n, &ov)) {
			if (GetLastError() == ERROR_HANDLE_EOF)
				break;
			return -1;
		}
		if (n == 0)
			break;
		done += n;
	}
	*got = done;
	return 0;
}

static void *grow(void *p, size_t *cap, size_t need, size_t elem)
{
	if (need <= *cap)
		return p;
	size_t c = *cap ? *cap : 64;
	while (c < need)
		c *= 2;
	void *n = realloc(p, c * elem);
	if (n)
		*cap = c;
	return n;
}

static int patch_add(struct hfile *f, uint64_t off, const uint8_t *bytes, uint32_t len)
{
	struct hpatch *pt = grow(f->pt, &f->ptcap, f->npt + 1, sizeof *pt);
	if (!pt)
		return -1;
	f->pt = pt;
	uint8_t *b = grow(f->blob, &f->bcap, f->blen + len, 1);
	if (!b)
		return -1;
	f->blob = b;
	memcpy(f->blob + f->blen, bytes, len);
	f->pt[f->npt++] = (struct hpatch){off, len, (uint32_t)f->blen};
	f->blen += len;
	return 0;
}

static int cmp_patch(const void *a, const void *b)
{
	uint64_t x = ((const struct hpatch *)a)->off, y = ((const struct hpatch *)b)->off;
	return x < y ? -1 : x > y;
}

static int gap_add(struct hfile *f, uint64_t off, uint64_t end)
{
	struct gap *g = grow(f->gaps, &f->gcap, f->ngaps + 1, sizeof *g);
	if (!g)
		return -1;
	f->gaps = g;
	f->gaps[f->ngaps++] = (struct gap){off, end, off};
	return 0;
}

static int cmp_gap(const void *a, const void *b)
{
	uint64_t x = ((const struct gap *)a)->off, y = ((const struct gap *)b)->off;
	return x < y ? -1 : x > y;
}

/* p[0..n) (ファイルの中の位置 base) の、32 バイト以上の 0 の塊を、両端 8 バイトずつ残して空きにする */
static int gaps_from(struct hfile *f, const uint8_t *p, size_t n, uint64_t base)
{
	size_t i = 0;
	while (i < n) {
		if (p[i]) {
			i++;
			continue;
		}
		size_t j = i;
		while (j < n && !p[j])
			j++;
		if (j - i >= 32 && gap_add(f, base + i + 8, base + j - 8) < 0)
			return -1;
		i = j;
	}
	return 0;
}

/* len バイトのトランポリンの置き場所 (ファイルの中の位置)。[lo, hi) の中から。無ければ UINT64_MAX */
static uint64_t gap_alloc(struct hfile *f, uint32_t len, uint64_t lo, uint64_t hi)
{
	for (size_t i = f->gcur; i < f->ngaps; i++) {
		struct gap *g = &f->gaps[i];
		if (g->off < lo || g->end > hi)
			continue;
		if (g->end - g->cur >= len) {
			uint64_t at = g->cur;
			g->cur += len;
			return at;
		}
		if (i == f->gcur && g->end - g->cur < 16)
			f->gcur++; /* ほぼ埋まった */
	}
	return UINT64_MAX;
}

/* --- 統計 --- */

struct scan_stats {
	size_t sites, skipped, undecodable, rejected, strong_only;              /* syscall */
	size_t sys_tramp, sys_int3, sys_nospace, sys_branch; /* トランポリン、int3 (形が違う)、置き場所が無い、分岐の行き先 */
	size_t sys_abs; /* 置き場所が無く、低い番地の置き場で受ける (sys_tramp の内数。sys_nospace には数えない) */
	size_t gs, gs_compact, gs_generic, gs_int3, gs_unsupported; /* %gs */
	size_t gs_nospace, gs_table, gs_shape; /* jump table の中、TSD の形でない (書き換えない) */
	size_t gs_abs; /* 置き場所が足りず、低い番地の置き場で受ける (gsabs.h。gs_nospace の内数) */
	/* YDK_GS_MOVE: 短い命令を後ろ / 前の命令ごと移した、試して int3 のままにした訳 (写せない、分岐の行き先、重なる、置き場所) */
	size_t gm_post, gm_pre, gm_form, gm_absorb, gm_branch, gm_overlap, gm_nospace; /* gm_form: 8 バイトの mov でない */
	size_t sidt, sidt_table; /* sidt (int3 にした、jump table の中なので書き換えない) */
	/* sidt のトランポリンと、int3 にした訳 (形、スタックの形でない、後ろを写せない、分岐の行き先、ほかのパッチと重なる、置き場所が無い) */
	size_t sidt_tramp, sidt_form, sidt_shape, sidt_absorb, sidt_branch, sidt_overlap, sidt_nospace;
	size_t fs_images, fs_none, fs_starts, fs_in_sect, fs_bad; /* 関数の先頭 (LC_FUNCTION_STARTS) */
};

/* --- 関数の先頭 (LC_FUNCTION_STARTS) --- */

struct fstarts {
	uint64_t *va; /* 番地の昇順 (差は 0 でないので、同じ番地は無い) */
	size_t n, cap;
};

/* d[0..len) (ULEB128 の差の列、0 で終わる。最初の差は __TEXT の vmaddr から) を番地の列にする */
static int fstarts_decode(const uint8_t *d, size_t len, uint64_t text_va, struct fstarts *fs)
{
	fs->n = 0;
	uint64_t a = text_va;
	size_t i = 0;
	while (i < len) {
		uint64_t v = 0;
		int sh = 0;
		uint8_t b;
		do {
			if (i >= len)
				return 0; /* 途中で切れている: そこまでを使う */
			b = d[i++];
			if (sh < 64)
				v |= (uint64_t)(b & 0x7f) << sh;
			sh += 7;
		} while (b & 0x80);
		if (v == 0)
			break;
		a += v;
		uint64_t *nv = grow(fs->va, &fs->cap, fs->n + 1, sizeof *nv);
		if (!nv)
			return -1;
		fs->va = nv;
		fs->va[fs->n++] = a;
	}
	return 0;
}

static int fs_bad_logged;

/*
 * 確かめ: 最初の関数の先頭は __text の先頭 (text_sect) に来るはず。共有キャッシュでは __text の先頭に 0 の詰め物が
 * あり、その後ろになる image がある (265 個) ので、間が 0 だけなら合っているとする。z[0..zn) は __text の先頭からのバイト
 */
static void fstarts_check(const char *name, const struct fstarts *fs, uint64_t text_sect, const uint8_t *z, size_t zn,
			  struct scan_stats *st)
{
	st->fs_images++;
	st->fs_starts += fs->n;
	if (!fs->n || text_sect == UINT64_MAX)
		return;
	uint64_t first = fs->va[0];
	int ok = first == text_sect;
	if (first > text_sect && first - text_sect <= zn) {
		ok = 1;
		for (size_t i = 0; i < first - text_sect; i++)
			ok &= !z[i];
	}
	if (!ok) {
		st->fs_bad++;
		if (fs_bad_logged++ < 8)
			core_log("hostfs:   最初の関数の先頭が __text の先頭と合わない: %s __text %#llx、関数 %#llx", name,
				 (unsigned long long)text_sect, (unsigned long long)first);
	}
}

/*
 * --- syscall 命令を決める ---
 *
 * 線形スイープ (x86dec) だけでは足りない (Apple の共有キャッシュで確かめた): 間接の jmp の後ろのデータ (jump table など) を
 * 命令と読んで 0F 05 を見つけ (書き換えるとデータが壊れる)、デコードのずれた後ろの本物の syscall の口を見落とす
 * (書き換えないと NT の syscall が走る)。そこで次のどちらかを書き換える:
 * - デコーダーが命令の境に見つけ、直前 16 バイトに番号を入れる命令がある (mov %rcx,%r10 か、mov $imm32,%eax / %rax で
 *   imm32 の上の 1 バイトが 0〜4 = Darwin の syscall の種類)
 * - デコーダーと関係なく、強い並び: 49 89 ca 0f 05 (mov %rcx,%r10; syscall)、49 89 ca b8 imm32 0f 05 (imm32 の上の
 *   1 バイトが 0〜4)。b8 imm32 0f 05 だけでは弱い (add $imm32 の即値の中などに現れた)
 */
static int setup_near(const uint8_t *p, size_t o)
{
	if (o >= 3 && p[o - 3] == 0x49 && p[o - 2] == 0x89 && p[o - 1] == 0xca)
		return 1;
	size_t lo = o >= 16 ? o - 16 : 0;
	for (size_t j = lo; j + 5 <= o; j++) {
		if (p[j] == 0xb8 && p[j + 4] <= 4)
			return 1;
		if (j + 7 <= o && p[j] == 0x48 && p[j + 1] == 0xc7 && p[j + 2] == 0xc0 && p[j + 6] <= 4)
			return 1;
	}
	return 0;
}

static int strong_syscall(const uint8_t *p, size_t o)
{
	if (o >= 3 && p[o - 3] == 0x49 && p[o - 2] == 0x89 && p[o - 1] == 0xca)
		return 1;
	if (o >= 8 && p[o - 8] == 0x49 && p[o - 7] == 0x89 && p[o - 6] == 0xca && p[o - 5] == 0xb8 && p[o - 1] <= 4)
		return 1;
	return 0;
}

static void put_rel32(uint8_t *at, uint64_t from_end, uint64_t to)
{
	int32_t r = (int32_t)(int64_t)(to - from_end);
	memcpy(at, &r, 4);
}

/*
 * --- 低い番地の置き場 (gsabs.h。環境変数 YDK_GS_ABS=1) ---
 * 区画 (ページファイル裏、SEC_COMMIT) は欄 (GSABS_TPTR から) とトランポリン (GSABS_TRAMP から) をこの順に持ち、ydkd-xnu は
 * 書けるビューを持つ。ydkproc には uproc.c が同じ番地に写す。サイトの id は取り込みの時に足すだけ (rt_add_lock の中で
 * 1 つずつ)。gsabs.bin: 頭 (印、世代、数) の後に、id ごとに命令の長さ 1 バイトとトランポリン GSABS_SLOT バイト
 */
struct gsabs_head {
	char magic[8];
	uint32_t gen, n;
};
#define GSABS_MAGIC "YDKGSAB1"
static int gsabs_mode = -1;
static volatile LONG64 gsabs_by_note, gsabs_by_scan; /* サイトを覚えから引いたページ、なめて見つけたページ */
static SRWLOCK gsabs_lock = SRWLOCK_INIT; /* id を足す (gsabs_new) と gsabs.bin に書く (gsabs_save)。取り込みは並べて走る */
static HANDLE gsabs_sec;
static uint8_t *gsabs_view; /* 区画の書けるビュー (欄が頭、トランポリンが GSABS_TRAMP - GSABS_TPTR から) */
static uint32_t gsabs_n, gsabs_saved, gsabs_gen;
static uint8_t *gsabs_len; /* id ごとの命令の長さ (GSABS_MAX バイト) */
static char *gsabs_path;

static int gsabs_on(void)
{
	return gsabs_mode > 0 && gsabs_view != NULL;
}

int hostfs_gsabs_on(void)
{
	return gsabs_on();
}

void *hostfs_gsabs_section(void)
{
	return gsabs_on() ? gsabs_sec : NULL;
}

/* id の欄とトランポリンを区画に書く (slot は GSABS_SLOT バイト) */
static void gsabs_put(uint32_t id, const uint8_t *slot)
{
	uint64_t tr = GSABS_TRAMP + (uint64_t)GSABS_SLOT * id;
	memcpy(gsabs_view + (tr - GSABS_TPTR), slot, GSABS_SLOT);
	memcpy(gsabs_view + 8ull * id, &tr, 8);
}

/* 前の起動の gsabs.bin を読む (無ければ新しい世代で作る)。dir は rtpatch のフォルダ */
static void gsabs_init(const char *dir)
{
	const char *e = getenv("YDK_GS_ABS");
	gsabs_mode = e && *e == '1';
	if (!gsabs_mode)
		return;
	gsabs_len = calloc(GSABS_MAX, 1);
	size_t pl = strlen(dir) + 16;
	gsabs_path = malloc(pl);
	gsabs_sec = CreateFileMappingA(INVALID_HANDLE_VALUE, NULL, PAGE_EXECUTE_READWRITE | SEC_COMMIT,
				       (DWORD)(GSABS_MAP_SIZE >> 32), (DWORD)GSABS_MAP_SIZE, NULL);
	gsabs_view = gsabs_sec ? MapViewOfFile(gsabs_sec, FILE_MAP_WRITE, 0, 0, (SIZE_T)GSABS_MAP_SIZE) : NULL;
	if (!gsabs_len || !gsabs_path || !gsabs_view) {
		eprintf("ydkd-xnu: 低い番地の置き場 (YDK_GS_ABS) を作れない (err=%lu)。使わない\n", GetLastError());
		gsabs_view = NULL;
		gsabs_mode = 0;
		return;
	}
	snprintf(gsabs_path, pl, "%s\\gsabs.bin", dir);
	FILE *fp = fopen(gsabs_path, "rb");
	struct gsabs_head h = {{0}, 0, 0};
	int ok = fp && fread(&h, sizeof h, 1, fp) == 1 && !memcmp(h.magic, GSABS_MAGIC, 8) && h.n <= GSABS_MAX;
	uint8_t rec[1 + GSABS_SLOT];
	uint32_t i = 0;
	for (; ok && i < h.n; i++) {
		if (fread(rec, sizeof rec, 1, fp) != 1)
			break;
		gsabs_len[i] = rec[0];
		gsabs_put(i, rec + 1);
	}
	if (fp)
		fclose(fp);
	if (ok && i == h.n) {
		gsabs_n = gsabs_saved = h.n;
		gsabs_gen = h.gen;
	} else {
		/* 無いか壊れている: 新しい世代 (前の世代の id を持つ表は読まずに取り込み直す) */
		LARGE_INTEGER q;
		QueryPerformanceCounter(&q);
		gsabs_gen = (uint32_t)(q.QuadPart ^ (q.QuadPart >> 32) ^ GetCurrentProcessId()) | 1u;
		gsabs_n = gsabs_saved = 0;
		memcpy(h.magic, GSABS_MAGIC, 8);
		h.gen = gsabs_gen;
		h.n = 0;
		fp = fopen(gsabs_path, "wb");
		if (!fp || fwrite(&h, sizeof h, 1, fp) != 1) {
			eprintf("ydkd-xnu: %s を書けない。低い番地の置き場を使わない\n", gsabs_path);
			if (fp)
				fclose(fp);
			gsabs_mode = 0;
			return;
		}
		fclose(fp);
	}
	eprintf("ydkd-xnu: 低い番地の置き場 (YDK_GS_ABS=1): %u か所 (世代 %08x)\n", gsabs_n, gsabs_gen);
}

/*
 * 新しいサイト: トランポリンの本体 t[0..n) と命令の長さ len。id か -1 (rt_add_lock の中で)。rc_at < 0 なら本体の後ろに
 * jmp *[戻りの欄] を足す (%gs)。rc_at >= 0 なら足さず、本体の t[rc_at..rc_at+4) に戻りの欄の番地 (abs32) を入れる (syscall)
 */
static int64_t gsabs_new2(const uint8_t *t, int n, int len, int rc_at)
{
	if (gsabs_on() && gsabs_n >= GSABS_MAX) {
		static volatile LONG full;
		if (!InterlockedExchange(&full, 1))
			eprintf("ydkd-xnu: 低い番地の置き場の id が尽きた (%u)。gsabs.bin を消すと世代を改めて取り込み直す\n", gsabs_n);
		return -1;
	}
	if (!gsabs_on() || n <= 0 || n + 7 > GSABS_SLOT || len < 7 || len > 15 || (rc_at >= 0 && rc_at + 4 > n))
		return -1;
	AcquireSRWLockExclusive(&gsabs_lock);
	if (gsabs_n >= GSABS_MAX) {
		ReleaseSRWLockExclusive(&gsabs_lock);
		return -1;
	}
	uint32_t id = gsabs_n;
	uint8_t slot[GSABS_SLOT];
	memset(slot, 0xcc, sizeof slot);
	memcpy(slot, t, (size_t)n);
	/* jmp *[GSABS_RCELL + 8 * id] (戻りの欄。プロセスごと) */
	uint32_t rc = (uint32_t)(GSABS_RCELL + 8ull * id);
	if (rc_at >= 0) {
		memcpy(slot + rc_at, &rc, 4);
	} else {
		slot[n] = 0xff;
		slot[n + 1] = 0x24;
		slot[n + 2] = 0x25;
		memcpy(slot + n + 3, &rc, 4);
	}
	gsabs_len[id] = (uint8_t)len;
	gsabs_put(id, slot);
	gsabs_n++;
	ReleaseSRWLockExclusive(&gsabs_lock);
	return id;
}

static int64_t gsabs_new(const uint8_t *t, int n, int len)
{
	return gsabs_new2(t, n, len, -1);
}

/* 足した id を gsabs.bin に書き足す (表を書く前に。表が gsabs.bin に無い id を持たないように)。0 か -1 */
static int gsabs_save(void)
{
	if (!gsabs_on())
		return 0;
	AcquireSRWLockExclusive(&gsabs_lock);
	if (gsabs_saved == gsabs_n) {
		ReleaseSRWLockExclusive(&gsabs_lock);
		return 0;
	}
	FILE *fp = fopen(gsabs_path, "r+b");
	if (!fp) {
		ReleaseSRWLockExclusive(&gsabs_lock);
		return -1;
	}
	int ok = _fseeki64(fp, (int64_t)sizeof(struct gsabs_head) + (int64_t)gsabs_saved * (1 + GSABS_SLOT), SEEK_SET) == 0;
	for (uint32_t i = gsabs_saved; ok && i < gsabs_n; i++) {
		uint8_t rec[1 + GSABS_SLOT];
		rec[0] = gsabs_len[i];
		memcpy(rec + 1, gsabs_view + (GSABS_TRAMP - GSABS_TPTR) + (uint64_t)GSABS_SLOT * i, GSABS_SLOT);
		ok = fwrite(rec, sizeof rec, 1, fp) == 1;
	}
	struct gsabs_head h;
	memcpy(h.magic, GSABS_MAGIC, 8);
	h.gen = gsabs_gen;
	h.n = gsabs_n;
	ok = ok && fflush(fp) == 0 && _fseeki64(fp, 0, SEEK_SET) == 0 && fwrite(&h, sizeof h, 1, fp) == 1;
	if (fclose(fp) != 0)
		ok = 0;
	if (ok)
		gsabs_saved = gsabs_n;
	ReleaseSRWLockExclusive(&gsabs_lock);
	return ok ? 0 : -1;
}

static int gsabs_runs(const uint8_t *runs, uint32_t nruns, uint16_t *off, uint32_t *id, int max);

static int gs_logged;

/*
 * site (ファイルの中の位置 off、バイト p[0..len)) の %gs の命令を書き換える。トランポリンは [lo, hi) の空きに置く
 * (サイトと同じ mapping / セグメントの中なので、ファイルの中の位置の差がそのまま番地の差になる)。どうしたかを返す
 * (調べの記録の印): 'C' / 'G' トランポリン (速い形 / 汎用の形)、'I' int3、'i' 置き場所が足りず int3、'U' 書き換えない形、
 * 'u' 置き場所が足りず書き換えない、'S' TSD の形でない (gstramp.h の gs_tsd_shaped) ので書き換えない。失敗で -1
 */
static int gs_rewrite(struct hfile *f, const uint8_t *p, int len, uint64_t off, uint64_t lo, uint64_t hi,
		      struct scan_stats *st)
{
	uint8_t t[GS_TRAMP_MAX + 5];
	int n = 0;
	int kind = gs_plan(p, len, t, &n);
	if (kind != GS_UNSUPPORTED && !gs_tsd_shaped(p, len)) {
		st->gs_shape++;
		return 'S';
	}
	if (kind == GS_COMPACT || kind == GS_GENERIC) {
		int compact = kind == GS_COMPACT;
		uint64_t at = gap_alloc(f, (uint32_t)(n + 5), lo, hi);
		if (at == UINT64_MAX) {
			st->gs_nospace++;
			/* 低い番地の置き場 (gsabs.h): jmp *[欄] と、残りは int3 */
			/*
			 * ページの中に収まるサイトだけ (境をまたぐと、写す時にどちらのページからもサイトを見つけられず、戻りの欄を書けない。
			 * 物理ページは続かないこともある)。ファイルの中の位置のページの境は、__TEXT では番地のページの境と同じ
			 */
			int fits = len >= 7 && (off & 0xfff) + (uint64_t)len <= 4096;
			int64_t id = f->gsabs && fits ? gsabs_new(t, n, len) : -1;
			if (id < 0 && fits)
				f->gsabs_could++;
			if (id >= 0) {
				uint8_t s[16];
				uint32_t cell = (uint32_t)(GSABS_TPTR + 8ull * (uint64_t)id);
				s[0] = 0xff;
				s[1] = 0x24;
				s[2] = 0x25;
				memcpy(s + 3, &cell, 4);
				memset(s + 7, 0xcc, (size_t)len - 7);
				if (patch_add(f, off, s, (uint32_t)len) < 0)
					return -1;
				st->gs_abs++;
				st->gs++;
				f->gsabs_used++;
				return 'A';
			}
		} else {
			t[n] = 0xe9;
			put_rel32(t + n + 1, at + n + 5, off + len);
			n += 5;
			uint8_t s[16];
			s[0] = 0xe9;
			put_rel32(s + 1, off + 5, at);
			memset(s + 5, 0x90, (size_t)len - 5);
			if (patch_add(f, at, t, (uint32_t)n) < 0 || patch_add(f, off, s, (uint32_t)len) < 0)
				return -1;
			if (compact)
				st->gs_compact++;
			else
				st->gs_generic++;
			st->gs++;
			int r = compact ? 'C' : 'G';
			if (gs_logged++ < 3) {
				char hx[200];
				int k = 0;
				for (int i = 0; i < n && k < 190; i++)
					k += snprintf(hx + k, sizeof hx - (size_t)k, "%02x", t[i]);
				core_log("hostfs:   %%gs のトランポリン (例): %s +%#llx → +%#llx: %s", f->guest,
					 (unsigned long long)off, (unsigned long long)at, hx);
			}
			return r;
		}
	}
	if (kind == GS_INT3 || (kind == GS_COMPACT || kind == GS_GENERIC)) {
		/*
		 * int3 で真似る (トランポリンの置き場所が足りないときも)。mov / cmp 以外 (movaps、xor など) は ydkproc の VEH が
		 * 同じトランポリンを自分のメモリに作って真似る (src/ydkproc/main.c の gs_veh)。デバッガーの口 (YDK_TRAP=debug)
		 * にはその道が無く、カーネルが真似られずに SIGTRAP になる
		 */
		uint8_t cc = 0xcc;
		if (patch_add(f, off, &cc, 1) < 0)
			return -1;
		st->gs_int3++;
		st->gs++;
		return kind == GS_INT3 ? 'I' : 'i';
	}
	st->gs_unsupported++;
	return 'U';
}

/* --- セクションを調べる --- */

struct cand {
	size_t o;
	int len;
	int strong;
	size_t pv; /* デコーダーの候補: 同じ区切りの中の 1 つ前の命令の位置 (無ければ SIZE_MAX。YDK_GS_MOVE が前を移す時) */
};

/* jump table と見た範囲 (セクションの先頭からの位置 [lo, hi)) */
struct span {
	size_t lo, hi;
};

struct dec_list {
	size_t *sys; /* syscall の位置。直前の命令が mov $imm32,%eax (b8、5 バイト) なら SYS_B8 を足す */
	size_t nsys, csys;
	size_t *br; /* セクションの中への直接の分岐 (jmp / jcc / call rel) の行き先 */
	size_t nbr, cbr;
	size_t n, prev, pprev; /* セクションの長さ、前の命令の位置、その前の命令の位置 */
	struct cand *gs;
	size_t ngs, cgs;
	struct cand *sidt; /* sidt (0F 01 /1、メモリの operand、プレフィックスなし) */
	size_t nsidt, csidt;
	const uint8_t *p;
	uint64_t va;
	size_t skipped, undecodable;
	int oom;
	/* いまの区切り [rlo, rhi) の jump table の手がかり: lea disp32(%rip),R の行き先と、間接の jmp があるか */
	size_t rlo, rhi;
	size_t *tg;
	size_t ntg, ctg;
	int ijmp;
	struct span *tab; /* 位置の昇順 (区切りの順に足し、最後に並べる) */
	size_t ntab, ctab;
	size_t *tt; /* 表の項の飛び先 (最後に並べる。sidt のトランポリンが後ろの命令を写すときに避ける) */
	size_t ntt, ctt;
};

/*
 * jump table: clang の x86_64 の switch は、関数の後ろ (次の関数の先頭より前) に「表の先頭からの相対の int32」の表を
 * 置き、lea 表(%rip),R; movslq (R,idx,4),...; add; jmp *R で飛ぶ。関数の先頭からやり直しても表はその関数の区切りの
 * 中にあり、x86dec は表を命令と読む (共有キャッシュの「書き換えない形」の %gs の候補の 9 割はここ。表の項 0xffffff65
 * などの 65)。区切りに間接の jmp (ff /4) があり、lea の行き先 t が区切りの中で lea より後ろの 4 バイト境界なら、t から
 * int32 の項 e を読み、t + e が区切りの中で表の外を指す間 (2 項以上) を表とする。LC_DATA_IN_CODE のある 5 image の
 * 表 (1020 個) はすべてこれで見つかり、DATA_IN_CODE に無い所を表と見たものは無い (exp/e10-gs-scan/gsaudit.c)。
 * %gs の候補だけに使う (syscall は表の中に 1 つも無く、誤って表と見ると NT の syscall が走るので使わない)
 */
static void table_hint(struct dec_list *d, size_t o, int len)
{
	const uint8_t *p = d->p;
	size_t j = o, e = o + (size_t)len;
	if ((p[j] & 0xf0) == 0x40)
		j++;
	if (j + 1 < e && p[j] == 0xff && ((p[j + 1] >> 3) & 7) == 4)
		d->ijmp = 1;
	if (j + 6 <= e && p[j] == 0x8d && (p[j + 1] & 0xc7) == 0x05) {
		int32_t disp;
		memcpy(&disp, p + j + 2, 4);
		int64_t t = (int64_t)e + disp;
		if (t > (int64_t)o && t < (int64_t)d->rhi && ((d->va + (uint64_t)t) & 3) == 0) {
			size_t *n = grow(d->tg, &d->ctg, d->ntg + 1, sizeof *n);
			if (!n) {
				d->oom = 1;
				return;
			}
			d->tg = n;
			d->tg[d->ntg++] = (size_t)t;
		}
	}
}

/* いまの区切りの表を決める */
static void table_finish(struct dec_list *d)
{
	for (size_t q = 0; d->ijmp && q < d->ntg; q++) {
		size_t t = d->tg[q], m = 0;
		while (t + 4 * (m + 1) <= d->rhi) {
			int32_t e;
			memcpy(&e, d->p + t + 4 * m, 4);
			int64_t dst = (int64_t)t + e;
			if (dst < (int64_t)d->rlo || dst >= (int64_t)d->rhi || (dst >= (int64_t)t && dst < (int64_t)(t + 4 * (m + 1))))
				break;
			m++;
		}
		if (m < 2)
			continue;
		struct span *n = grow(d->tab, &d->ctab, d->ntab + 1, sizeof *n);
		if (n)
			d->tab = n;
		size_t *nt = grow(d->tt, &d->ctt, d->ntt + m, sizeof *nt);
		if (nt)
			d->tt = nt;
		if (!n || !nt) {
			d->oom = 1;
			return;
		}
		d->tab[d->ntab++] = (struct span){t, t + 4 * m};
		for (size_t k = 0; k < m; k++) {
			int32_t e;
			memcpy(&e, d->p + t + 4 * k, 4);
			d->tt[d->ntt++] = (size_t)((int64_t)t + e);
		}
	}
	d->ntg = 0;
	d->ijmp = 0;
}

static int cmp_span(const void *a, const void *b)
{
	size_t x = ((const struct span *)a)->lo, y = ((const struct span *)b)->lo;
	return x < y ? -1 : x > y;
}

/* 表を並べ、重なるものをまとめる */
static void table_sort(struct dec_list *d)
{
	qsort(d->tab, d->ntab, sizeof *d->tab, cmp_span);
	size_t k = 0;
	for (size_t i = 0; i < d->ntab; i++) {
		if (k && d->tab[i].lo <= d->tab[k - 1].hi) {
			if (d->tab[i].hi > d->tab[k - 1].hi)
				d->tab[k - 1].hi = d->tab[i].hi;
		} else {
			d->tab[k++] = d->tab[i];
		}
	}
	d->ntab = k;
}

/* [o, o + len) が表と重なるか */
static int in_table(const struct dec_list *d, size_t o, int len)
{
	size_t a = 0, b = d->ntab;
	while (a < b) { /* lo が o + len 以上の最初 */
		size_t m = (a + b) / 2;
		if (d->tab[m].lo < o + (size_t)len)
			a = m + 1;
		else
			b = m;
	}
	return a > 0 && d->tab[a - 1].hi > o;
}

static void on_insn(uint64_t addr, int len, int flags, void *arg)
{
	struct dec_list *d = arg;
	if (len < 0) {
		d->undecodable++;
		return;
	}
	size_t o = (size_t)(addr - d->va);
	size_t prev = d->prev, pprev = d->pprev;
	d->pprev = prev;
	d->prev = o;
	table_hint(d, o, len);
	if (flags & (X86_F_REL8 | X86_F_REL32)) {
		int64_t disp = (flags & X86_F_REL8) ? (int64_t)(int8_t)d->p[o + len - 1] : 0;
		if (flags & X86_F_REL32) {
			int32_t r32;
			memcpy(&r32, d->p + o + len - 4, 4);
			disp = r32;
		}
		int64_t t = (int64_t)o + len + disp;
		if (t >= 0 && (uint64_t)t < d->n) {
			size_t *b = grow(d->br, &d->cbr, d->nbr + 1, sizeof *b);
			if (!b) {
				d->oom = 1;
				return;
			}
			d->br = b;
			d->br[d->nbr++] = (size_t)t;
		}
	}
	if (flags & X86_F_SYSCALL) {
		if (len != 2) {
			d->skipped++; /* プレフィックス付き (rdrewrite.c と同じく書き換えない) */
			return;
		}
		size_t *s = grow(d->sys, &d->csys, d->nsys + 1, sizeof *s);
		if (!s) {
			d->oom = 1;
			return;
		}
		d->sys = s;
		const uint8_t *q = d->p;
		size_t fl = o >= 5 && prev == o - 5 && q[o - 5] == 0xb8 ? SYS_B8 : 0;
		/* b8 imm32; 49 89 ca; 0f 05 か 49 89 ca; b8 imm32; 0f 05 (imm32 の上の 1 バイトが 0〜4)。低い番地の置き場に回せる形 */
		if (o >= 8 && pprev == o - 8 &&
		    ((prev == o - 3 && q[o - 8] == 0xb8 && q[o - 4] <= 4 && q[o - 3] == 0x49 && q[o - 2] == 0x89 && q[o - 1] == 0xca) ||
		     (prev == o - 5 && q[o - 8] == 0x49 && q[o - 7] == 0x89 && q[o - 6] == 0xca && q[o - 5] == 0xb8 && q[o - 1] <= 4)))
			fl |= SYS_W10;
		d->sys[d->nsys++] = o | fl;
		return;
	}
	if (len >= 3 && d->p[o] == 0x0f && d->p[o + 1] == 0x01 && (d->p[o + 2] >> 6) != 3 && ((d->p[o + 2] >> 3) & 7) == 1) {
		struct cand *c = grow(d->sidt, &d->csidt, d->nsidt + 1, sizeof *c);
		if (!c) {
			d->oom = 1;
			return;
		}
		d->sidt = c;
		d->sidt[d->nsidt++] = (struct cand){o, len, 0, SIZE_MAX};
		return;
	}
	for (int i = 0; i < len && gs_is_prefix(d->p[o + i]); i++) {
		if (d->p[o + i] == 0x65) {
			struct cand *c = grow(d->gs, &d->cgs, d->ngs + 1, sizeof *c);
			if (!c) {
				d->oom = 1;
				return;
			}
			d->gs = c;
			d->gs[d->ngs++] = (struct cand){o, len, 0, prev};
			return;
		}
	}
}

static int rejected_logged, strong_logged;

static int cmp_size(const void *a, const void *b)
{
	size_t x = *(const size_t *)a, y = *(const size_t *)b;
	return x < y ? -1 : x > y;
}

/* 並べた a[0..n) に (lo, hi) の中の値があるか */
static int any_inside(const size_t *a, size_t n, size_t lo, size_t hi)
{
	size_t l = 0, h = n;
	while (l < h) { /* lo より大きい最初 */
		size_t m = (l + h) / 2;
		if (a[m] <= lo)
			l = m + 1;
		else
			h = m;
	}
	return l < n && a[l] < hi;
}

/*
 * syscall (p[o..o+2)) をトランポリンへの jmp rel32 にする。形は 2 つ (どちらも 5 バイト以上の、syscall で終わる並び):
 * - 49 89 ca 0f 05 (mov %rcx,%r10; syscall) → e9 rel32
 * - b8 imm32 0f 05 (mov $imm32,%eax; syscall。デコーダーが b8 を前の命令と見たもの) → 90 90 e9 rel32
 * どちらも jmp はサイトの終わり (syscall の次) で終わる。トランポリン:
 *   元の命令 (49 89 ca か b8 imm32); lea サイトの終わり(%rip),%rcx; jmp *%gs:YDK_SYS_TEB_ENTRY
 * rcx に「syscall の次」を入れて ydkproc の速い経路 (TEB の TlsSlots[60] が指す) へ飛ぶ。速い経路はレジスタを枠に
 * 書いてカーネルに渡し、返ったレジスタ (rip はサイトの終わり) でゲストへ jmp する。スタックは使わない (red zone を
 * 守る)。rcx と r11 は syscall が壊すレジスタ。カーネルが syscall をやり直す (ERESTART、rip -= 2) と rip は jmp の
 * 3 バイト目になるので、arch 層 (user_ydk.c) が e9 の行き先のトランポリンを確かめて lea の所へ向け直す
 * (やり直しは syscall だけを実行し直す: mov %rcx,%r10 はやり直さない。本物と同じ)。
 * 分岐の行き先や関数の先頭が並びの中 (先頭を除く) にあれば書き換えず int3; nop にする。1: 書き換えた、0: しない
 *
 * 隙間が無い時 (12-09、todo の simsyscall): 低い番地の置き場 (gsabs.h) があり、デコーダーが「mov $imm32,%eax と
 * mov %rcx,%r10 (順はどちらでも); syscall」の 10 バイト (w10) を見ていれば、サイトを
 *   ff 24 25 <欄>; cc; cc 90   (jmp *[欄]; 埋め; int3; nop)
 * にし、置き場のトランポリンを
 *   元の 2 命令; mov [戻りの欄],%rcx; jmp *%gs:YDK_SYS_TEB_ENTRY
 * にする。戻りの欄はプロセスごとにサイトの終わり (= syscall の次) を持つ (%gs の置き場と同じく uproc が書く)。カーネルの
 * syscall のやり直し (rip -= 2) はサイトの最後の cc 90 に来て、今の int3; nop の遅い道で syscall だけをやり直す
 * (arch 層の sys_restart_target は rip - 3 が欄のバイト (0x7f 以下) なので e9 と見ない)
 */
static int sys_abs(struct hfile *f, const uint8_t *p, size_t o, uint64_t fileoff, const struct dec_list *d,
		   const size_t *cut, size_t ncut, struct scan_stats *st)
{
	size_t s0 = o - 8;
	uint64_t off = fileoff + s0;
	int fits = (off & 0xfff) + 10 <= 4096;
	if (!fits || any_inside(d->br, d->nbr, s0, o + 2) || any_inside(cut, ncut, s0, o + 2))
		return 0;
	if (!f->gsabs) {
		f->gsabs_could++;
		return 0;
	}
	uint8_t t[32];
	int n = 8;
	memcpy(t, p + s0, 8);
	int rc_at = n + 4;
	static const uint8_t movrcx[4] = {0x48, 0x8b, 0x0c, 0x25}; /* mov abs32,%rcx (欄は gsabs_new2 が入れる) */
	memcpy(t + n, movrcx, 4);
	memset(t + n + 4, 0, 4);
	n += 8;
	static const uint8_t jgs[8] = {0x65, 0xff, 0x24, 0x25, YDK_SYS_TEB_ENTRY & 0xff, YDK_SYS_TEB_ENTRY >> 8, 0, 0};
	memcpy(t + n, jgs, 8);
	n += 8;
	int64_t id = gsabs_new2(t, n, 10, rc_at);
	if (id < 0)
		return 0;
	uint8_t s[10];
	uint32_t cell = (uint32_t)(GSABS_TPTR + 8ull * (uint64_t)id);
	s[0] = 0xff;
	s[1] = 0x24;
	s[2] = 0x25;
	memcpy(s + 3, &cell, 4);
	s[7] = 0xcc;
	s[8] = 0xcc;
	s[9] = 0x90;
	if (patch_add(f, off, s, 10) < 0)
		return -1;
	st->sys_abs++;
	st->sys_tramp++;
	f->gsabs_used++;
	return 1;
}

static int sys_tramp(struct hfile *f, const uint8_t *p, size_t o, int b8, int w10, uint64_t fileoff, uint64_t lo,
		     uint64_t hi, const struct dec_list *d, const size_t *cut, size_t ncut, struct scan_stats *st)
{
	size_t s0;
	if (o >= 3 && p[o - 3] == 0x49 && p[o - 2] == 0x89 && p[o - 1] == 0xca)
		s0 = o - 3;
	else if (b8 && o >= 5 && p[o - 5] == 0xb8 && p[o - 1] <= 4)
		s0 = o - 5;
	else {
		st->sys_int3++;
		return 0;
	}
	if (any_inside(d->br, d->nbr, s0, o + 2) || any_inside(cut, ncut, s0, o + 2)) {
		st->sys_branch++;
		return 0;
	}
	uint8_t t[32];
	int n = 0;
	memcpy(t, p + s0, o - s0);
	n = (int)(o - s0);
	uint64_t at = gap_alloc(f, (uint32_t)(n + 15), lo, hi);
	if (at == UINT64_MAX) {
		int r = w10 ? sys_abs(f, p, o, fileoff, d, cut, ncut, st) : 0;
		if (r == 0)
			st->sys_nospace++;
		return r;
	}
	uint64_t end = fileoff + o + 2; /* サイトの終わり (ファイルの中の位置) */
	t[n++] = 0x48;
	t[n++] = 0x8d;
	t[n++] = 0x0d;
	put_rel32(t + n, at + n + 4, end);
	n += 4;
	static const uint8_t jgs[8] = {0x65, 0xff, 0x24, 0x25, YDK_SYS_TEB_ENTRY & 0xff, YDK_SYS_TEB_ENTRY >> 8, 0, 0};
	memcpy(t + n, jgs, 8);
	n += 8;
	uint8_t s[8];
	size_t sl = o + 2 - s0;
	memset(s, 0x90, sl - 5);
	s[sl - 5] = 0xe9;
	put_rel32(s + sl - 4, fileoff + o + 2, at);
	if (patch_add(f, at, t, (uint32_t)n) < 0 || patch_add(f, fileoff + s0, s, (uint32_t)sl) < 0)
		return -1;
	st->sys_tramp++;
	return 1;
}

/* [lo, hi) (ファイルの中の位置) が f->pt[from..] のパッチと重なるか */
static int patch_overlaps(const struct hfile *f, size_t from, uint64_t lo, uint64_t hi)
{
	for (size_t i = from; i < f->npt; i++)
		if (f->pt[i].off < hi && f->pt[i].off + f->pt[i].len > lo)
			return 1;
	return 0;
}

static int sidt_logged;

/*
 * sidt (p[o..o+len)) をトランポリンへの jmp rel32 にする。トランポリン: gstramp.h の sidt_plan (operand に 10 バイトを
 * 即値の mov で書く); 後ろの命令の写し; サイトの終わりへ jmp。jmp rel32 の 5 バイトに足りなければ後ろの命令を写す
 * (コピーしても同じ意味のもの (x86dec の MOVABLE) で、%gs / %fs の接頭辞を持たないもの)。次のときは書き換えない
 * (int3 にする): operand がスタックの上でない (屑の読み違いなら書き換えで壊すバイトが増えるので、確かめた形だけ)、
 * 写す範囲 (先頭を除く) に直接の分岐、jump table の項の飛び先、関数の先頭がある、写す範囲が jump table と重なる、
 * syscall / %gs のパッチと重なる。
 * サイトの jmp の後ろは int3 で埋める (見落とした間接の飛び先に来たら黙って進まずに落ちる)。1: 書き換えた、0: しない
 */
static int sidt_tramp(struct hfile *f, const uint8_t *p, size_t n, size_t o, int len, uint64_t fileoff, uint64_t lo,
		      uint64_t hi, const struct dec_list *d, const size_t *cut, size_t ncut, size_t pt0, struct scan_stats *st)
{
	uint8_t t[SIDT_TRAMP_MAX + 32 + 5];
	int tn = sidt_plan(p + o, len, t);
	if (tn < 0) {
		st->sidt_form++;
		return 0;
	}
	if (!sidt_stack_shaped(p + o, len)) {
		st->sidt_shape++;
		return 0;
	}
	size_t end = o + (size_t)len;
	while (end - o < 5) {
		int fl = 0;
		int il = end < n ? x86_insn_decode(p + end, n - end, &fl) : -1;
		int seg = 0;
		for (int k = 0; il > 0 && k < il && gs_is_prefix(p[end + k]); k++)
			seg |= p[end + k] == 0x64 || p[end + k] == 0x65;
		if (il <= 0 || !(fl & X86_F_MOVABLE) || seg || end + (size_t)il - o > 32 ||
		    tn + (end + (size_t)il - o - (size_t)len) + 5 > MAX_PATCH_LEN) {
			st->sidt_absorb++;
			return 0;
		}
		end += (size_t)il;
	}
	if (any_inside(d->br, d->nbr, o, end) || any_inside(d->tt, d->ntt, o, end) || any_inside(cut, ncut, o, end) ||
	    in_table(d, o, (int)(end - o))) {
		st->sidt_branch++;
		return 0;
	}
	if (patch_overlaps(f, pt0, fileoff + o, fileoff + end)) {
		st->sidt_overlap++;
		return 0;
	}
	memcpy(t + tn, p + o + len, end - o - (size_t)len);
	tn += (int)(end - o - (size_t)len);
	uint64_t at = gap_alloc(f, (uint32_t)(tn + 5), lo, hi);
	if (at == UINT64_MAX) {
		st->sidt_nospace++;
		return 0;
	}
	t[tn] = 0xe9;
	put_rel32(t + tn + 1, at + tn + 5, fileoff + end);
	tn += 5;
	uint8_t s[32];
	s[0] = 0xe9;
	put_rel32(s + 1, fileoff + o + 5, at);
	memset(s + 5, 0xcc, end - o - 5);
	if (patch_add(f, at, t, (uint32_t)tn) < 0 || patch_add(f, fileoff + o, s, (uint32_t)(end - o)) < 0)
		return -1;
	st->sidt_tramp++;
	if (sidt_logged++ < 3) {
		char hx[2 * sizeof t + 1];
		for (int i = 0; i < tn; i++)
			snprintf(hx + 2 * i, 3, "%02x", t[i]);
		core_log("hostfs:   sidt のトランポリン (例): %s +%#llx → +%#llx: %s", f->guest, (unsigned long long)(fileoff + o),
			 (unsigned long long)at, hx);
	}
	return 1;
}

/* 移してよい命令か: 分岐でも rip 相対でもなく (MOVABLE)、%fs / %gs の接頭辞、syscall、0f 01 (sidt など)、int3 でない */
static int gm_movable(const uint8_t *p, size_t n, size_t at, int *len)
{
	int fl = 0;
	int il = at < n ? x86_insn_decode(p + at, n - at, &fl) : -1;
	*len = il;
	if (il <= 0 || !(fl & X86_F_MOVABLE) || (fl & X86_F_SYSCALL))
		return 0;
	int k = 0;
	for (; k < il && gs_is_prefix(p[at + k]); k++)
		if (p[at + k] == 0x64 || p[at + k] == 0x65)
			return 0;
	if (k < il && (p[at + k] & 0xf0) == 0x40)
		k++;
	if (k < il && p[at + k] == 0xcc)
		return 0;
	if (k + 1 < il && p[at + k] == 0x0f && p[at + k + 1] == 0x01)
		return 0;
	return 1;
}

/* [s0, end) を移してよいか: 中 (先頭を除く) に直接の分岐の行き先、jump table の項の飛び先、関数の先頭が無く、表と重ならない */
static int gm_clear(const struct dec_list *d, const size_t *cut, size_t ncut, size_t s0, size_t end)
{
	return !any_inside(d->br, d->nbr, s0, end) && !any_inside(d->tt, d->ntt, s0, end) &&
	       !any_inside(cut, ncut, s0, end) && !in_table(d, s0, (int)(end - s0));
}

static int gm_logged;

/*
 * YDK_GS_MOVE: 5 バイトより短い %gs の命令 c (今の決まりでは int3 にしてカーネルが真似る形) を、隣の命令ごとトランポリンへ
 * 移して jmp rel32 にする。まず後ろの命令を 5 バイトに届くまで (2 つまで)、だめなら前の命令 1 つ。移す命令は gm_movable。
 * 移す範囲 (先頭を除く) に直接の分岐の行き先、jump table の項の飛び先、関数の先頭があるか、範囲が jump table やほかの
 * パッチと重なれば移さない (int3 のまま)。トランポリン: [前の命令] %gs の命令の本体 (gs_plan_short) [後ろの命令]
 * jmp 範囲の終わり。サイト: jmp rel32 の後ろは int3 で埋める (見落とした間接の飛び先に来たら黙って進まずに落ちる)。
 * 1: 移した (*endp に範囲の終わり、セクションの先頭からの位置)、0: 移さない、-1: 失敗
 */
static int gs_move(struct hfile *f, const uint8_t *p, size_t n, const struct cand *c, uint64_t fileoff, uint64_t lo,
		   uint64_t hi, const struct dec_list *d, const size_t *cut, size_t ncut, size_t pt0, struct scan_stats *st,
		   size_t *endp)
{
	size_t o = c->o;
	int len = c->len;
	if (len >= 5 || c->strong)
		return 0;
	uint8_t body[GS_TRAMP_MAX + 5];
	int bn = 0;
	if (gs_plan(p + o, len, body, &bn) != GS_INT3 || !gs_tsd_shaped(p + o, len))
		return 0;
	/*
	 * 最初の版は TSD の欄 (ポインタ) を 8 バイトで読み書きする mov (65 REX.W 8b / 89) だけ。共有キャッシュでは
	 * libsystem_c、MediaToolbox、AttributeGraph の 6 か所。外れるのは CoreALD (難読化されたコード) の 32 ビットの
	 * cmp / mov 5 か所で、屑の読み違いなら隣を写す書き換えが本物の命令を壊す
	 */
	if (p[o] != 0x65 || (p[o + 1] & 0xf8) != 0x48 || (p[o + 2] != 0x8b && p[o + 2] != 0x89)) {
		st->gm_form++;
		return 0;
	}
	if (gs_plan_short(p + o, len, body, &bn) == GS_UNSUPPORTED)
		return 0;
	int why = 0; /* 1 写せない、2 分岐の行き先 */
	size_t s0 = o, end = o + (size_t)len;
	int ok = 1;
	for (int k = 0; end - s0 < 5; k++) {
		int il;
		if (k >= 2 || !gm_movable(p, n, end, &il)) {
			ok = 0;
			why = 1;
			break;
		}
		end += (size_t)il;
	}
	if (ok && !gm_clear(d, cut, ncut, s0, end)) {
		ok = 0;
		why = 2;
	}
	int how = 'A';
	if (!ok) {
		/* 前の命令 1 つ (同じ区切りの中で、隙間なく続くもの) */
		int il;
		end = o + (size_t)len;
		s0 = c->pv;
		ok = s0 != SIZE_MAX && s0 < o && gm_movable(p, n, s0, &il) && s0 + (size_t)il == o && end - s0 >= 5;
		if (!ok) {
			why = why > 1 ? why : 1;
		} else if (!gm_clear(d, cut, ncut, s0, end)) {
			ok = 0;
			why = 2;
		}
		how = 'B';
	}
	if (!ok) {
		if (why == 2)
			st->gm_branch++;
		else
			st->gm_absorb++;
		return 0;
	}
	size_t pre = o - s0, post = end - (o + (size_t)len);
	if ((size_t)bn + pre + post + 5 > MAX_PATCH_LEN || end - s0 > 32) {
		st->gm_absorb++;
		return 0;
	}
	if (patch_overlaps(f, pt0, fileoff + s0, fileoff + end)) {
		st->gm_overlap++;
		return 0;
	}
	uint8_t t[MAX_PATCH_LEN + 8];
	int tn = 0;
	memcpy(t, p + s0, pre);
	tn = (int)pre;
	memcpy(t + tn, body, (size_t)bn);
	tn += bn;
	memcpy(t + tn, p + o + len, post);
	tn += (int)post;
	uint64_t at = gap_alloc(f, (uint32_t)(tn + 5), lo, hi);
	if (at == UINT64_MAX) {
		st->gm_nospace++;
		return 0;
	}
	t[tn] = 0xe9;
	put_rel32(t + tn + 1, at + (uint64_t)tn + 5, fileoff + end);
	tn += 5;
	uint8_t s[32];
	s[0] = 0xe9;
	put_rel32(s + 1, fileoff + s0 + 5, at);
	memset(s + 5, 0xcc, end - s0 - 5);
	if (patch_add(f, at, t, (uint32_t)tn) < 0 || patch_add(f, fileoff + s0, s, (uint32_t)(end - s0)) < 0)
		return -1;
	if (how == 'A')
		st->gm_post++;
	else
		st->gm_pre++;
	st->gs++;
	if (gm_logged++ < 200) {
		char hx[2 * (MAX_PATCH_LEN + 8) + 1], sx[2 * 32 + 1];
		for (int i = 0; i < tn; i++)
			snprintf(hx + 2 * i, 3, "%02x", t[i]);
		for (size_t i = 0; i < end - s0; i++)
			snprintf(sx + 2 * i, 3, "%02x", p[s0 + i]);
		core_log("hostfs:   短い %%gs を移した (%s): %s va %#llx (%%gs は %#llx): %s → %s", how == 'A' ? "後ろ" : "前",
			 f->guest, (unsigned long long)(d->va + s0), (unsigned long long)(d->va + o), sx, hx);
	}
	*endp = end;
	return 1;
}

static int cmp_cand(const void *a, const void *b)
{
	const struct cand *x = a, *y = b;
	if (x->o != y->o)
		return x->o < y->o ? -1 : 1;
	return y->strong - x->strong;
}

static void dump_bytes(const uint8_t *p, size_t n)
{
	for (size_t i = 0; i < n; i++)
		fprintf(dump_txt, "%02x", p[i]);
}

/* [lo, hi) (ファイルの中の位置) が f->pt[from..to) のパッチと重なるか */
static int sidt_overlaps(const struct hfile *f, size_t from, size_t to, uint64_t lo, uint64_t hi)
{
	for (size_t i = from; i < to && i < f->npt; i++)
		if (f->pt[i].off < hi && f->pt[i].off + f->pt[i].len > lo)
			return 1;
	return 0;
}

/*
 * sidt: トランポリン (sidt_tramp)。できなければ先頭を int3 に (user_ydk.c の ydk_sidt_int3_emulate)。jump table の
 * 中は書き換えない。scan_section から、低い番地の置き場がある時は %gs より前に、無い時は後に呼ぶ。-1 は誤り
 */
static int sidt_pass(struct hfile *f, const uint8_t *p, size_t n, uint64_t va, uint64_t fileoff, uint64_t lo, uint64_t hi,
		     const struct dec_list *d, const size_t *cut, size_t ncut, size_t pt0, struct scan_stats *st)
{
	for (size_t i = 0; i < d->nsidt; i++) {
		const struct cand *c = &d->sidt[i];
		int how = 'T';
		if (in_table(d, c->o, c->len)) {
			st->sidt_table++;
		} else {
			int tr = sidt_enabled() ? sidt_tramp(f, p, n, c->o, c->len, fileoff, lo, hi, d, cut, ncut, pt0, st) : 0;
			static const uint8_t cc = 0xcc;
			if (tr < 0 || (!tr && patch_add(f, fileoff + c->o, &cc, 1) < 0))
				return -1;
			if (!tr)
				st->sidt++;
			how = tr ? 'J' : 'I';
		}
		if (dumping()) {
			fprintf(dump_txt, "D %u %llu %llu %d %c ", (unsigned)(f - files), (unsigned long long)(fileoff + c->o),
				(unsigned long long)(va + c->o), c->len, how);
			dump_bytes(p + c->o, (size_t)c->len + 8 <= n - c->o ? (size_t)c->len + 8 : n - c->o);
			fputc('\n', dump_txt);
		}
	}
	return 0;
}

/*
 * p[0..n) は番地 va、ファイルの中の位置 fileoff の命令のセクション。トランポリンは [lo, hi) に置く。fs はその image の
 * 関数の先頭 (無ければ NULL)
 */
static int scan_section(struct hfile *f, const uint8_t *p, size_t n, uint64_t va, uint64_t fileoff, uint64_t lo,
			uint64_t hi, const struct fstarts *fs, int gsmove, struct scan_stats *st)
{
	struct dec_list d = {0};
	d.p = p;
	d.va = va;
	d.n = n;
	int r = -1;
	size_t pt0 = f->npt; /* このセクションのパッチ (sidt のトランポリンが重ならないように見る) */
	/*
	 * スイープの区切り: セクションの先頭と、セクションの中の関数の先頭。区切りごとに x86dec をやり直す (区切りの前で
	 * 終わらない命令はデコードできないバイトになる)。d.p / d.va はセクションの先頭のままなので、syscall と %gs の候補は
	 * 位置の昇順に並び、強い並びや setup_near は区切りをまたいで前を見る
	 */
	size_t *cut = NULL, ncut = 0, ccut = 0;
	cut = grow(cut, &ccut, 1, sizeof *cut);
	if (!cut)
		return -1;
	cut[ncut++] = 0;
	if (fs && fs->n) {
		size_t a = 0, b = fs->n;
		while (a < b) { /* va 以上の最初の関数の先頭 */
			size_t mid = (a + b) / 2;
			if (fs->va[mid] < va)
				a = mid + 1;
			else
				b = mid;
		}
		for (size_t k = a; k < fs->n && fs->va[k] < va + n; k++) {
			st->fs_in_sect++;
			if (fs->va[k] == va || !fstarts_enabled())
				continue;
			size_t *nc = grow(cut, &ccut, ncut + 1, sizeof *cut);
			if (!nc)
				goto out;
			cut = nc;
			cut[ncut++] = (size_t)(fs->va[k] - va);
		}
	}
	for (size_t k = 0; k < ncut; k++) {
		size_t e = k + 1 < ncut ? cut[k + 1] : n;
		d.rlo = cut[k];
		d.rhi = e;
		d.prev = d.pprev = SIZE_MAX;
		x86_sweep(p + cut[k], e - cut[k], va + cut[k], on_insn, &d);
		table_finish(&d);
	}
	if (d.oom)
		goto out;
	table_sort(&d);
	if (dumping()) {
		fprintf(dump_txt, "S %u %llu %zu %llu %zu\n", (unsigned)(f - files), (unsigned long long)fileoff, n,
			(unsigned long long)va, ncut);
		for (size_t k = 0; k < ncut; k++) {
			uint32_t c = (uint32_t)cut[k];
			fwrite(&c, 4, 1, dump_rng);
		}
	}
	st->skipped += d.skipped;
	st->undecodable += d.undecodable;

	/* syscall */
	qsort(d.br, d.nbr, sizeof *d.br, cmp_size);
	size_t k = 0;
	for (size_t o = 0; o + 1 < n; o++) {
		if (p[o] != 0x0f || p[o + 1] != 0x05)
			continue;
		while (k < d.nsys && (d.sys[k] & ~SYS_FLAGS) < o)
			k++;
		int dec = k < d.nsys && (d.sys[k] & ~SYS_FLAGS) == o;
		int b8 = dec && (d.sys[k] & SYS_B8);
		int w10 = dec && (d.sys[k] & SYS_W10);
		int strong = strong_syscall(p, o);
		int take = strong || (dec && setup_near(p, o));
		if (dumping())
			fprintf(dump_txt, "Y %u %llu %llu %d %d %d\n", (unsigned)(f - files), (unsigned long long)(fileoff + o),
				(unsigned long long)(va + o), dec, strong, take);
		if (dec && !take) {
			st->rejected++;
			if (rejected_logged++ < 8)
				core_log("hostfs:   書き換えない (データと見る): %s +%#llx", f->guest,
					 (unsigned long long)(fileoff + o));
		}
		if (take && !dec) {
			st->strong_only++;
			if (strong_logged++ < 8)
				core_log("hostfs:   デコーダーが見落とした syscall: %s +%#llx", f->guest,
					 (unsigned long long)(fileoff + o));
		}
		if (take) {
			static const uint8_t cc90[2] = {0xcc, 0x90};
			int tr = sys_enabled() ? sys_tramp(f, p, o, b8, w10, fileoff, lo, hi, &d, cut, ncut, st) : 0;
			if (tr < 0 || (!tr && patch_add(f, fileoff + o, cc90, 2) < 0))
				goto out;
			st->sites++;
		}
	}

	/* %gs: デコーダーの候補と強い並びを合わせ、位置の順に、重なるものは強い方を採る */
	if (!gs_enabled())
		d.ngs = 0;
	for (size_t o = 0; gs_enabled() && o < n; o++) {
		if (p[o] != 0x65)
			continue;
		int sl = gs_strong(p, n, o);
		if (!sl)
			continue;
		struct cand *c = grow(d.gs, &d.cgs, d.ngs + 1, sizeof *c);
		if (!c)
			goto out;
		d.gs = c;
		d.gs[d.ngs++] = (struct cand){o, sl, 1, SIZE_MAX};
	}
	qsort(d.gs, d.ngs, sizeof *d.gs, cmp_cand);
	qsort(d.tt, d.ntt, sizeof *d.tt, cmp_size); /* gs_move と sidt_tramp が見る */
	/*
	 * 低い番地の置き場 (YDK_GS_ABS=1) がある時は、sidt のトランポリンを %gs より先に置く (12-09)。%gs は隙間が無くても
	 * 置き場に回れるが、sidt は int3 に落ちる。iOS のシミュレーターの process が使う /usr/lib/system/libsystem_pthread.dylib の
	 * pthread_cpu_number_np の sidt が、%gs のトランポリンに隙間を使い切られて int3 になり、malloc のたびにトラップしていた
	 * (sim の回で 7,830 万回、合わせて 2,285 秒)。先に置いた sidt のパッチと重なる %gs の候補 (即値の中の 0x65 などの見誤り。
	 * 本物の %gs の命令は sidt が写す命令に入らない) は書き換えない
	 */
	int sidt_first = gsabs_on();
	size_t pt_sys = f->npt; /* syscall のパッチの後 (ここからが先に置く sidt のパッチ) */
	if (sidt_first && sidt_pass(f, p, n, va, fileoff, lo, hi, &d, cut, ncut, pt0, st) < 0)
		goto out;
	size_t pt_sidt = f->npt;
	size_t end = 0;
	for (size_t i = 0; i < d.ngs; i++) {
		struct cand *c = &d.gs[i];
		int how = 'O'; /* 重なる (同じ位置ならデコーダーの候補は強い並びの後ろに並ぶ) */
		if (pt_sidt > pt_sys && c->o >= end && sidt_overlaps(f, pt_sys, pt_sidt, fileoff + c->o, fileoff + c->o + (uint64_t)c->len)) {
			how = 'S'; /* 先に置いた sidt のパッチと重なる */
		} else if (c->o >= end && in_table(&d, c->o, c->len)) {
			how = 'T'; /* jump table の中 (書き換えると表が壊れる) */
			st->gs_table++;
		} else if (c->o >= end) {
			size_t before = st->gs, mend = 0;
			int mv = gsmove ? gs_move(f, p, n, c, fileoff, lo, hi, &d, cut, ncut, pt0, st, &mend) : 0;
			if (mv < 0)
				goto out;
			if (mv) {
				how = 'M'; /* 隣の命令ごと移した */
				end = mend;
			} else {
				how = gs_rewrite(f, p + c->o, c->len, fileoff + c->o, lo, hi, st);
				if (how < 0)
					goto out;
				if (st->gs != before)
					end = c->o + (size_t)c->len;
			}
		}
		if (dumping()) {
			fprintf(dump_txt, "G %u %llu %llu %d %c %c ", (unsigned)(f - files), (unsigned long long)(fileoff + c->o),
				(unsigned long long)(va + c->o), c->len, c->strong ? 's' : 'd', how);
			dump_bytes(p + c->o, (size_t)c->len);
			fputc('\n', dump_txt);
		}
	}
	if (!sidt_first && sidt_pass(f, p, n, va, fileoff, lo, hi, &d, cut, ncut, pt0, st) < 0)
		goto out;
	r = 0;
out:
	free(cut);
	free(d.sidt);
	free(d.br);
	free(d.sys);
	free(d.gs);
	free(d.tg);
	free(d.tab);
	free(d.tt);
	return r;
}

/* 1 つの 64 ビットの Mach-O (buf は slice の先頭、base はそのファイルの中の位置) */
static int sweep_macho(struct hfile *f, const uint8_t *buf, size_t len, uint64_t base, struct scan_stats *st)
{
	/* x86_64 だけ (arm64 のファイルに 0F 05 の並びがあっても、syscall ではない) */
	if (len < 32 || *(const uint32_t *)buf != MH_MAGIC_64 || *(const uint32_t *)(buf + 4) != CPU_TYPE_X86_64)
		return 0;
	uint32_t ncmds = *(const uint32_t *)(buf + 16), sizeofcmds = *(const uint32_t *)(buf + 20);
	/*
	 * 1 周目: __TEXT のセクションの外の 0 の塊をトランポリンの置き場所にする。関数の先頭 (LC_FUNCTION_STARTS。dataoff は
	 * この slice の先頭から) と、確かめに使う __TEXT の vmaddr と __text の位置も
	 */
	uint64_t tlo = 0, thi = 0, text_va = 0, text_sect = UINT64_MAX, text_sect_off = 0;
	uint32_t fs_off = 0, fs_size = 0;
	struct fstarts fs = {0};
	int have_fs = 0, r = -1;
	size_t off = 32;
	for (int pass = 0; pass < 2; pass++) {
		off = 32;
		for (uint32_t i = 0; i < ncmds; i++) {
			if (off + 8 > len)
				goto out;
			uint32_t cmd = *(const uint32_t *)(buf + off), cmdsize = *(const uint32_t *)(buf + off + 4);
			if (cmdsize < 8 || off + cmdsize > len)
				goto out;
			if (pass == 0 && cmd == LC_FUNCTION_STARTS && cmdsize >= 16) {
				fs_off = *(const uint32_t *)(buf + off + 8);
				fs_size = *(const uint32_t *)(buf + off + 12);
				have_fs = 1;
			}
			if (cmd == LC_SEGMENT_64 && cmdsize >= 72) {
				uint64_t segfo = *(const uint64_t *)(buf + off + 40), segfs = *(const uint64_t *)(buf + off + 48);
				uint32_t nsects = *(const uint32_t *)(buf + off + 64);
				int text = !memcmp(buf + off + 8, "__TEXT\0", 7);
				if (pass == 0 && text)
					text_va = *(const uint64_t *)(buf + off + 24);
				for (uint32_t k = 0; pass == 0 && text && k < nsects && 72 + (size_t)(k + 1) * 80 <= cmdsize; k++) {
					const uint8_t *sc = buf + off + 72 + (size_t)k * 80;
					if (!memcmp(sc, "__text\0", 7)) {
						text_sect = *(const uint64_t *)(sc + 32);
						text_sect_off = *(const uint32_t *)(sc + 48);
					}
				}
				if (pass == 0 && text && segfo + segfs <= len) {
					tlo = base + segfo;
					thi = base + segfo + segfs;
					/* セクションの間 (ヘッダーと load command の後から) */
					uint64_t cur = segfo + 32 + sizeofcmds;
					for (uint32_t k = 0; k <= nsects; k++) {
						uint64_t sa = segfo + segfs, ss = 0;
						if (k < nsects) {
							const uint8_t *sc = buf + off + 72 + (size_t)k * 80;
							sa = *(const uint32_t *)(sc + 48);
							ss = *(const uint64_t *)(sc + 40);
						}
						if (sa > cur && sa <= segfo + segfs && gaps_from(f, buf + cur, sa - cur, base + cur) < 0)
							goto out;
						if (sa + ss > cur)
							cur = sa + ss;
					}
				}
				for (uint32_t k = 0; pass == 1 && k < nsects; k++) {
					size_t so = off + 72 + (size_t)k * 80;
					if (so + 80 > off + cmdsize)
						goto out;
					uint64_t addr = *(const uint64_t *)(buf + so + 32), size = *(const uint64_t *)(buf + so + 40);
					uint32_t foff = *(const uint32_t *)(buf + so + 48), flags = *(const uint32_t *)(buf + so + 64);
					if (!(flags & (S_ATTR_PURE_INSTRUCTIONS | S_ATTR_SOME_INSTRUCTIONS)) || size == 0)
						continue;
					if ((uint64_t)foff + size > len)
						goto out;
					if (scan_section(f, buf + foff, (size_t)size, addr, base + foff, tlo, thi, have_fs ? &fs : NULL, 0,
							 st) < 0)
						goto out;
				}
			}
			off += cmdsize;
		}
		if (pass == 0) {
			qsort(f->gaps, f->ngaps, sizeof *f->gaps, cmp_gap);
			if (have_fs && (uint64_t)fs_off + fs_size <= len) {
				if (fstarts_decode(buf + fs_off, fs_size, text_va, &fs) < 0)
					goto out;
				size_t zn = text_sect_off < len ? len - text_sect_off : 0;
				fstarts_check(f->guest, &fs, text_sect, buf + text_sect_off, zn > 4096 ? 4096 : zn, st);
			} else {
				have_fs = 0;
				st->fs_none++;
			}
		}
	}
	r = 1;
out:
	free(fs.va);
	return r;
}

static void log_stats(const char *what, const char *name, const struct scan_stats *st)
{
	core_log("hostfs: %s %s: syscall %zu 個 (データと見たもの %zu、デコーダーが見落としたもの %zu)、%%gs %zu 個 "
		 "(トランポリン %zu + %zu、int3 %zu、置き場所が足りない %zu (うち低い番地の置き場 %zu)、書き換えない形 %zu、"
		 "jump table の中 %zu、TSD の形でない %zu)",
		 what, name, st->sites, st->rejected, st->strong_only, st->gs, st->gs_compact, st->gs_generic, st->gs_int3,
		 st->gs_nospace, st->gs_abs, st->gs_unsupported, st->gs_table, st->gs_shape);
	if (st->sites)
		core_log("hostfs:   syscall のトランポリン %zu 個、int3 %zu 個 (形が違う %zu、置き場所が無い %zu、分岐の行き先 %zu)、"
			 "トランポリンのうち低い番地の置き場 %zu 個%s",
			 st->sys_tramp, st->sites - st->sys_tramp, st->sys_int3, st->sys_nospace, st->sys_branch, st->sys_abs,
			 sys_enabled() ? "" : "。作らない (YDK_SYS_TRAMP=0 など)");
	if (st->sidt || st->sidt_table || st->sidt_tramp)
		core_log("hostfs:   sidt のトランポリン %zu 個、int3 %zu 個 (形 %zu、スタックの形でない %zu、後ろを写せない %zu、"
			 "分岐の行き先 %zu、ほかのパッチと重なる %zu、置き場所が無い %zu)、jump table の中で書き換えない %zu 個%s",
			 st->sidt_tramp, st->sidt, st->sidt_form, st->sidt_shape, st->sidt_absorb, st->sidt_branch,
			 st->sidt_overlap, st->sidt_nospace, st->sidt_table, sidt_enabled() ? "" : "。作らない (YDK_SIDT_TRAMP=0)");
	if (st->gm_post || st->gm_pre || st->gm_form || st->gm_absorb || st->gm_branch || st->gm_overlap || st->gm_nospace)
		core_log("hostfs:   短い %%gs を隣の命令ごと移した %zu 個 (後ろ %zu、前 %zu)、int3 のまま %zu 個 (8 バイトの mov で"
			 "ない %zu、写せない %zu、分岐の行き先 %zu、ほかのパッチと重なる %zu、置き場所が無い %zu) (YDK_GS_MOVE=1)",
			 st->gm_post + st->gm_pre, st->gm_post, st->gm_pre,
			 st->gm_form + st->gm_absorb + st->gm_branch + st->gm_overlap + st->gm_nospace, st->gm_form, st->gm_absorb,
			 st->gm_branch, st->gm_overlap, st->gm_nospace);
	core_log("hostfs:   関数の先頭 %zu 個 (image %zu 個、表の無い image %zu、命令のセクションの外 %zu、最初の先頭が "
		 "__text の先頭と合わない image %zu)%s",
		 st->fs_starts, st->fs_images, st->fs_none, st->fs_starts - st->fs_in_sect, st->fs_bad,
		 fstarts_enabled() ? "" : "。やり直さない (YDK_HOSTFS_NOFS=1)");
}

/* Mach-O (64 ビット、または x86_64 の slice を持つ fat) のファイル */
static int sites_macho_file(struct hfile *f)
{
	if (f->size > ((uint64_t)512 << 20))
		return 0;
	uint8_t *buf = malloc((size_t)f->size);
	uint64_t got = 0;
	if (!buf || read_at(f->h, 0, buf, f->size, &got) < 0 || got != f->size) {
		free(buf);
		return -1;
	}
	struct scan_stats st = {0};
	int r = 0;
	/* 取り込みの単体の Mach-O だけ (起動の時の --patchdir の元のファイルはファイルの道で書き換わり、物理ページを覚えない。共有キャッシュは影が受ける) */
	f->gsabs = (uint8_t)(gsabs_on() && f->gsabs_allow);
	f->gsabs_used = 0;
	f->gsabs_could = 0;
	uint32_t magic = f->size >= 4 ? *(uint32_t *)buf : 0;
	if (magic == MH_MAGIC_64) {
		r = sweep_macho(f, buf, (size_t)f->size, 0, &st);
	} else if (magic == FAT_MAGIC_BE && f->size >= 8) {
		uint32_t narch = _byteswap_ulong(*(uint32_t *)(buf + 4));
		for (uint32_t i = 0; i < narch && 8 + (i + 1) * 20 <= f->size; i++) {
			const uint8_t *a = buf + 8 + i * 20;
			uint32_t cpu = _byteswap_ulong(*(const uint32_t *)a);
			uint32_t off = _byteswap_ulong(*(const uint32_t *)(a + 8)), sz = _byteswap_ulong(*(const uint32_t *)(a + 12));
			if (cpu != CPU_TYPE_X86_64 || (uint64_t)off + sz > f->size)
				continue;
			if (sweep_macho(f, buf + off, sz, off, &st) < 0)
				r = -1;
			else if (r == 0)
				r = 1;
		}
	}
	free(buf);
	if (r > 0 && (st.sites || st.gs || st.gs_unsupported || st.gs_table || st.gs_shape || st.sidt || st.sidt_tramp ||
		      st.sidt_table))
		log_stats("", f->guest, &st);
	qsort(f->pt, f->npt, sizeof *f->pt, cmp_patch);
	return r < 0 ? -1 : 0;
}

/* --- dyld の共有キャッシュ --- */

struct dsc_map {
	uint64_t addr, size, fileoff;
	uint32_t file; /* files[] の番号 */
	uint32_t prot;
};

static int find_file_by_win(const char *win)
{
	for (uint32_t i = 0; i < nfiles; i++)
		if (!_stricmp(files[i].win, win))
			return (int)i;
	return -1;
}

static int dsc_vm_to_file(const struct dsc_map *maps, size_t nmaps, uint64_t va, uint64_t len, uint32_t *file,
			  uint64_t *off, size_t *mi)
{
	for (size_t i = 0; i < nmaps; i++)
		if (va >= maps[i].addr && va + len <= maps[i].addr + maps[i].size) {
			*file = maps[i].file;
			*off = maps[i].fileoff + (va - maps[i].addr);
			if (mi)
				*mi = i;
			return 0;
		}
	return -1;
}

/*
 * 保存するパッチの表のファイル。既定は本体の横。環境変数 YDK_PATCH_CACHE=ディレクトリ なら、そこに「本体の名前.パスの
 * ハッシュ」で置く (本体のディレクトリに書きたくない時。別の作業場所から同じ共有キャッシュを使う試験など)
 */
static char *sites_path(const struct hfile *main)
{
	const char *dir = getenv("YDK_PATCH_CACHE");
	size_t n = strlen(main->win) + (dir ? strlen(dir) : 0) + 64;
	char *p = malloc(n);
	if (!p)
		return NULL;
	if (dir && *dir) {
		uint32_t h = 2166136261u; /* FNV-1a */
		for (const char *c = main->win; *c; c++)
			h = (h ^ (uint8_t)*c) * 16777619u;
		const char *base = strrchr(main->win, '\\');
		const char *b2 = strrchr(main->win, '/');
		base = b2 > base ? b2 : base;
		snprintf(p, n, "%s\\%s.%08x.g%ds%xgs%dsc%dsi%d%s.ydkpatch", dir, base ? base + 1 : main->win, h, GEN_VERSION,
			 YDK_TSD_TEB_OFF, gs_enabled(), sys_enabled(), sidt_enabled(), gsmove_enabled() ? "gm1" : "");
	} else {
		snprintf(p, n, "%s.g%ds%xgs%dsc%dsi%d%s.ydkpatch", main->win, GEN_VERSION, YDK_TSD_TEB_OFF, gs_enabled(),
			 sys_enabled(), sidt_enabled(), gsmove_enabled() ? "gm1" : "");
	}
	return p;
}

#define SITES_MAGIC "YDKSITE4"

/* 前に作ったパッチの表を読む。UUID と各ファイルの大きさが合えば 1 */
static int dsc_load(const struct hfile *main, const uint8_t uuid[16], const uint32_t *group, uint32_t ngroup)
{
	char *path = sites_path(main);
	FILE *fp = path ? fopen(path, "rb") : NULL;
	free(path);
	if (!fp)
		return 0;
	char magic[8];
	uint8_t u[16];
	uint32_t n = 0;
	int ok = fread(magic, 1, 8, fp) == 8 && !memcmp(magic, SITES_MAGIC, 8) && fread(u, 1, 16, fp) == 16 &&
		 !memcmp(u, uuid, 16) && fread(&n, 4, 1, fp) == 1 && n == ngroup;
	for (uint32_t g = 0; ok && g < ngroup; g++) {
		struct hfile *f = &files[group[g]];
		uint64_t size = 0, npt = 0, blen = 0;
		ok = fread(&size, 8, 1, fp) == 1 && size == f->size && fread(&npt, 8, 1, fp) == 1 &&
		     fread(&blen, 8, 1, fp) == 1 && npt < (1u << 26) && blen < (1u << 30);
		if (!ok)
			break;
		free(f->pt);
		free(f->blob);
		f->pt = malloc((size_t)(npt ? npt : 1) * sizeof *f->pt);
		f->blob = malloc((size_t)(blen ? blen : 1));
		f->npt = f->ptcap = (size_t)npt;
		f->blen = f->bcap = (size_t)blen;
		ok = f->pt && f->blob && fread(f->pt, sizeof *f->pt, (size_t)npt, fp) == npt &&
		     fread(f->blob, 1, (size_t)blen, fp) == blen;
	}
	fclose(fp);
	if (!ok) {
		for (uint32_t g = 0; g < ngroup; g++) {
			struct hfile *f = &files[group[g]];
			free(f->pt);
			free(f->blob);
			f->pt = NULL;
			f->blob = NULL;
			f->npt = f->ptcap = f->blen = f->bcap = 0;
		}
	}
	return ok;
}

static void dsc_save(const struct hfile *main, const uint8_t uuid[16], const uint32_t *group, uint32_t ngroup)
{
	/* 一時のファイルに書いてから名前を変える (途中で終わっても、別の ydkd-xnu が読んでも壊れた表を見ない) */
	char *path = sites_path(main);
	char tmp[MAX_PATH * 2 + 64];
	snprintf(tmp, sizeof tmp, "%s.%lu.tmp", path ? path : "", (unsigned long)GetCurrentProcessId());
	FILE *fp = path ? fopen(tmp, "wb") : NULL;
	if (!fp) {
		core_log("hostfs: パッチの表を書けない: %s", path ? path : "?");
		free(path);
		return;
	}
	fwrite(SITES_MAGIC, 1, 8, fp);
	fwrite(uuid, 1, 16, fp);
	fwrite(&ngroup, 4, 1, fp);
	for (uint32_t g = 0; g < ngroup; g++) {
		const struct hfile *f = &files[group[g]];
		uint64_t size = f->size, npt = f->npt, blen = f->blen;
		fwrite(&size, 8, 1, fp);
		fwrite(&npt, 8, 1, fp);
		fwrite(&blen, 8, 1, fp);
		fwrite(f->pt, sizeof *f->pt, f->npt, fp);
		fwrite(f->blob, 1, f->blen, fp);
	}
	if (fclose(fp) != 0 || !MoveFileExA(tmp, path, MOVEFILE_REPLACE_EXISTING)) {
		core_log("hostfs: パッチの表を書けない: %s", path);
		DeleteFileA(tmp);
	}
	free(path);
}

struct sect {
	uint64_t off, size; /* ファイルの中 */
	uint32_t file;
	uint32_t instr;
	uint64_t addr;
	uint32_t img;
};

/* image ごとの関数の先頭の表 (LC_FUNCTION_STARTS) の場所と、確かめに使う番地 */
struct dimg {
	uint64_t text_va;   /* __TEXT の vmaddr (最初の差の起点) */
	uint64_t text_sect; /* __TEXT,__text の番地 (無ければ UINT64_MAX) */
	uint64_t fs_va;     /* 表の番地 */
	uint32_t fs_off, fs_size;
	int checked;
};

static int cmp_sect(const void *a, const void *b)
{
	const struct sect *x = a, *y = b;
	if (x->file != y->file)
		return x->file < y->file ? -1 : 1;
	return x->off < y->off ? -1 : x->off > y->off;
}

/*
 * 表がそろった共有キャッシュの組 (本体と subcache の files[] の番号)。共有キャッシュのビュー (shadow.c) が UUID で引き、
 * 書き換えを当てた写しを作る。足すのは表ができた後 (dsc_scan の終わり) だけで、足した項目は変えない
 */
#define MAX_DSCG 16
static struct dscg {
	uint8_t uuid[16];
	uint32_t n;
	uint32_t file[64];
} dscg[MAX_DSCG];
static volatile LONG ndscg;
static SRWLOCK dscg_lock = SRWLOCK_INIT;

static void dsc_record(const uint8_t uuid[16], const uint32_t *group, uint32_t ngroup)
{
	AcquireSRWLockExclusive(&dscg_lock);
	LONG n = ndscg;
	int dup = 0;
	for (LONG i = 0; i < n; i++)
		dup |= !memcmp(dscg[i].uuid, uuid, 16);
	if (!dup && n < MAX_DSCG && ngroup <= 64) {
		for (uint32_t k = 0; k < ngroup; k++)
			if (files[group[k]].h != INVALID_HANDLE_VALUE)
				files[group[k]].dsc_rec = 1; /* 写しのある組: hostfs_read で読んだ範囲を覚える (見出しのファイルに書く) */
		memcpy(dscg[n].uuid, uuid, 16);
		dscg[n].n = ngroup;
		memcpy(dscg[n].file, group, ngroup * sizeof *group);
		MemoryBarrier();
		ndscg = n + 1;
	}
	ReleaseSRWLockExclusive(&dscg_lock);
}

int hostfs_dsc_group(const uint8_t uuid[16], uint32_t *file, uint32_t max)
{
	AcquireSRWLockShared(&dscg_lock);
	int r = -1;
	for (LONG i = 0; i < ndscg; i++) {
		if (memcmp(dscg[i].uuid, uuid, 16) || dscg[i].n > max)
			continue;
		memcpy(file, dscg[i].file, dscg[i].n * sizeof *file);
		r = (int)dscg[i].n;
		break;
	}
	ReleaseSRWLockShared(&dscg_lock);
	return r;
}

/*
 * 頭 4KB (head) と大きさが、表のそろった共有キャッシュの組のどれかのファイルと同じなら、その files[] の番号 (uuid に
 * 組の UUID)。無ければ -1 (dscfill.c がゲストの vnode と組のファイルを結ぶ)
 */
static int dsckey_match(const uint8_t *head, uint64_t size, const char *base);

int hostfs_dsc_find(const uint8_t *head, uint64_t size, uint8_t uuid[16])
{
	uint8_t hd[4096];
	int r = -1;
	AcquireSRWLockShared(&dscg_lock);
	for (LONG i = 0; i < ndscg && r < 0; i++) {
		for (uint32_t k = 0; k < dscg[i].n && r < 0; k++) {
			const struct hfile *f = &files[dscg[i].file[k]];
			uint64_t got = 0;
			if (f->size != size)
				continue;
			if (f->h == INVALID_HANDLE_VALUE) {
				/* 写しの無い組 (見出しから): 頭 4KB の鍵と名前で、共有キャッシュの表 (tab_load が覚えた) と照らす */
				const char *b = strrchr(f->win, '\\');
				if (dsckey_match(head, size, b ? b + 1 : f->win)) {
					r = (int)dscg[i].file[k];
					memcpy(uuid, dscg[i].uuid, 16);
				}
				continue;
			}
			memset(hd, 0, sizeof hd);
			if (read_at(f->h, 0, hd, sizeof hd, &got) < 0 || memcmp(hd, head, sizeof hd))
				continue;
			r = (int)dscg[i].file[k];
			memcpy(uuid, dscg[i].uuid, 16);
		}
	}
	ReleaseSRWLockShared(&dscg_lock);
	return r;
}

/* files[idx] の [off, off + len) に書き換えがあれば 1 (pt は位置の順) */
int hostfs_has_patch(uint32_t idx, uint64_t off, uint64_t len)
{
	if (idx >= nfiles)
		return 0;
	const struct hfile *f = &files[idx];
	size_t lo = 0, hi = f->npt;
	while (lo < hi) {
		size_t mid = (lo + hi) / 2;
		if (f->pt[mid].off + f->pt[mid].len <= off)
			lo = mid + 1;
		else
			hi = mid;
	}
	return lo < f->npt && f->pt[lo].off < off + len;
}

uint64_t hostfs_file_size(uint32_t idx)
{
	return idx < nfiles ? files[idx].size : 0;
}

const char *hostfs_file_win(uint32_t idx)
{
	return idx < nfiles ? files[idx].win : "";
}

int hostfs_file_has_copy(uint32_t idx)
{
	return idx < nfiles && files[idx].h != INVALID_HANDLE_VALUE;
}

/* 書き換えの表 (位置、長さ、中身) のハッシュ。影のファイルが、今の表から作ったものかを見分ける */
uint64_t hostfs_patch_digest(uint32_t idx)
{
	if (idx >= nfiles)
		return 0;
	const struct hfile *f = &files[idx];
	uint64_t h = 0xcbf29ce484222325ull ^ f->size;
	for (size_t i = 0; i < f->npt; i++) {
		const struct hpatch *q = &f->pt[i];
		h = (h ^ q->off) * 0x100000001b3ull;
		h = (h ^ q->len) * 0x100000001b3ull;
		for (uint32_t k = 0; k < q->len; k++)
			h = (h ^ f->blob[q->blob + k]) * 0x100000001b3ull;
	}
	return h;
}

/* 共有キャッシュの本体 (files[mi]) と、その subcache すべてのパッチを決める */
static int dsc_scan(uint32_t mi, char *err, size_t errlen)
{
	struct hfile *main = &files[mi];
	uint8_t h[0x200];
	uint64_t got = 0;
	if (read_at(main->h, 0, h, sizeof h, &got) < 0 || got != sizeof h) {
		snprintf(err, errlen, "%s: 共有キャッシュのヘッダーを読めない", main->win);
		return -1;
	}
	uint32_t mapoff = *(uint32_t *)(h + 16);
	uint32_t imgoff = *(uint32_t *)(h + 448), imgcnt = *(uint32_t *)(h + 452);
	if (mapoff < 456 || imgcnt == 0) {
		imgoff = *(uint32_t *)(h + 24);
		imgcnt = *(uint32_t *)(h + 28);
	}
	uint32_t subarr = mapoff > 392 ? *(uint32_t *)(h + 392) : 0, subcnt = mapoff > 396 ? *(uint32_t *)(h + 396) : 0;
	uint8_t uuid[16];
	memcpy(uuid, h + 88, 16);

	/* 本体と subcache の files[] の番号 */
	uint32_t group[64];
	uint32_t ngroup = 0;
	group[ngroup++] = mi;
	if (subcnt > 63) {
		snprintf(err, errlen, "%s: subcache が多すぎる (%u)", main->win, subcnt);
		return -1;
	}
	for (uint32_t i = 0; i < subcnt; i++) {
		uint8_t e[56];
		if (read_at(main->h, subarr + (uint64_t)i * 56, e, 56, &got) < 0 || got != 56)
			return -1;
		char suffix[33];
		if (e[24] == '.') {
			memcpy(suffix, e + 24, 32);
			suffix[32] = 0;
		} else {
			snprintf(suffix, sizeof suffix, ".%u", i + 1); /* 古い形 (24 バイトの欄) */
		}
		char name[MAX_PATH * 2];
		snprintf(name, sizeof name, "%s%s", main->win, suffix);
		int fi = find_file_by_win(name);
		if (fi < 0) {
			snprintf(err, errlen, "共有キャッシュの subcache が無い: %s", name);
			return -1;
		}
		group[ngroup++] = (uint32_t)fi;
	}
	if (!dumping() && dsc_load(main, uuid, group, ngroup)) {
		size_t total = 0;
		for (uint32_t g = 0; g < ngroup; g++)
			total += files[group[g]].npt;
		core_log("hostfs: 共有キャッシュ %s: パッチ %zu 個 (前に作った表)", main->guest, total);
		dsc_record(uuid, group, ngroup);
		return 0;
	}

	/* 番地 → ファイルの表 */
	struct dsc_map maps[64 * 8];
	size_t nmaps = 0;
	for (uint32_t g = 0; g < ngroup; g++) {
		struct hfile *f = &files[group[g]];
		uint8_t fh[32];
		if (read_at(f->h, 0, fh, sizeof fh, &got) < 0 || got != sizeof fh || memcmp(fh, "dyld_v1", 7)) {
			snprintf(err, errlen, "%s: 共有キャッシュのファイルでない", f->win);
			return -1;
		}
		uint32_t mo = *(uint32_t *)(fh + 16), mc = *(uint32_t *)(fh + 20);
		for (uint32_t k = 0; k < mc && nmaps < sizeof maps / sizeof maps[0]; k++) {
			uint64_t m[4];
			if (read_at(f->h, mo + (uint64_t)k * 32, m, 32, &got) < 0 || got != 32)
				return -1;
			maps[nmaps++] = (struct dsc_map){m[0], m[1], m[2], group[g], (uint32_t)(m[3] >> 32)};
		}
	}

	core_log("hostfs: 共有キャッシュ %s の命令を調べる (初めてだけ。image %u 個)", main->guest, imgcnt);
	ULONGLONG t0 = GetTickCount64();

	/* 1 周目: すべての image のすべてのセクション (と Mach-O のヘッダー)、関数の先頭の表の場所 */
	struct sect *secs = NULL;
	size_t nsec = 0, csec = 0;
	uint8_t *buf = NULL;
	size_t bufcap = 0;
	struct fstarts fs = {0};
	struct dimg *imgs = calloc(imgcnt, sizeof *imgs);
	if (!imgs)
		goto fail;
	for (uint32_t i = 0; i < imgcnt; i++) {
		uint64_t ii[4];
		if (read_at(main->h, imgoff + (uint64_t)i * 32, ii, 32, &got) < 0 || got != 32)
			goto fail;
		uint32_t hf;
		uint64_t ho;
		uint8_t mh[32];
		if (dsc_vm_to_file(maps, nmaps, ii[0], 32, &hf, &ho, NULL) < 0 || read_at(files[hf].h, ho, mh, 32, &got) < 0 ||
		    got != 32 || *(uint32_t *)mh != MH_MAGIC_64)
			continue;
		uint32_t ncmds = *(uint32_t *)(mh + 16), sizeofcmds = *(uint32_t *)(mh + 20);
		uint8_t *lc = malloc(sizeofcmds);
		if (!lc || read_at(files[hf].h, ho + 32, lc, sizeofcmds, &got) < 0 || got != sizeofcmds) {
			free(lc);
			goto fail;
		}
		struct sect *ns = grow(secs, &csec, nsec + 1, sizeof *secs);
		if (!ns) {
			free(lc);
			goto fail;
		}
		secs = ns;
		secs[nsec++] = (struct sect){ho, 32 + (uint64_t)sizeofcmds, hf, 0, ii[0], i};
		struct dimg *im = &imgs[i];
		im->text_sect = UINT64_MAX;
		uint64_t le_va = 0, le_fo = 0;
		int have_le = 0;
		size_t off = 0;
		for (uint32_t c = 0; c < ncmds && off + 8 <= sizeofcmds; c++) {
			uint32_t cmd = *(uint32_t *)(lc + off), cmdsize = *(uint32_t *)(lc + off + 4);
			if (cmdsize < 8 || off + cmdsize > sizeofcmds)
				break;
			if (cmd == LC_FUNCTION_STARTS && cmdsize >= 16) {
				im->fs_off = *(uint32_t *)(lc + off + 8);
				im->fs_size = *(uint32_t *)(lc + off + 12);
			}
			if (cmd == LC_SEGMENT_64 && cmdsize >= 72) {
				uint32_t nsc = *(uint32_t *)(lc + off + 64);
				if (!memcmp(lc + off + 8, "__TEXT\0", 7))
					im->text_va = *(uint64_t *)(lc + off + 24);
				if (!memcmp(lc + off + 8, "__LINKEDIT\0", 11)) {
					le_va = *(uint64_t *)(lc + off + 24);
					le_fo = *(uint64_t *)(lc + off + 40);
					have_le = 1;
				}
				for (uint32_t k = 0; k < nsc && 72 + (k + 1) * 80 <= cmdsize; k++) {
					const uint8_t *sc = lc + off + 72 + (size_t)k * 80;
					uint64_t addr = *(const uint64_t *)(sc + 32), size = *(const uint64_t *)(sc + 40);
					if (!memcmp(sc, "__text\0", 7) && !memcmp(sc + 16, "__TEXT\0", 7))
						im->text_sect = addr;
					uint32_t flags = *(const uint32_t *)(sc + 64);
					uint32_t sf;
					uint64_t so;
					if (size == 0 || dsc_vm_to_file(maps, nmaps, addr, size, &sf, &so, NULL) < 0)
						continue;
					ns = grow(secs, &csec, nsec + 1, sizeof *secs);
					if (!ns) {
						free(lc);
						goto fail;
					}
					secs = ns;
					secs[nsec++] = (struct sect){so, size, sf,
								     (flags & (S_ATTR_PURE_INSTRUCTIONS | S_ATTR_SOME_INSTRUCTIONS)) != 0,
								     addr, i};
				}
			}
			off += cmdsize;
		}
		free(lc);
		/*
		 * 関数の先頭の表の番地: dataoff はその image の __LINKEDIT のファイルの中の位置として書かれている (どこかの
		 * subcache のファイルの中の位置ではない)。__LINKEDIT の vmaddr + (dataoff - fileoff) で番地にし、番地 →
		 * ファイルの表で引く
		 */
		if (im->fs_size && have_le && im->fs_off >= le_fo)
			im->fs_va = le_va + (im->fs_off - le_fo);
		else
			im->fs_size = 0;
	}
	qsort(secs, nsec, sizeof *secs, cmp_sect);

	/* 実行できる mapping の、最初のセクションより後で、どのセクションにも入らない 0 の塊 */
	for (size_t m = 0; m < nmaps; m++) {
		if (!(maps[m].prot & 4))
			continue;
		struct hfile *f = &files[maps[m].file];
		uint64_t lo = maps[m].fileoff, hi = lo + maps[m].size, cur = UINT64_MAX;
		for (size_t s = 0; s <= nsec; s++) {
			uint64_t so = hi, ss = 0;
			if (s < nsec) {
				if (secs[s].file != maps[m].file || secs[s].off < lo || secs[s].off >= hi)
					continue;
				so = secs[s].off;
				ss = secs[s].size;
			}
			if (cur != UINT64_MAX && so > cur) {
				size_t len = (size_t)(so - cur);
				uint8_t *nb = grow(buf, &bufcap, len, 1);
				if (!nb)
					goto fail;
				buf = nb;
				if (read_at(f->h, cur, buf, len, &got) < 0 || got != len || gaps_from(f, buf, len, cur) < 0)
					goto fail;
			}
			if (cur == UINT64_MAX || so + ss > cur)
				cur = so + ss;
		}
	}
	for (uint32_t g = 0; g < ngroup; g++)
		qsort(files[group[g]].gaps, files[group[g]].ngaps, sizeof(struct gap), cmp_gap);

	/* 2 周目: 命令のセクション */
	struct scan_stats st = {0};
	size_t ninstr = 0;
	uint64_t bytes = 0;
	uint32_t fs_img = UINT32_MAX; /* fs に読んである image */
	for (size_t s = 0; s < nsec; s++) {
		if (!secs[s].instr)
			continue;
		struct hfile *f = &files[secs[s].file];
		size_t mi2 = 0;
		uint32_t sf;
		uint64_t so;
		if (dsc_vm_to_file(maps, nmaps, secs[s].addr, secs[s].size, &sf, &so, &mi2) < 0)
			continue;
		struct dimg *im = &imgs[secs[s].img];
		if (secs[s].img != fs_img) {
			/* その image の関数の先頭 (セクションはファイルの位置の順なので、ふつう image ごとに 1 度) */
			fs_img = secs[s].img;
			fs.n = 0;
			uint32_t ff;
			uint64_t fo;
			uint8_t *nb = grow(buf, &bufcap, im->fs_size ? im->fs_size : 1, 1);
			if (!nb)
				goto fail;
			buf = nb;
			if (im->fs_size &&
			    (dsc_vm_to_file(maps, nmaps, im->fs_va, im->fs_size, &ff, &fo, NULL) < 0 ||
			     read_at(files[ff].h, fo, buf, im->fs_size, &got) < 0 || got != im->fs_size ||
			     fstarts_decode(buf, im->fs_size, im->text_va, &fs) < 0))
				im->fs_size = 0;
			if (!im->checked) {
				im->checked = 1;
				if (!im->fs_size) {
					st.fs_none++;
				} else {
					/* 確かめ: 最初の関数の先頭と __text の先頭 (間の 0 の詰め物を読む) */
					uint8_t z[4096];
					size_t zn = 0;
					if (im->text_sect != UINT64_MAX && fs.n && fs.va[0] > im->text_sect && fs.va[0] - im->text_sect <= sizeof z &&
					    dsc_vm_to_file(maps, nmaps, im->text_sect, fs.va[0] - im->text_sect, &ff, &fo, NULL) == 0 &&
					    read_at(files[ff].h, fo, z, fs.va[0] - im->text_sect, &got) == 0)
						zn = (size_t)got;
					char name[48];
					snprintf(name, sizeof name, "image %u", secs[s].img);
					fstarts_check(name, &fs, im->text_sect, z, zn, &st);
				}
			}
		}
		size_t len = (size_t)secs[s].size;
		uint8_t *nb = grow(buf, &bufcap, len, 1);
		if (!nb)
			goto fail;
		buf = nb;
		if (read_at(f->h, secs[s].off, buf, len, &got) < 0 || got != len)
			goto fail;
		if (scan_section(f, buf, len, secs[s].addr, secs[s].off, maps[mi2].fileoff, maps[mi2].fileoff + maps[mi2].size,
				 im->fs_size ? &fs : NULL, gsmove_enabled(), &st) < 0)
			goto fail;
		ninstr++;
		bytes += len;
	}
	free(buf);
	free(secs);
	free(imgs);
	free(fs.va);
	for (uint32_t g = 0; g < ngroup; g++) {
		struct hfile *f = &files[group[g]];
		qsort(f->pt, f->npt, sizeof *f->pt, cmp_patch);
		free(f->gaps);
		f->gaps = NULL;
		f->ngaps = f->gcap = f->gcur = 0;
	}
	char what[96];
	snprintf(what, sizeof what, "共有キャッシュ (セクション %zu 個、%llu MB、%llu ms)", ninstr,
		 (unsigned long long)(bytes >> 20), (unsigned long long)(GetTickCount64() - t0));
	log_stats(what, main->guest, &st);
	if (!dumping())
		dsc_save(main, uuid, group, ngroup);
	dsc_record(uuid, group, ngroup);
	return 0;
fail:
	free(buf);
	free(secs);
	free(imgs);
	free(fs.va);
	snprintf(err, errlen, "%s: 共有キャッシュを調べる途中で読めなかった", main->win);
	return -1;
}

/* --- 公開の関数 --- */

static int hostfs_finish_scan(char *err, size_t errlen);

static int add_file_h(const char *guest, const char *win, HANDLE h, const WIN32_FIND_DATAA *fd);

static int add_file(const char *guest, const char *win, const WIN32_FIND_DATAA *fd, char *err, size_t errlen)
{
	if (nfiles == MAX_HFILES) {
		snprintf(err, errlen, "ホストのファイルが多すぎる (%d)", MAX_HFILES);
		return -1;
	}
	HANDLE h = CreateFileA(win, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
	if (h == INVALID_HANDLE_VALUE) {
		snprintf(err, errlen, "ホストのファイルを開けない: %s", win);
		return -1;
	}
	return add_file_h(guest, win, h, fd);
}

/* 開いたもの h (メモリのファイルでもよい) を足す。足せれば h は files[] が持つ (足せなければ -1 で、h は呼んだ側のまま) */
static int add_file_h(const char *guest, const char *win, HANDLE h, const WIN32_FIND_DATAA *fd)
{
	if (nfiles == MAX_HFILES)
		return -1;
	struct hfile *f = &files[nfiles];
	f->guest = _strdup(guest);
	f->win = _strdup(win);
	f->h = h;
	f->size = ((uint64_t)fd->nFileSizeHigh << 32) | fd->nFileSizeLow;
	uint32_t magic = 0;
	uint64_t got = 0;
	read_at(h, 0, &magic, 4, &got);
	int exe = got == 4 && (magic == MH_MAGIC_64 || magic == FAT_MAGIC_BE || magic == 0xfeedfaceu);
	uint64_t ft = ((uint64_t)fd->ftLastWriteTime.dwHighDateTime << 32) | fd->ftLastWriteTime.dwLowDateTime;
	table[nfiles] = (struct ydk_hfile){f->guest, f->size, (int64_t)(ft / 10000000ull) - 11644473600ll,
					   exe ? 0755u : 0644u, 0};
	nfiles++;
	return 0;
}

static int walk(const char *guest, const char *win, char *err, size_t errlen)
{
	char pat[MAX_PATH * 2];
	snprintf(pat, sizeof pat, "%s\\*", win);
	WIN32_FIND_DATAA fd;
	HANDLE fh = FindFirstFileA(pat, &fd);
	if (fh == INVALID_HANDLE_VALUE) {
		snprintf(err, errlen, "ホストのディレクトリを読めない: %s", win);
		return -1;
	}
	int r = 0;
	do {
		if (!strcmp(fd.cFileName, ".") || !strcmp(fd.cFileName, ".."))
			continue;
		size_t nl = strlen(fd.cFileName);
		if ((nl > 9 && !strcmp(fd.cFileName + nl - 9, ".ydksites")) || (nl > 9 && !strcmp(fd.cFileName + nl - 9, ".ydkpatch")) ||
		    (nl > 4 && !strcmp(fd.cFileName + nl - 4, ".tmp") && strstr(fd.cFileName, ".ydkpatch.")) ||
		    (nl > 10 && !strcmp(fd.cFileName + nl - 10, ".ydkshadow")) || strstr(fd.cFileName, ".ydkshadow.") ||
		    (nl > 8 && !strcmp(fd.cFileName + nl - 8, ".dscview")) || strstr(fd.cFileName, ".dscview."))
			/*
			 * hostfs が作ったパッチの表と、共有キャッシュのビューの写し (shadow.c)。.dscview は 11-30 の版の写しの名前で、
			 * 古い作業場所に残っていると本物の共有キャッシュと見て、無い subcache を探して止まる
			 */
			continue;
		char g[MAX_PATH * 2], w[MAX_PATH * 2];
		snprintf(g, sizeof g, "%s/%s", guest, fd.cFileName);
		snprintf(w, sizeof w, "%s\\%s", win, fd.cFileName);
		if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
			r = walk(g, w, err, errlen);
		else
			r = add_file(g, w, &fd, err, errlen);
	} while (r == 0 && FindNextFileA(fh, &fd));
	FindClose(fh);
	return r;
}

int hostfs_add_dir(const char *guest, const char *windir, char *err, size_t errlen)
{
	char g[MAX_PATH], w[MAX_PATH * 2];
	snprintf(g, sizeof g, "%s", guest);
	size_t gl = strlen(g);
	while (gl > 0 && g[gl - 1] == '/')
		g[--gl] = 0;
	snprintf(w, sizeof w, "%s", windir);
	for (char *p = w; *p; p++)
		if (*p == '/')
			*p = '\\';
	size_t wl = strlen(w);
	while (wl > 0 && w[wl - 1] == '\\')
		w[--wl] = 0;
	return walk(g, w, err, errlen);
}

/*
 * --- コードのページの書き換えの表 (--patchdir=Windows のディレクトリ。host ops 版 16 の page_patch) ---
 *
 * ディスクのイメージ (--disk) の上のファイルは、カーネル (HFS+) が読み、hostfs を通らない。そこで、イメージの中身を
 * 写したディレクトリ (7-Zip で取り出したもの) を前もって調べ、Mach-O と共有キャッシュの書き換えを、ページ (4KB、
 * ファイルの中の位置が 4096 の倍数) ごとに、元の中身のハッシュで引けるようにする。ゲストには見せない (ファイルの表の
 * 後ろに足し、hostfs_table が返す数に入れない)。カーネルはコードのページを初めてユーザーに置く時に page_patch を
 * 呼ぶ (パッチ 0009)。ハッシュが合ったら、元のファイルのそのページを読み直して中身がすべて同じことを確かめてから、
 * 書き換えたページ (hostfs_read と同じ) にする。
 */
#define MAX_PATCHDIRS 8
static char *patchdirs[MAX_PATCHDIRS];
static unsigned npatchdirs;
static uint32_t nvisible = UINT32_MAX;
struct pageidx {
	uint64_t hash, off;
	uint32_t file, pad;
};
static struct pageidx *pidx;
static size_t npidx;

/*
 * 書き換えのあるファイルの大きさの印 (12-25)。表の項目はどれも「ファイルの大きさが同じ」時しか当たらない (page_patch_locked) ので、
 * 印の無い大きさのファイルのページは、ハッシュも錠も要らずに「表に無い」と分かる (arm64 のゲストでは、コードのページのほとんどがこれ)。
 * 印は下ろさない。違う大きさが同じ印に当たっても、前と同じく索引を引くだけ。立てるのは項目を pidx に足す前 (index_file、tab_read_mem)
 */
#define PP_SIZE_BITS 16
static volatile LONG pp_sizes[(1u << PP_SIZE_BITS) / 32];

static uint32_t pp_size_bit(uint64_t size)
{
	return (uint32_t)((size * 0x9e3779b97f4a7c15ull) >> (64 - PP_SIZE_BITS));
}

static void pp_size_note(uint64_t size)
{
	uint32_t b = pp_size_bit(size);
	InterlockedOr(&pp_sizes[b / 32], (LONG)(1u << (b % 32)));
}

static int pp_size_has(uint64_t size)
{
	uint32_t b = pp_size_bit(size);
	return ((uint32_t)pp_sizes[b / 32] >> (b % 32)) & 1;
}

static volatile LONG64 npatched_pages;

int hostfs_add_patchdir(const char *windir, char *err, size_t errlen)
{
	if (npatchdirs == MAX_PATCHDIRS) {
		snprintf(err, errlen, "--patchdir は %d 個まで", MAX_PATCHDIRS);
		return -1;
	}
	char w[MAX_PATH * 2];
	snprintf(w, sizeof w, "%s", windir);
	for (char *q = w; *q; q++)
		if (*q == '/')
			*q = '\\';
	size_t wl = strlen(w);
	while (wl > 0 && w[wl - 1] == '\\')
		w[--wl] = 0;
	patchdirs[npatchdirs++] = _strdup(w);
	return 0;
}

static void tab_load(const char *path);
static int tab_valid(const char *path);
static int tab_lazy_add(const char *path, const char *name, uint64_t len);

/* win の下の Mach-O と共有キャッシュを、見せないファイルとして足す (シンボリックリンクなどの再解析点は飛ばす) */
static int walk_patch(const char *win, char *err, size_t errlen)
{
	char pat[MAX_PATH * 2];
	snprintf(pat, sizeof pat, "%s\\*", win);
	WIN32_FIND_DATAA fd;
	HANDLE fh = FindFirstFileA(pat, &fd);
	if (fh == INVALID_HANDLE_VALUE)
		return 0;
	int r = 0;
	do {
		if (!strcmp(fd.cFileName, ".") || !strcmp(fd.cFileName, "..") ||
		    (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT))
			continue;
		char w[MAX_PATH * 2];
		snprintf(w, sizeof w, "%s\\%s", win, fd.cFileName);
		if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
			if (strcmp(fd.cFileName, "dsc-staging")) /* --rtpatch の共有キャッシュの集めかけ */
				r = walk_patch(w, err, errlen);
			continue;
		}
		size_t nl = strlen(fd.cFileName);
		/* 書き換えの表だけの形 (.ydktab): 読んで索引に足す。今の形でなければ読まない (同じ名前の元のファイルがあれば使う) */
		if (nl > 7 && !strcmp(fd.cFileName + nl - 7, ".ydktab")) {
			if (!tab_lazy_add(w, fd.cFileName, (uint64_t)fd.nFileSizeHigh << 32 | fd.nFileSizeLow))
				tab_load(w);
			continue;
		}
		if ((nl > 9 && !strcmp(fd.cFileName + nl - 9, ".ydkpatch")) || (fd.nFileSizeHigh == 0 && fd.nFileSizeLow < 4096) ||
		    (nl > 4 && !strcmp(fd.cFileName + nl - 4, ".tmp")) || (nl > 10 && !strcmp(fd.cFileName + nl - 10, ".ydkshadow")))
			continue;
		/* 今の形の表が横にあれば、元のファイルは読まない (表の方を使う) */
		{
			char tw[MAX_PATH * 2 + 16];
			if ((size_t)snprintf(tw, sizeof tw, "%s.ydktab", w) < sizeof tw && tab_valid(tw))
				continue;
		}
		HANDLE h = CreateFileA(w, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
		if (h == INVALID_HANDLE_VALUE)
			continue;
		uint8_t m[8];
		uint64_t got = 0;
		read_at(h, 0, m, sizeof m, &got);
		CloseHandle(h);
		uint32_t magic = got >= 4 ? *(uint32_t *)m : 0;
		if (got == 8 && (magic == MH_MAGIC_64 || magic == FAT_MAGIC_BE || !memcmp(m, "dyld_v1", 7)))
			r = add_file("", w, &fd, err, errlen);
	} while (r == 0 && FindNextFileA(fh, &fd));
	FindClose(fh);
	return r;
}

static uint64_t page_hash(const uint8_t *p)
{
	uint64_t h = 0xcbf29ce484222325ull;
	for (int i = 0; i < 4096; i += 8) {
		uint64_t v;
		memcpy(&v, p + i, 8);
		h = (h ^ v) * 0x100000001b3ull;
		h ^= h >> 29;
	}
	return h;
}

static int cmp_pidx(const void *a, const void *b)
{
	uint64_t x = ((const struct pageidx *)a)->hash, y = ((const struct pageidx *)b)->hash;
	return x < y ? -1 : x > y;
}

/* files[i] の書き換えのあるページを *tab に足す (並べない) */
static int index_file(uint32_t i, struct pageidx **tab, size_t *n, size_t *cap, char *err, size_t errlen)
{
	struct hfile *f = &files[i];
	uint8_t pg[4096];
	uint64_t last = UINT64_MAX;
	if (f->npt)
		pp_size_note(f->size);
	for (size_t k = 0; k < f->npt; k++) {
		uint64_t a = f->pt[k].off & ~4095ull, b = (f->pt[k].off + f->pt[k].len - 1) & ~4095ull;
		for (uint64_t pgoff = a; pgoff <= b; pgoff += 4096) {
			if (pgoff == last)
				continue;
			last = pgoff;
			uint64_t got = 0;
			memset(pg, 0, sizeof pg);
			if (read_at(f->h, pgoff, pg, sizeof pg, &got) < 0) {
				snprintf(err, errlen, "%s: 読めない", f->win);
				return -1;
			}
			struct pageidx *t = grow(*tab, cap, *n + 1, sizeof **tab);
			if (!t) {
				snprintf(err, errlen, "ページの表のメモリが足りない");
				return -1;
			}
			*tab = t;
			(*tab)[(*n)++] = (struct pageidx){page_hash(pg), pgoff, i, 0};
		}
	}
	return 0;
}

static size_t pidx_cap;

/* 見せないファイルの、書き換えのあるページの表 */
static int build_page_index(char *err, size_t errlen)
{
	for (uint32_t i = nvisible; i < nfiles; i++)
		if (files[i].h != INVALID_HANDLE_VALUE && index_file(i, &pidx, &npidx, &pidx_cap, err, errlen) < 0) /* 中身の無い項目は表の道 */
			return -1;
	qsort(pidx, npidx, sizeof *pidx, cmp_pidx);
	/* 調べる: YDK_PATCH_QUERY=ファイル名の一部:16 進の位置 (そのページが表にあるか、そのページのパッチ) */
	const char *q = getenv("YDK_PATCH_QUERY");
	if (q && strchr(q, ':')) {
		char name[256];
		snprintf(name, sizeof name, "%.*s", (int)(strchr(q, ':') - q), q);
		uint64_t at = strtoull(strchr(q, ':') + 1, NULL, 16), pg = at & ~4095ull;
		for (uint32_t i = nvisible; i < nfiles; i++) {
			struct hfile *f = &files[i];
			if (!strstr(f->win, name))
				continue;
			int inidx = 0;
			for (size_t k = 0; k < npidx; k++)
				if (pidx[k].file == i && pidx[k].off == pg)
					inidx = 1;
			eprintf("ydkd-xnu: 調べる %s +%#llx: パッチ %zu 個、ページ %s\n", f->win, (unsigned long long)at,
				f->npt, inidx ? "表にある" : "表に無い");
			for (size_t k = 0; k < f->npt; k++)
				if (f->pt[k].off + 64 > pg && f->pt[k].off < pg + 4096)
					eprintf("ydkd-xnu:   パッチ +%#llx (%u バイト)\n", (unsigned long long)f->pt[k].off,
						f->pt[k].len);
		}
	}
	return 0;
}

size_t hostfs_patch_pages(void)
{
	return npidx;
}

static void apply_patches(const struct hfile *f, uint64_t off, uint8_t *p, uint64_t len);

/*
 * 書き換えの表だけを残す形 (.ydktab。2026-12-03、internal/design/rtpatch.md の「表だけ」)。前は --rtpatch に取り込んだ
 * ファイルを丸ごと残し (1,054 個、7.7 GB。多くは書き換え 0 個)、起動のたびに書き換えのあるページを読み直して索引を作り、
 * page_patch でも元のページを読み直して比べていた。表には、書き換えのあるページごとに、ファイルの中の位置、ファイルの
 * 大きさ、page_hash、別のハッシュ page_hash2、書き換えた所のバイトの並び (ページの中の位置 u16、長さ u16、中身) だけを
 * 置く。page_patch は page_hash で引き、位置と大きさと page_hash2 が合ったら並びを当てる (元のファイルを読まない)。
 * 表を作った時の書き換えの形 (GEN_VERSION、TEB の欄、gs / syscall / sidt の切り替え) を頭に書き、違えば読まない
 * (知らないファイルとして取り込み直す)。共有キャッシュ (dsc-*) はまだ前の形
 */
#define TAB_MAGIC "YDKTAB01"
/*
 * 低い番地の置き場のサイト (FF 24 25 <欄>) を持つ表 (gsabs.h)。印を変えて、前の版の ydkd-xnu (置き場を写さない) が読まずに
 * 取り込み直すようにする (読むと置き場の無いプロセスで jmp *[欄] が落ちる)。頭の pad は 1、pad2 は gsabs.bin の世代
 */
#define TAB_MAGIC_ABS "YDKTAB02"
#define TAB_PAD_DSC 0x10 /* pad: 共有キャッシュの表 (tab_head_ok) */
#define TAB_PAD_GM 0x20  /* pad: YDK_GS_MOVE=1 で作った (共有キャッシュの表だけ) */
static volatile LONG64 tab_abs_skipped; /* モードを切っていて読まなかった置き場の表 */
static SRWLOCK page_patch_lock; /* 下で SRWLOCK_INIT (0) で決める。tpages / tblob / pidx を足すのはこの錠の中 */
struct tab_head {
	char magic[8];
	uint32_t gen, teb;
	uint8_t gs, sc, si, pad;
	uint32_t pad2;
	uint64_t size, key; /* ファイルの大きさ、頭 4KB の page_hash (取り込みの鍵) */
	uint32_t npages, blen;
};
struct tab_prec {
	uint64_t off, h1, h2;
	uint32_t runs, nruns; /* 並びの、表の blob の中の位置とバイト数 */
};
struct tpage {
	uint64_t off, fsize, h1, h2;
	uint32_t runs, nruns; /* tblob の中 */
	uint32_t dr; /* 1: 書き換えずに debug register で受けるファイル (tab_dr_file。自己検査のある CoreFP。todo の fairplay) */
	uint32_t abs; /* 低い番地の置き場のサイトの数 (gsabs.h。page_patch が物理ページを覚える) */
};
static struct tpage *tpages;
static size_t ntpages, tpcap;
static uint8_t *tblob;
static size_t tblen, tbcap;
#define PIDX_TAB 0x80000000u /* pageidx.file: 表のページ (下の 31 ビットが tpages の番号) */
/* 表から読んだファイルの取り込みの鍵 (rt_keys_init が足す) */
static struct tabkey {
	uint64_t h, size;
} *tabkeys;
static size_t ntabkeys, tkcap;
static volatile LONG64 tab_files, tab_stale, tab_bytes;

static uint64_t page_hash2(const uint8_t *p)
{
	uint64_t h = 0x9e3779b97f4a7c15ull;
	for (int i = 0; i < 4096; i += 8) {
		uint64_t v;
		memcpy(&v, p + i, 8);
		h ^= v + 0x632be59bd9b4e019ull + (h << 6) + (h >> 2);
		h *= 0xff51afd7ed558ccdull;
	}
	return h ^ (h >> 33);
}

static int tab_head_ok(const struct tab_head *th)
{
	/*
	 * 印と pad: YDKTAB01 は pad 0 (印なし。前からの表と、置き場で受けられるサイトの無い表) か 2 (モードを切って作り、置き場で
	 * 受けられた int3 がある表。モードを入れている時は読まずに取り込み直す。読むと、モードを入れても遅いまま気付けない)。
	 * YDKTAB02 は pad 1 (置き場のサイトを持つ表。モードを入れていて gsabs.bin の世代が同じ時だけ読む)
	 */
	/*
	 * pad の上の 2 ビット (12-06): 0x10 は共有キャッシュの表 (dsc_tab_thread)、0x20 はそれを YDK_GS_MOVE=1 で作った印。共有キャッシュの
	 * 書き換えは YDK_GS_MOVE で変わるので、今の切り替えと合わない表は読まない (合わなければ写しの道か、ゲストの送り直しに落ちる)
	 */
	if ((th->pad & TAB_PAD_DSC) && !!(th->pad & TAB_PAD_GM) != !!gsmove_enabled())
		return 0;
	uint8_t pad = th->pad & 0x0f;
	int abs = !memcmp(th->magic, TAB_MAGIC_ABS, 8);
	if (abs && !(pad == 1 && gsabs_on() && th->pad2 == gsabs_gen)) {
		if (!gsabs_on())
			InterlockedIncrement64(&tab_abs_skipped);
		return 0;
	}
	if (!abs && (pad == 1 || (pad == 2 && gsabs_on())))
		return 0;
	return (abs || !memcmp(th->magic, TAB_MAGIC, 8)) && th->gen == GEN_VERSION && th->teb == YDK_TSD_TEB_OFF &&
	       th->gs == (uint8_t)gs_enabled() && th->sc == (uint8_t)sys_enabled() && th->si == (uint8_t)sidt_enabled() &&
	       th->npages < (1u << 24) && th->blen < (64u << 20);
}

/* path の表が今の書き換えの形で読めるか (頭だけ見る) */
static int tab_valid(const char *path)
{
	FILE *fp = fopen(path, "rb");
	if (!fp)
		return 0;
	struct tab_head th;
	int ok = fread(&th, sizeof th, 1, fp) == 1 && tab_head_ok(&th);
	fclose(fp);
	return ok;
}

/* 並び (tblob の runs から nruns バイト) を p (4KB) に当てる */
static void tab_apply(const uint8_t *runs, uint32_t nruns, uint8_t *p)
{
	uint32_t i = 0;
	while (i + 4 <= nruns) {
		uint16_t o, l;
		memcpy(&o, runs + i, 2);
		memcpy(&l, runs + i + 2, 2);
		i += 4;
		if (i + l > nruns || (uint32_t)o + l > 4096)
			return; /* 壊れた並び (読む時に確かめてある) */
		memcpy(p + o, runs + i, l);
		i += l;
	}
}

/* 並びが形どおりか (ページの中に収まり、ちょうど終わる) */
static int tab_runs_ok(const uint8_t *runs, uint32_t nruns)
{
	uint32_t i = 0;
	while (i + 4 <= nruns) {
		uint16_t o, l;
		memcpy(&o, runs + i, 2);
		memcpy(&l, runs + i + 2, 2);
		i += 4;
		if (l == 0 || i + l > nruns || (uint32_t)o + l > 4096)
			return 0;
		i += l;
	}
	return i == nruns;
}

/*
 * 表を読み、ページを tpages と tblob に足して、索引の項目を *tab に足す (並べない)。読めた (今の形の) 表なら 1、
 * 形が違うか壊れていれば 0。key と size を返す
 */
/*
 * 書き換えずに debug register で受けるファイルか (表の名前の終わり。既定は CoreFP。環境変数 YDK_RT_DR で「,」区切りに
 * 替える、空で無し)。FairPlay の CoreFP は自分の __text を読んで確かめ、書き換えを見つけると初期化を断る (-42408)。
 * こうしたファイルは書き換えを当てず、元が %gs の頭 (0x65) の所を uproc.c に渡して debug register で止めて真似る
 */
static int tab_dr_file(const char *path)
{
	const char *e = getenv("YDK_RT_DR");
	const char *list = e ? e : "CoreFP";
	const char *base = strrchr(path, '\\');
	base = base ? base + 1 : path;
	size_t bl = strlen(base);
	if (bl < 7 || strcmp(base + bl - 7, ".ydktab"))
		return 0;
	bl -= 7;
	for (const char *p = list; *p;) {
		const char *c = strchr(p, ',');
		size_t n = c ? (size_t)(c - p) : strlen(p);
		/* 表の名前は <ハッシュ>-<大きさ>-<名前>.ydktab */
		if (n && n < bl && base[bl - n - 1] == '-' && !strncmp(base + bl - n, p, n))
			return 1;
		if (!c)
			break;
		p = c + 1;
	}
	return 0;
}

/*
 * 表の中身 img (len バイト。表のファイルと同じ並び) を解いて、tpages / tblob と tab に足す。path は名前だけに使う (debug register で
 * 受けるファイルか)。tab_read (ファイルから) と tab_write (書いたばかりの中身。12-06、todo の firstfast) が使う
 */
static int tab_read_mem(const char *path, const uint8_t *img, size_t len, struct pageidx **tab, size_t *n, size_t *cap,
			uint64_t *key, uint64_t *size)
{
	struct tab_head th;
	const struct tab_prec *pr = NULL;
	const uint8_t *blob = NULL;
	int ok = img && len >= sizeof th;
	if (ok) {
		memcpy(&th, img, sizeof th);
		ok = tab_head_ok(&th);
	}
	if (ok)
		ok = len >= sizeof th + (size_t)th.npages * sizeof *pr + (size_t)th.blen;
	if (ok) {
		pr = (const struct tab_prec *)(img + sizeof th);
		blob = img + sizeof th + (size_t)th.npages * sizeof *pr;
	}
	int dr = ok ? tab_dr_file(path) : 0;
	if (dr && ok && th.npages)
		eprintf("ydkd-xnu: 書き換えずに debug register で受ける: %s (%u ページ)\n", path, th.npages);
	for (uint32_t k = 0; ok && k < th.npages; k++)
		ok = pr[k].off % 4096 == 0 && (uint64_t)pr[k].runs + pr[k].nruns <= th.blen &&
		     tab_runs_ok(blob + pr[k].runs, pr[k].nruns);
	/* 広げる (書き換えの無いファイルの表は 0 枚。その時は広げない: grow は 0 個を頼むと NULL のまま返す) */
	if (ok && th.npages) {
		struct tpage *tp = grow(tpages, &tpcap, ntpages + th.npages, sizeof *tpages);
		if (tp)
			tpages = tp;
		struct pageidx *px = tp ? grow(*tab, cap, *n + th.npages, sizeof **tab) : NULL;
		if (px)
			*tab = px;
		ok = tp != NULL && px != NULL && ntpages + th.npages < PIDX_TAB;
	}
	if (ok && th.blen) {
		uint8_t *tb = grow(tblob, &tbcap, tblen + th.blen, 1);
		if (tb)
			tblob = tb;
		ok = tb != NULL;
	}
	if (ok) {
		if (th.npages)
			pp_size_note(th.size);
		if (th.blen)
			memcpy(tblob + tblen, blob, th.blen);
		for (uint32_t k = 0; k < th.npages; k++) {
			tpages[ntpages] = (struct tpage){pr[k].off, th.size, pr[k].h1, pr[k].h2, (uint32_t)tblen + pr[k].runs, pr[k].nruns, (uint32_t)dr,
				(uint32_t)((th.pad & 0x0f) == 1 ? gsabs_runs(blob + pr[k].runs, pr[k].nruns, NULL, NULL, 0) : 0)};
			(*tab)[(*n)++] = (struct pageidx){pr[k].h1, pr[k].off, PIDX_TAB | (uint32_t)ntpages, 0};
			ntpages++;
		}
		tblen += th.blen;
		*key = th.key;
		*size = th.size;
	}
	return ok;
}

static int tab_read(const char *path, struct pageidx **tab, size_t *n, size_t *cap, uint64_t *key, uint64_t *size)
{
	FILE *fp = fopen(path, "rb");
	if (!fp)
		return 0;
	uint8_t *img = NULL;
	long len = -1;
	if (fseek(fp, 0, SEEK_END) == 0 && (len = ftell(fp)) > 0 && fseek(fp, 0, SEEK_SET) == 0) {
		img = malloc((size_t)len);
		if (img && fread(img, 1, (size_t)len, fp) != (size_t)len) {
			free(img);
			img = NULL;
		}
	}
	fclose(fp);
	int ok = img && tab_read_mem(path, img, (size_t)len, tab, n, cap, key, size);
	free(img);
	return ok;
}
/* 表を読んで、起動の索引 (pidx) と取り込みの鍵に足す (起動の時、1 つのスレッドで) */
static struct {
	uint64_t key, size;
	char name[96];
	volatile LONG seen;
} dsckeys[64];
static int ndsckeys;

/* 頭 4KB と大きさと名前が、共有キャッシュの表 (<鍵>-<大きさ>-<名前>.ydktab) のどれかと合うか (hostfs_dsc_find の写しの無い組) */
static int dsckey_match(const uint8_t *head, uint64_t size, const char *base)
{
	uint64_t kh = page_hash(head);
	size_t bl = strlen(base);
	for (int d = 0; d < ndsckeys; d++) {
		const char *dn = strchr(dsckeys[d].name, '-');
		dn = dn ? strchr(dn + 1, '-') : NULL;
		if (dsckeys[d].key == kh && dsckeys[d].size == size && dn && !strncmp(dn + 1, base, bl) && !strcmp(dn + 1 + bl, ".ydktab"))
			return 1;
	}
	return 0;
}

/*
 * ページ 0 枚の表 (書き換えの無いファイルの印。頭だけの 48 バイト) は、起動の時に開かず、そのファイルを初めて引いた時に開いて確かめる
 * (既定。環境変数 YDK_TAB_LAZY=0 で前の形 = 起動の時に全部を読む)。12-25: rtpatch の 6,655 個のうち 6,504 個がこれで、Windows の
 * キャッシュに無いと、開いて読むだけで 6.5 秒かかり、ゲストの起動をその分待たせていた。鍵 (頭 4KB のハッシュと大きさ) は名前にある。
 * lazytabs は walk_patch (起動の 1 つのスレッド) で足して rt_keys_init で並べ、その後は done のほかは変えない
 */
static struct lazytab {
	uint64_t h, size;
	char *path;
	volatile LONG done; /* 確かめた (使えたら鍵は rtkeys に足してある) */
} *lazytabs;
static size_t nlazytabs, lazycap;

static int cmp_lazytab(const void *a, const void *b)
{
	const struct lazytab *x = a, *y = b;
	if (x->h != y->h)
		return x->h < y->h ? -1 : 1;
	return x->size < y->size ? -1 : x->size > y->size;
}

/* 後で開く表として覚えたら 1。ページのある表、共有キャッシュの表 (dsckeys に要る)、名前から鍵の読めない表は 0 (今読む) */
static int tab_lazy_add(const char *path, const char *name, uint64_t len)
{
	const char *e = getenv("YDK_TAB_LAZY");
	if (len != sizeof(struct tab_head) || (e && *e == '0') || strstr(name, "shared_cache"))
		return 0;
	/* <16 進 16 桁>-<大きさ>-<名前>.ydktab (rt_begin) */
	if (strspn(name, "0123456789abcdef") != 16 || name[16] != '-')
		return 0;
	size_t nd = strspn(name + 17, "0123456789");
	if (nd == 0 || nd > 19 || name[17 + nd] != '-')
		return 0;
	struct lazytab *n = grow(lazytabs, &lazycap, nlazytabs + 1, sizeof *lazytabs);
	if (!n)
		return 0;
	lazytabs = n;
	char *p = _strdup(path);
	if (!p)
		return 0;
	lazytabs[nlazytabs++] = (struct lazytab){strtoull(name, NULL, 16), strtoull(name + 17, NULL, 10), p, 0};
	return 1;
}

static void tab_load(const char *path)
{
	uint64_t key = 0, size = 0;
	if (!tab_read(path, &pidx, &npidx, &pidx_cap, &key, &size)) {
		InterlockedIncrement64(&tab_stale);
		return;
	}
	struct tabkey *k = grow(tabkeys, &tkcap, ntabkeys + 1, sizeof *tabkeys);
	if (k) {
		tabkeys = k;
		tabkeys[ntabkeys++] = (struct tabkey){key, size};
	}
	/* 共有キャッシュの表: ゲストが引いた時に 1 度だけ名前を出す (rt_begin。写しを消す前に、そのキャッシュが使われるかを見る) */
	const char *bn = strrchr(path, '\\');
	bn = bn ? bn + 1 : path;
	if (strstr(bn, "shared_cache") && ndsckeys < 64) {
		dsckeys[ndsckeys].key = key;
		dsckeys[ndsckeys].size = size;
		snprintf(dsckeys[ndsckeys].name, sizeof dsckeys[ndsckeys].name, "%s", bn);
		ndsckeys++;
	}
	WIN32_FILE_ATTRIBUTE_DATA a;
	if (GetFileAttributesExA(path, GetFileExInfoStandard, &a))
		InterlockedAdd64(&tab_bytes, (LONG64)a.nFileSizeLow);
	InterlockedIncrement64(&tab_files);
}

/*
 * files[fi] (調べ終えたファイル) の表を f->win の横 (名前.ydktab) に書く。書き換えのあるページを元のファイルから読み、
 * apply_patches の結果と比べた違いを並びにする。書いた表を読み直し、全部のページで並びを当てた結果が apply_patches の
 * 結果とバイト単位で同じことを確かめる。書いたページの数か -1
 */
/* 細かい時間 (ms)。QueryPerformanceFrequency は起動の間変わらない (todo の firstfast) */
static double qpc_ms(LARGE_INTEGER a, LARGE_INTEGER b)
{
	static LARGE_INTEGER f;
	if (!f.QuadPart)
		QueryPerformanceFrequency(&f);
	return (double)(b.QuadPart - a.QuadPart) * 1000.0 / (double)f.QuadPart;
}

static char *rt_dir, *rt_fast; /* 下の --rtpatch の置き場と、取り込みの途中のファイルの速い置き場 (hostfs_set_rtpatch) */

/*
 * 表 (.ydktab) のパス: ファイル win の後ろに suffix。win が途中の置き場 (rt_fast) にあれば、表は rtpatch (rt_dir) に書く
 * (途中のファイルは調べた後に消すが、表は残す)。入りきれば 1
 */
static int tab_path(const char *win, const char *suffix, char *out, size_t cap)
{
	size_t fl = rt_fast ? strlen(rt_fast) : 0;
	if (fl && rt_dir && !_strnicmp(win, rt_fast, fl) && win[fl] == '\\')
		return (size_t)snprintf(out, cap, "%s%s%s", rt_dir, win + fl, suffix) < cap;
	return (size_t)snprintf(out, cap, "%s%s", win, suffix) < cap;
}

/*
 * 取り込みの途中の中身をメモリに持つ (既定。環境変数 YDK_INGEST_MEM=0 でファイル)。12-06、todo の firstfast: rtpatch が USB の
 * HDD で、途中のファイルを作る、名前を変える、消すのにプロセスの起動を待たせていた (20261206-125046: 1 MB 未満でも送る 77 ms の
 * うち 72 ms と、消す 11 ms)。元のファイルを残す形 (YDK_RTPATCH_BIN=1) では使わない
 */
static int ingest_mem_on(void)
{
	static volatile LONG v = -1;
	if (v < 0) {
		const char *e = getenv("YDK_INGEST_MEM");
		const char *bin = getenv("YDK_RTPATCH_BIN");
		InterlockedExchange(&v, !(e && *e == '0') && !(bin && *bin == '1'));
	}
	return v > 0;
}

/*
 * 表の書き出しを裏の 1 本のスレッドに任せる (既定。環境変数 YDK_TAB_DEFER=0 でその場で書く)。12-06、todo の firstfast: 表を書くのに
 * 1 MB 未満でも中央 51 ms かかり (20261206-125046)、そのプロセスの起動を待たせていた。表は確かめて索引に足してから書くので、書く前に
 * ydkd-xnu が終われば次の起動で取り込み直すだけ。置き場のサイトを持つ表は、gsabs.bin を先に書いてから書く (表が gsabs.bin に無い
 * id を持たないように)
 */
static int tab_defer_on(void)
{
	static volatile LONG v = -1;
	if (v < 0) {
		const char *e = getenv("YDK_TAB_DEFER");
		InterlockedExchange(&v, !(e && *e == '0'));
	}
	return v > 0;
}

/*
 * 表のファイルを書く: path.tmp に書いて path に名前を変える。書ければ 1。書けなければ 0 で、Windows のエラーの番号を tab_put_err に。
 * 書いたばかりのファイルはほかのプロセス (ウイルスの検査など) が開いていることがあり、名前の変更が断られる (20261206-130916 で
 * 337 個のうち 7 個): 断られたら少し待ってやり直す
 */
static volatile DWORD tab_put_err;
static int tab_file_put(const char *path, const uint8_t *img, size_t len)
{
	char tmp[MAX_PATH * 2 + 24];
	if ((size_t)snprintf(tmp, sizeof tmp, "%s.tmp", path) >= sizeof tmp)
		return 0;
	FILE *fp = fopen(tmp, "wb");
	int ok = fp && fwrite(img, 1, len, fp) == len;
	DWORD e = ok ? 0 : GetLastError();
	if (fp && fclose(fp) != 0)
		ok = 0;
	for (int t = 0; ok && t < 10; t++) {
		if (MoveFileExA(tmp, path, MOVEFILE_REPLACE_EXISTING))
			return 1;
		e = GetLastError();
		if (e != ERROR_SHARING_VIOLATION && e != ERROR_ACCESS_DENIED && e != ERROR_LOCK_VIOLATION)
			break;
		Sleep(10 * (t + 1));
	}
	tab_put_err = e;
	DeleteFileA(tmp);
	return 0;
}

/* その場で書く (置き場のサイトを持つ表は gsabs.bin を先に) */
static int tab_put_now(const char *path, const uint8_t *img, size_t len, int gs)
{
	if (gs && gsabs_save() < 0) {
		eprintf("ydkd-xnu: gsabs.bin を書けないので表を書かない (次の起動で取り込み直す): %s\n", path);
		return 0;
	}
	if (!tab_file_put(path, img, len)) {
		eprintf("ydkd-xnu: 表を書けない (次の起動で取り込み直す): %s (err=%lu)\n", path, (unsigned long)tab_put_err);
		return 0;
	}
	return 1;
}

struct tabw_job {
	struct tabw_job *next;
	char *path;
	uint8_t *img;
	size_t len;
	int gs, tries;
};
static SRWLOCK tabw_lock = SRWLOCK_INIT;
static CONDITION_VARIABLE tabw_cv = CONDITION_VARIABLE_INIT, tabw_idle = CONDITION_VARIABLE_INIT;
static struct tabw_job *tabw_head, *tabw_tail;
static int tabw_busy, tabw_started;
static volatile LONG64 tabw_done, tabw_fail;

static DWORD WINAPI tabw_thread(void *arg)
{
	(void)arg;
	for (;;) {
		AcquireSRWLockExclusive(&tabw_lock);
		while (!tabw_head)
			SleepConditionVariableSRW(&tabw_cv, &tabw_lock, INFINITE, 0);
		struct tabw_job *j = tabw_head;
		tabw_head = j->next;
		if (!tabw_head)
			tabw_tail = NULL;
		tabw_busy = 1;
		ReleaseSRWLockExclusive(&tabw_lock);
		int ok = tab_put_now(j->path, j->img, j->len, j->gs);
		if (!ok && tab_put_err == ERROR_SHARING_VIOLATION && j->tries < 3) {
			/* ほかのプロセスが開いている (ウイルスの検査など。20261206-132753 で 2 個): 列の後ろに回し、少し待ってから書き直す */
			j->tries++;
			Sleep(200);
			AcquireSRWLockExclusive(&tabw_lock);
			j->next = NULL;
			if (tabw_tail)
				tabw_tail->next = j;
			else
				tabw_head = j;
			tabw_tail = j;
			tabw_busy = 0;
			ReleaseSRWLockExclusive(&tabw_lock);
			continue;
		}
		InterlockedIncrement64(ok ? &tabw_done : &tabw_fail);
		free(j->path);
		free(j->img);
		free(j);
		AcquireSRWLockExclusive(&tabw_lock);
		tabw_busy = 0;
		if (!tabw_head)
			WakeAllConditionVariable(&tabw_idle);
		ReleaseSRWLockExclusive(&tabw_lock);
	}
	return 0;
}

/* 表を裏で書く。img は書き手が持つ (書いたら free) */
static void tab_put_later(const char *path, uint8_t *img, size_t len, int gs)
{
	struct tabw_job *j = malloc(sizeof *j);
	char *p = _strdup(path);
	AcquireSRWLockExclusive(&tabw_lock);
	if (!tabw_started) {
		HANDLE th = CreateThread(NULL, 0, tabw_thread, NULL, 0, NULL);
		if (th) {
			SetThreadPriority(th, THREAD_PRIORITY_BELOW_NORMAL);
			CloseHandle(th);
			tabw_started = 1;
		}
	}
	if (!j || !p || !tabw_started) {
		ReleaseSRWLockExclusive(&tabw_lock);
		free(j);
		free(p);
		tab_put_now(path, img, len, gs); /* 裏に回せない: その場で */
		free(img);
		return;
	}
	j->next = NULL;
	j->path = p;
	j->img = img;
	j->len = len;
	j->gs = gs;
	j->tries = 0;
	if (tabw_tail)
		tabw_tail->next = j;
	else
		tabw_head = j;
	tabw_tail = j;
	WakeConditionVariable(&tabw_cv);
	ReleaseSRWLockExclusive(&tabw_lock);
}

static int dsctab_check_on(void);
static volatile LONG64 dsck_same, dsck_diff, dsck_onlycopy, dsck_onlytab;

/* 裏で書き残した表を書き終えるまで待つ (ydkd-xnu が終わる前。ms まで) */
void hostfs_tab_flush(unsigned ms)
{
	ULONGLONG t0 = GetTickCount64();
	AcquireSRWLockExclusive(&tabw_lock);
	while ((tabw_head || tabw_busy) && GetTickCount64() - t0 < ms)
		SleepConditionVariableSRW(&tabw_idle, &tabw_lock, 200, 0);
	int left = tabw_head || tabw_busy;
	ReleaseSRWLockExclusive(&tabw_lock);
	if (dsctab_check_on())
		eprintf("ydkd-xnu: 写しの道と表の道の比べ (YDK_DSCTAB_CHECK): 同じ %lld、違う %lld、写しの道だけ %lld、表の道だけ %lld\n", (long long)dsck_same,
			(long long)dsck_diff, (long long)dsck_onlycopy, (long long)dsck_onlytab);
	if (tabw_done || tabw_fail || left)
		eprintf("ydkd-xnu: 裏で書いた表 %lld 個 (書けなかった %lld)%s\n", (long long)tabw_done, (long long)tabw_fail,
			left ? "。書き終わらないまま終わる (残りは次の起動で取り込み直す)" : "");
}

static long tab_ingest_img(const char *path, const uint8_t *img, size_t len);

/*
 * ファイル fi の表を作る。live (取り込みの時): 確かめた表を索引に足し、ディスクへは裏で書く (tab_defer_on)。live でない (起動の時の
 * tab_compact_all): その場で書くだけ。表のページの数か -1
 */
static long tab_write(uint32_t fi, uint64_t key, char *err, size_t errlen, int live, const char *outpath)
{
	struct hfile *f = &files[fi];
	struct tab_prec *pr = NULL;
	size_t npr = 0, prcap = 0;
	uint8_t *blob = NULL;
	size_t blen = 0, bcap = 0;
	uint8_t orig[4096], pat[4096];
	uint64_t last = UINT64_MAX;
	long r = -1;
	uint8_t *img = NULL; /* 表のファイルの中身 */
	size_t ilen = 0;
	for (size_t k = 0; k < f->npt; k++) {
		uint64_t a = f->pt[k].off & ~4095ull, b = (f->pt[k].off + f->pt[k].len - 1) & ~4095ull;
		for (uint64_t pgoff = a; pgoff <= b; pgoff += 4096) {
			if (pgoff == last)
				continue;
			last = pgoff;
			uint64_t got = 0;
			memset(orig, 0, sizeof orig);
			if (read_at(f->h, pgoff, orig, sizeof orig, &got) < 0) {
				snprintf(err, errlen, "%s: 読めない", f->win);
				goto out;
			}
			memcpy(pat, orig, sizeof pat);
			apply_patches(f, pgoff, pat, sizeof pat);
			struct tab_prec *np = grow(pr, &prcap, npr + 1, sizeof *pr);
			if (!np)
				goto nomem;
			pr = np;
			uint32_t start = (uint32_t)blen;
			for (uint32_t i = 0; i < 4096;) {
				if (orig[i] == pat[i]) {
					i++;
					continue;
				}
				/* 違う所の並び。4 バイト以内のすき間の先がまた違えばつなぐ (見出し 4 バイトを省く) */
				uint32_t j = i;
				while (j < 4096) {
					if (orig[j] != pat[j]) {
						j++;
						continue;
					}
					uint32_t g = j;
					while (g < 4096 && g - j < 4 && orig[g] == pat[g])
						g++;
					if (g < 4096 && g - j < 4 && orig[g] != pat[g]) {
						j = g;
						continue;
					}
					break;
				}
				uint16_t o = (uint16_t)i, l = (uint16_t)(j - i);
				uint8_t *nb = grow(blob, &bcap, blen + 4 + l, 1);
				if (!nb)
					goto nomem;
				blob = nb;
				memcpy(blob + blen, &o, 2);
				memcpy(blob + blen + 2, &l, 2);
				memcpy(blob + blen + 4, pat + i, l);
				blen += 4 + (size_t)l;
				i = j;
			}
			pr[npr++] = (struct tab_prec){pgoff, page_hash(orig), page_hash2(orig), start, (uint32_t)(blen - start)};
		}
	}
	{
		char path[MAX_PATH * 2 + 16];
		if (outpath ? (size_t)snprintf(path, sizeof path, "%s", outpath) >= sizeof path : !tab_path(f->win, ".ydktab", path, sizeof path)) {
			snprintf(err, errlen, "%s: パスが長すぎる", f->win);
			goto out;
		}
		struct tab_head th = {.magic = {0}, .gen = GEN_VERSION, .teb = YDK_TSD_TEB_OFF, .gs = (uint8_t)gs_enabled(),
			.sc = (uint8_t)sys_enabled(), .si = (uint8_t)sidt_enabled(), .size = f->size, .key = key,
			.npages = (uint32_t)npr, .blen = (uint32_t)blen,
			/* 置き場のサイトを持つ表: 印 YDKTAB02、pad 1 と gsabs.bin の世代。モードを切って作った表で置き場で受けられた int3 がある: pad 2 */
			.pad = f->gsabs_used ? 1 : (!gsabs_on() && f->gsabs_could ? 2 : 0), .pad2 = f->gsabs_used ? gsabs_gen : 0};
		memcpy(th.magic, f->gsabs_used ? TAB_MAGIC_ABS : TAB_MAGIC, 8);
		{
			/* 共有キャッシュのファイルの表: 印と、YDK_GS_MOVE で作ったか (tab_head_ok が今の切り替えと比べる) */
			uint8_t m7[8] = {0};
			uint64_t g7 = 0;
			if (read_at(f->h, 0, m7, 7, &g7) == 0 && g7 == 7 && !memcmp(m7, "dyld_v1", 7))
				th.pad |= TAB_PAD_DSC | (gsmove_enabled() ? TAB_PAD_GM : 0);
		}
		/* 表のファイルの中身をメモリに組み立てる (書くのはその場か、裏の書き手) */
		ilen = sizeof th + npr * sizeof *pr + blen;
		img = malloc(ilen);
		if (!img)
			goto nomem;
		memcpy(img, &th, sizeof th);
		if (npr)
			memcpy(img + sizeof th, pr, npr * sizeof *pr);
		if (blen)
			memcpy(img + sizeof th + npr * sizeof *pr, blob, blen);
		int defer = live && tab_defer_on();
		if (!defer && !tab_file_put(path, img, ilen)) {
			snprintf(err, errlen, "%s: 表を書けない (err=%lu)", path, (unsigned long)tab_put_err);
			goto out;
		}
		/*
		 * 確かめ: 表の中身を解いて当てた結果が apply_patches と同じ (前は書いたファイルを読み直した)。解いた分は tpages / tblob の
		 * 後ろを借りるので、page_patch と重ならないよう錠の中で (取り込みの時はほかの CPU が page_patch を呼ぶ)
		 */
		AcquireSRWLockExclusive(&page_patch_lock);
		struct pageidx *chk = NULL;
		size_t nchk = 0, ccap = 0;
		size_t tp0 = ntpages, tb0 = tblen;
		uint64_t k2 = 0, s2 = 0;
		if (!tab_read_mem(path, img, ilen, &chk, &nchk, &ccap, &k2, &s2) || nchk != npr || k2 != key || s2 != f->size) {
			free(chk);
			ntpages = tp0, tblen = tb0;
			ReleaseSRWLockExclusive(&page_patch_lock);
			if (!defer)
				DeleteFileA(path);
			snprintf(err, errlen, "%s: 書いた表が読めない", path);
			goto out;
		}
		for (size_t k = 0; k < nchk; k++) {
			const struct tpage *t = &tpages[chk[k].file & ~PIDX_TAB];
			uint64_t got = 0;
			memset(orig, 0, sizeof orig);
			if (read_at(f->h, t->off, orig, sizeof orig, &got) < 0 || page_hash(orig) != t->h1 || page_hash2(orig) != t->h2) {
				r = -2;
				break;
			}
			memcpy(pat, orig, sizeof pat);
			apply_patches(f, t->off, pat, sizeof pat);
			tab_apply(tblob + t->runs, t->nruns, orig);
			if (memcmp(orig, pat, sizeof pat)) {
				r = -2;
				break;
			}
		}
		free(chk);
		ntpages = tp0, tblen = tb0; /* 確かめのために解いた分は捨てる (使う時は下の tab_ingest_img か、起動の時の tab_load) */
		ReleaseSRWLockExclusive(&page_patch_lock);
		if (r == -2) {
			if (!defer)
				DeleteFileA(path);
			snprintf(err, errlen, "%s: 表を当てた結果が元の書き換えと違う", path);
			r = -1;
			goto out;
		}
		/* 取り込みの時: 索引に今足す (前は書いたファイルを tab_ingest で読み直した) */
		if (live && tab_ingest_img(path, img, ilen) < 0) {
			if (!defer)
				DeleteFileA(path);
			snprintf(err, errlen, "%s: 表を索引に足せない", path);
			goto out;
		}
		if (defer) {
			tab_put_later(path, img, ilen, f->gsabs_used);
			img = NULL; /* 書き手が持つ */
		}
		r = (long)npr;
	}	goto out;
nomem:
	snprintf(err, errlen, "表のメモリが足りない");
out:
	free(pr);
	free(blob);
	free(img);
	return r;
}

/* YDK_PERF: 取り込みの段ごとの回数と時間 (rdtsc): BEGIN、WRITE、END、ABORT */
static volatile LONG64 perf_ing_n[4], perf_ing_t[4];

/*
 * CPU が複数だと、同じページを 2 つの CPU が同時にここへ持ってくる (soft fault の vm_fault_enter_prepare は VM の
 * object の錠を共有で持つだけ。2 CPU の Recovery の起動で実際に重なった)。片方が書き換えた後に、もう片方が元の中身を
 * 書き戻すと、先に走り出したプロセスが書き換える前の syscall などを踏むので、全体を 1 つずつにし、書き換えた
 * ページは手元で作ってから 1 度で写す (走っているページに元の中身を読み込まない)
 */
static SRWLOCK page_patch_lock = SRWLOCK_INIT;

/*
 * 取り込んだファイルの表 (tab_write が書いたもの) を読み、索引に混ぜる (取り込みの時。ほかの CPU が page_patch を
 * 呼ぶので錠の中で)。足したページの数か -1
 */
static long tab_ingest_img(const char *path, const uint8_t *img, size_t len)
{
	AcquireSRWLockExclusive(&page_patch_lock);
	struct pageidx *tab = NULL;
	size_t ntab = 0, tcap = 0;
	uint64_t key = 0, size = 0;
	long r = -1;
	if (img ? tab_read_mem(path, img, len, &tab, &ntab, &tcap, &key, &size) : tab_read(path, &tab, &ntab, &tcap, &key, &size)) {
		r = (long)ntab;
		if (ntab) {
			qsort(tab, ntab, sizeof *tab, cmp_pidx);
			struct pageidx *n = grow(pidx, &pidx_cap, npidx + ntab, sizeof *pidx);
			if (n) {
				pidx = n;
				size_t a = npidx, b = ntab, o = npidx + ntab; /* 後ろから並べて混ぜる */
				while (b > 0) {
					if (a > 0 && pidx[a - 1].hash > tab[b - 1].hash)
						pidx[--o] = pidx[--a];
					else
						pidx[--o] = tab[--b];
				}
				npidx += ntab;
			} else {
				r = -1;
			}
		}
		InterlockedIncrement64(&tab_files);
	}
	ReleaseSRWLockExclusive(&page_patch_lock);
	free(tab);
	return r;
}

#define PP_MISS (-1) /* page_patch_locked: 表に無い */
static int32_t page_patch_locked(uint8_t *p, uint64_t fileoff, uint64_t filesize, uint64_t h);
static int page_patch_has(uint64_t fileoff, uint64_t filesize, uint64_t h);
static int32_t page_patch_scan(const uint8_t *p);
static int rt_keys_init(char *err, size_t errlen);
static void tab_compact_all(void);
static void dsc_tab_start(void);
static void dsc_manifest_load_all(void);

/* YDK_PERF: 呼ばれた数、書き換えた数、錠を待った時間と持った時間 (rdtsc) */
static volatile LONG64 perf_pp_n, perf_pp_hit, perf_pp_wait, perf_pp_hold;
static volatile LONG64 perf_pp_size; /* ファイルの大きさの印だけで「表に無い」と分かった数 */
static volatile LONG64 perf_ing_arch; /* x86_64 の分が無いので取り込まなかった数 (rt_begin) */

/*
 * 表に無いページの近道 (既定。環境変数 YDK_PATCH_FAST=0 で前の形 = どのページもハッシュを取り、排他の錠の中で引いてなめる)。12-25:
 * 前は 1 つの排他の錠の中で、二分探索と、syscall の形を探す 4KB のなめをしていた。arm64 のゲストの実行ページはほとんどが表に無い
 * ページなのに、全部の CPU がここで並んでいた
 */
static int pp_fast_on(void)
{
	static volatile LONG v = -1;
	if (v < 0) {
		const char *e = getenv("YDK_PATCH_FAST");
		InterlockedExchange(&v, !(e && *e == '0'));
	}
	return v > 0;
}

/* 表に無いページのなめ。錠は持たずに。戻り値は page_patch_scan と同じ */
static int32_t page_patch_miss(const uint8_t *p)
{
	int32_t r = page_patch_scan(p);
	if (r == 0)
		return 0;
	/* 見つけた時だけ: ほかの CPU がこのページを書き換えている途中を見たのかもしれないので、書き終わるのを待って見直す */
	AcquireSRWLockShared(&page_patch_lock);
	r = page_patch_scan(p);
	ReleaseSRWLockShared(&page_patch_lock);
	return r;
}

int32_t hostfs_page_patch(uint64_t addr, uint64_t fileoff, uint64_t filesize)
{
	if (!npidx)
		return 0;
	/*
	 * ページのハッシュは錠の外で (12-09、todo の ppatch。シミュレーターの回で 604 万回、錠の中 16 秒)。ほかの CPU が同じページを
	 * 書き換えている最中に読んでハッシュが外れても、錠の中では表のページは 2 つ目のハッシュ、ファイルのページは元の中身と比べて
	 * 合わなければ当てないので、二重に書き換えない (前と同じく、書き換え済みのページは表に無いページとして 0 で戻る)
	 */
	uint8_t *p = (uint8_t *)(uintptr_t)addr;
	int fast = pp_fast_on();
	if (fast && !pp_size_has(filesize)) {
		if (ydk_perf) {
			InterlockedIncrement64(&perf_pp_n);
			InterlockedIncrement64(&perf_pp_size);
		}
		return page_patch_miss(p);
	}
	uint64_t h = page_hash(p);
	uint64_t t0 = ydk_perf ? __rdtsc() : 0, t1 = t0;
	if (fast) {
		/* 引くだけなら共有の錠で。当たりそうな時だけ、下で排他の錠を取って引き直す (確かめと書き換えは page_patch_locked が全部する) */
		AcquireSRWLockShared(&page_patch_lock);
		t1 = ydk_perf ? __rdtsc() : 0;
		int has = page_patch_has(fileoff, filesize, h);
		ReleaseSRWLockShared(&page_patch_lock);
		if (!has) {
			if (ydk_perf) {
				InterlockedIncrement64(&perf_pp_n);
				InterlockedAdd64(&perf_pp_wait, (LONG64)(t1 - t0));
				InterlockedAdd64(&perf_pp_hold, (LONG64)(__rdtsc() - t1));
			}
			return page_patch_miss(p);
		}
	}
	AcquireSRWLockExclusive(&page_patch_lock);
	t1 = ydk_perf ? __rdtsc() : 0;
	int32_t r = page_patch_locked(p, fileoff, filesize, h);
	if (r == PP_MISS)
		r = page_patch_scan(p);
	ReleaseSRWLockExclusive(&page_patch_lock);
	if (ydk_perf) {
		InterlockedIncrement64(&perf_pp_n);
		if (r == 1)
			InterlockedIncrement64(&perf_pp_hit);
		InterlockedAdd64(&perf_pp_wait, (LONG64)(t1 - t0));
		InterlockedAdd64(&perf_pp_hold, (LONG64)(__rdtsc() - t1));
	}
	return r;
}

void hostfs_perf_dump(double tsc_per_us)
{
	double tpm = tsc_per_us * 1000.0;
	if (gsabs_on())
		eprintf("ydkd-xnu: perf: 低い番地の置き場: サイトを覚えから引いたページ %lld、なめて見つけたページ %lld、足したサイト %u\n",
			(long long)gsabs_by_note, (long long)gsabs_by_scan, gsabs_n);
	eprintf("ydkd-xnu: perf: page_patch %lld 回 (書き換えた %lld)、錠待ち %.1f ms、錠の中 %.1f ms、大きさだけで済んだ %lld 回\n", (long long)perf_pp_n,
		(long long)perf_pp_hit, (double)perf_pp_wait / tpm, (double)perf_pp_hold / tpm, (long long)perf_pp_size);
	eprintf("ydkd-xnu: perf: 取り込み (code_ingest) の段: BEGIN %lld 回 %.1f ms、WRITE %lld 回 %.1f ms、END %lld 回 %.1f ms、ABORT %lld 回、x86_64 の分が無く取り込まない %lld 回\n",
		(long long)perf_ing_n[0], (double)perf_ing_t[0] / tpm, (long long)perf_ing_n[1], (double)perf_ing_t[1] / tpm,
		(long long)perf_ing_n[2], (double)perf_ing_t[2] / tpm, (long long)perf_ing_n[3], (long long)perf_ing_arch);
}

/*
 * 並び (表の runs) の中の、低い番地の置き場のサイト (FF 24 25 <欄>)。ページの中の位置と id を off / id に入れ (NULL なら
 * 数えるだけ)、数を返す。並びは表のバイトなので、欄の番地の形をしていればこちらのサイト
 */
static int gsabs_runs(const uint8_t *runs, uint32_t nruns, uint16_t *off, uint32_t *id, int max)
{
	int n = 0;
	uint32_t i = 0;
	while (i + 4 <= nruns) {
		uint16_t o, l;
		memcpy(&o, runs + i, 2);
		memcpy(&l, runs + i + 2, 2);
		const uint8_t *b = runs + i + 4;
		for (uint32_t j = 0; j + 7 <= l; j++) {
			if (b[j] != 0xff || b[j + 1] != 0x24 || b[j + 2] != 0x25)
				continue;
			uint32_t cell;
			memcpy(&cell, b + j + 3, 4);
			if (cell < GSABS_TPTR || cell >= GSABS_TPTR + 8ull * gsabs_n || (cell - GSABS_TPTR) % 8)
				continue;
			if (off && n < max) {
				off[n] = (uint16_t)(o + j);
				id[n] = (uint32_t)((cell - GSABS_TPTR) / 8);
			}
			n++;
			j += 6;
		}
		i += 4 + l;
	}
	return n;
}

/* 書き換えた物理ページ (ページの番号) → 表のページ (tpages の番号)。page_patch の錠の中で足す。埋まったら足さない (大きく出す) */
#define GSABS_PAH (1u << 20)
static struct gsabs_pa {
	uint64_t pg; /* ページの番号 + 1 (0 は空き) */
	uint32_t tp;
} *gsabs_pa;
static volatile LONG gsabs_pa_full;

static void gsabs_note(uint64_t pa, uint32_t tp)
{
	if (!gsabs_pa && !(gsabs_pa = calloc(GSABS_PAH, sizeof *gsabs_pa)))
		return;
	uint64_t pg = (pa >> 12) + 1;
	uint32_t h = (uint32_t)((pg * 0x9e3779b97f4a7c15ull) >> 44) & (GSABS_PAH - 1);
	for (uint32_t k = 0; k < GSABS_PAH; k++) {
		struct gsabs_pa *e = &gsabs_pa[(h + k) & (GSABS_PAH - 1)];
		if (e->pg == pg || e->pg == 0) {
			e->pg = pg;
			e->tp = tp;
			return;
		}
	}
	if (!InterlockedExchange(&gsabs_pa_full, 1))
		eprintf("ydkd-xnu: 低い番地の置き場: 物理ページの表が埋まった。足せないページのサイトは SIGSEGV になる\n");
}

int hostfs_gsabs_sites(uint64_t pa, uint16_t *off, uint32_t *id, uint8_t *len, int max)
{
	if (!gsabs_on())
		return 0;
	pa &= ~0xfffull;
	uint64_t pg = (pa >> 12) + 1;
	uint32_t h = (uint32_t)((pg * 0x9e3779b97f4a7c15ull) >> 44) & (GSABS_PAH - 1);
	int n = 0;
	AcquireSRWLockShared(&page_patch_lock);
	for (uint32_t k = 0; gsabs_pa && k < GSABS_PAH; k++) {
		const struct gsabs_pa *e = &gsabs_pa[(h + k) & (GSABS_PAH - 1)];
		if (e->pg == 0)
			break;
		if (e->pg != pg)
			continue;
		const struct tpage *t = &tpages[e->tp];
		n = gsabs_runs(tblob + t->runs, t->nruns, off, id, max);
		if (n > max) {
			static volatile LONG over;
			if (!InterlockedExchange(&over, 1))
				eprintf("ydkd-xnu: 低い番地の置き場: 1 ページのサイトが %d か所で上限 %d を超えた。超えた分は SIGSEGV になる\n", n, max);
			n = max;
		}
		/* 今のページの中身がそのサイトか (物理ページは別の中身に使い回される) */
		const uint8_t *p = (const uint8_t *)(uintptr_t)(YDK_PHYSMAP_BASE + pa);
		for (int i = 0; i < n; i++) {
			uint32_t cell = (uint32_t)(GSABS_TPTR + 8ull * id[i]);
			uint8_t want[7] = {0xff, 0x24, 0x25};
			memcpy(want + 3, &cell, 4);
			if (off[i] + 7u > 4096 || memcmp(p + off[i], want, 7)) {
				n = 0;
				break;
			}
			len[i] = gsabs_len[id[i]];
		}
		break;
	}
	ReleaseSRWLockShared(&page_patch_lock);
	if (n > 0) {
		InterlockedIncrement64(&gsabs_by_note);
		return n;
	}
	/*
	 * 覚えが無い (か中身が合わない): ページを直になめる。サイトは FF 24 25 <欄> の後に、命令の長さまで int3 が続く形
	 * (gs_rewrite。syscall の sys_abs は最後が cc 90)。欄は置き場の番地で id は足したもの。ゲストのコードがこの形で 0x50000000 台を指すことは無い
	 */
	const uint8_t *q = (const uint8_t *)(uintptr_t)(YDK_PHYSMAP_BASE + pa);
	uint32_t nid = gsabs_n;
	for (uint32_t j = 0; j + 7 <= 4096; j++) {
		if (q[j] != 0xff || q[j + 1] != 0x24 || q[j + 2] != 0x25)
			continue;
		uint32_t cell;
		memcpy(&cell, q + j + 3, 4);
		if (cell < GSABS_TPTR || cell >= GSABS_TPTR + 8ull * nid || (cell - GSABS_TPTR) % 8)
			continue;
		uint32_t i = (uint32_t)((cell - GSABS_TPTR) / 8);
		uint8_t l = gsabs_len[i];
		if (l < 7 || j + l > 4096)
			continue;
		/* 埋めは int3。syscall のサイト (sys_abs) は最後が int3; nop (cc 90) */
		int pad = 1;
		for (uint32_t k = 7; k < l; k++)
			pad &= q[j + k] == 0xcc || (k == l - 1u && l >= 9 && q[j + k] == 0x90 && q[j + k - 1] == 0xcc);
		if (!pad)
			continue;
		if (n < max) {
			off[n] = (uint16_t)j;
			id[n] = i;
			len[n] = l;
			n++;
		}
		j += l - 1;
	}
	if (n > 0 && InterlockedIncrement64(&gsabs_by_scan) <= 10)
		eprintf("ydkd-xnu: 低い番地の置き場: 覚えに無いページでサイトを見つけた (物理 %#llx、%d か所)\n", (unsigned long long)pa, n);
	return n;
}

/*
 * 写しの道と表の道の比べ (環境変数 YDK_DSCTAB_CHECK=1。12-06、共有キャッシュの元の写しを消す前の確かめ)。同じページを、元の写しを
 * 読んで当てる道と、表 (.ydktab) で当てる道の両方で当て、結果のバイトを比べて数える (page_patch_lock の中で)
 */
static volatile LONG64 dsck_same, dsck_diff, dsck_onlycopy, dsck_onlytab;
static int dsctab_check_on(void)
{
	static volatile LONG v = -1;
	if (v < 0) {
		const char *e = getenv("YDK_DSCTAB_CHECK");
		InterlockedExchange(&v, e && *e == '1');
	}
	return v > 0;
}
static void dsctab_check(const uint8_t *p, uint64_t fileoff, uint64_t filesize, size_t lo, uint64_t h)
{
	uint8_t a[4096], b[4096];
	int ha = 0, hb = 0;
	uint64_t h2 = page_hash2(p);
	for (size_t i = lo; i < npidx && pidx[i].hash == h; i++) {
		if (pidx[i].file & PIDX_TAB) {
			const struct tpage *t = &tpages[pidx[i].file & ~PIDX_TAB];
			if (hb || t->dr || t->off != fileoff || t->fsize != filesize || h2 != t->h2)
				continue;
			memcpy(b, p, sizeof b);
			tab_apply(tblob + t->runs, t->nruns, b);
			hb = 1;
		} else {
			struct hfile *f = &files[pidx[i].file];
			uint64_t got = 0;
			if (ha || pidx[i].off != fileoff || f->size != filesize)
				continue;
			memset(a, 0, sizeof a);
			if (read_at(f->h, pidx[i].off, a, sizeof a, &got) < 0 || memcmp(a, p, sizeof a))
				continue;
			apply_patches(f, pidx[i].off, a, sizeof a);
			ha = 1;
		}
	}
	if (ha && hb)
		InterlockedIncrement64(memcmp(a, b, sizeof a) ? &dsck_diff : &dsck_same);
	else if (ha)
		InterlockedIncrement64(&dsck_onlycopy);
	else if (hb)
		InterlockedIncrement64(&dsck_onlytab);
}
/*
 * 書き換えたページの控え (host ops 版 44。todo の codesign)。書き換えはページキャッシュの上でするので、そのままだと read やコピー、
 * ディスクへの書き出しに書き換えた後の中身が出る。書き換えた所ごとに元と後のバイトを物理ページの番号で覚え、読む側と書き出す側が
 * 写しの上で元に戻す (hostfs_page_orig)。戻すのは、今の中身が書き換えた後のバイトと同じ所だけ。ページが別の用に回った後に古い控えを
 * 使わないように、XNU がページを解放する時に rw_map の印を下ろす (パッチ 0046)。印の無いページの控えは使わない
 */
struct undo {
	uint32_t len; /* 下の並びのバイト数 */
	uint8_t b[];  /* 位置 u16、長さ u16、元のバイト、後のバイト の並び。位置 0xffff は忘れた所 */
};
static struct undo **undo_tab; /* 物理ページの番号ごと */
static volatile uint8_t *rw_map;
static uint64_t undo_npages;
static SRWLOCK undo_lock = SRWLOCK_INIT;

volatile uint8_t *hostfs_rw_map(void)
{
	if (!rw_map) {
		undo_npages = physmem_size() >> 12;
		undo_tab = calloc(undo_npages, sizeof *undo_tab);
		uint8_t *m = calloc(undo_npages / 8 + 8, 1);
		if (!undo_tab || !m) {
			eprintf("ydkd-xnu: 書き換えの控えの表を取れない。ファイルを読むと書き換えた後の中身が見える\n");
			free(undo_tab);
			free(m);
			undo_tab = NULL;
			return NULL;
		}
		rw_map = m;
	}
	return rw_map;
}

/* ページ p (physmap の番地。まだ元の中身) を now (4KB) に書き換える直前に、違う所を控える */
static void undo_note(const uint8_t *p, const uint8_t *now)
{
	uint64_t pg = ((uint64_t)(uintptr_t)p - YDK_PHYSMAP_BASE) >> 12;
	if (!rw_map || (uint64_t)(uintptr_t)p < YDK_PHYSMAP_BASE || pg >= undo_npages)
		return; /* 物理メモリでない写し (shadow.c、dscfill.c) */
	uint8_t tmp[4096 * 4];
	uint32_t n = 0;
	for (uint32_t i = 0; i < 4096;) {
		if (!(i & 7) && !memcmp(p + i, now + i, 8)) {
			i += 8;
			continue;
		}
		if (p[i] == now[i]) {
			i++;
			continue;
		}
		/* 違いの終わり: 同じバイトが 4 つ続くまでを 1 つの所にする */
		uint32_t e = i + 1, same = 0;
		for (uint32_t k = e; k < 4096 && same < 4; k++) {
			if (p[k] == now[k]) {
				same++;
			} else {
				same = 0;
				e = k + 1;
			}
		}
		uint16_t o = (uint16_t)i, l = (uint16_t)(e - i);
		if (n + 4 + 2u * l > sizeof tmp)
			break; /* 起きない (1 つの所の後に同じバイトが 4 つ以上あるので、並びは 4096 * 2 + 4096 に収まる) */
		memcpy(tmp + n, &o, 2);
		memcpy(tmp + n + 2, &l, 2);
		memcpy(tmp + n + 4, p + i, l);
		memcpy(tmp + n + 4 + l, now + i, l);
		n += 4 + 2u * l;
		i = e;
	}
	struct undo *u = malloc(sizeof *u + n);
	if (u) {
		u->len = n;
		memcpy(u->b, tmp, n);
	}
	AcquireSRWLockExclusive(&undo_lock);
	struct undo *old = undo_tab[pg];
	undo_tab[pg] = u;
	if (u)
		__atomic_fetch_or(&rw_map[pg >> 3], (uint8_t)(1u << (pg & 7)), __ATOMIC_RELEASE);
	else
		__atomic_fetch_and(&rw_map[pg >> 3], (uint8_t)~(1u << (pg & 7)), __ATOMIC_RELEASE);
	ReleaseSRWLockExclusive(&undo_lock);
	free(old);
}

int32_t hostfs_page_orig(uint64_t pa, uint64_t buf, uint32_t lo, uint32_t hi)
{
	uint64_t pg = pa >> 12;
	if (pg >= physmem_size() >> 12 || lo >= hi || hi > 4096)
		return 0;
	uint8_t *p = (uint8_t *)(uintptr_t)(YDK_PHYSMAP_BASE + (pg << 12)), *d = (uint8_t *)(uintptr_t)buf;
	int32_t n = 0;
	AcquireSRWLockExclusive(&undo_lock);
	if (d)
		memcpy(d + lo, p + lo, hi - lo);
	struct undo *u = undo_tab && (rw_map[pg >> 3] >> (pg & 7) & 1) ? undo_tab[pg] : NULL;
	for (uint32_t i = 0; u && i + 4 <= u->len;) {
		uint16_t o, l;
		memcpy(&o, u->b + i, 2);
		memcpy(&l, u->b + i + 2, 2);
		const uint8_t *was = u->b + i + 4, *now = was + l;
		if (o != 0xffff && o < hi && (uint32_t)o + l > lo) {
			if (!memcmp(p + o, now, l)) {
				uint32_t a = d && o < lo ? lo : o, z = d && (uint32_t)o + l > hi ? hi : (uint32_t)o + l;
				memcpy((d ? d : p) + a, was + (a - o), z - a);
				n++;
			}
			if (!d)
				memset(u->b + i, 0xff, 2); /* これから書かれる所: もう戻さない */
		}
		i += 4 + 2u * l;
	}
	ReleaseSRWLockExclusive(&undo_lock);
	return n;
}

/* pidx (hash の順) の中で hash が h 以上になる最初の番号。page_patch_lock の中で (共有でよい) */
static size_t pidx_lower(uint64_t h)
{
	size_t lo = 0, hi = npidx;
	while (lo < hi) {
		size_t mid = (lo + hi) / 2;
		if (pidx[mid].hash < h)
			lo = mid + 1;
		else
			hi = mid;
	}
	return lo;
}

/* page_patch_locked が当てるかもしれない項目があるか (ハッシュ、位置、大きさだけを見る)。page_patch_lock の中で (共有でよい) */
static int page_patch_has(uint64_t fileoff, uint64_t filesize, uint64_t h)
{
	for (size_t i = pidx_lower(h); i < npidx && pidx[i].hash == h; i++) {
		if (pidx[i].off != fileoff)
			continue; /* 表のページも tpages と同じ位置を持つ (tab_read_mem) */
		if ((pidx[i].file & PIDX_TAB ? tpages[pidx[i].file & ~PIDX_TAB].fsize : files[pidx[i].file].size) == filesize)
			return 1;
	}
	return 0;
}

/* 表を引いて書き換える (page_patch_lock を排他で持って)。書き換えた 1、書き換えずに受ける 0、表に無い PP_MISS */
static int32_t page_patch_locked(uint8_t *p, uint64_t fileoff, uint64_t filesize, uint64_t h)
{
	size_t lo = pidx_lower(h);
	if (dsctab_check_on())
		dsctab_check(p, fileoff, filesize, lo, h);
	uint8_t orig[4096];
	for (size_t i = lo; i < npidx && pidx[i].hash == h; i++) {
		if (pidx[i].file & PIDX_TAB) {
			/* 表のページ (.ydktab): 位置と大きさと 2 つ目のハッシュが合えば並びを当てる (元のファイルは読まない) */
			const struct tpage *t = &tpages[pidx[i].file & ~PIDX_TAB];
			if (t->off != fileoff || t->fsize != filesize || page_hash2(p) != t->h2)
				continue;
			if (t->dr) {
				/* 書き換えない: 並びの頭のうち、元が %gs の頭 (0x65) の所を debug register で受ける所として覚える */
				uint16_t offs[4];
				int no = 0;
				const uint8_t *r = tblob + t->runs, *re = r + t->nruns;
				while (r + 4 <= re && no < 4) {
					uint16_t o, l;
					memcpy(&o, r, 2);
					memcpy(&l, r + 2, 2);
					if (l && o < 4096 && p[o] == 0x65 && (r[4] == 0xe9 || r[4] == 0xcc))
						offs[no++] = o;
					r += 4 + l;
				}
				if (no)
					uproc_dr_page_note((uint64_t)(uintptr_t)p - YDK_PHYSMAP_BASE, offs, no);
				return 0;
			}
			memcpy(orig, p, sizeof orig);
			tab_apply(tblob + t->runs, t->nruns, orig);
			undo_note(p, orig);
			memcpy(p, orig, sizeof orig);
			if (t->abs)
				gsabs_note((uint64_t)(uintptr_t)p - YDK_PHYSMAP_BASE, pidx[i].file & ~PIDX_TAB);
			InterlockedIncrement64(&npatched_pages);
			return 1;
		}
		struct hfile *f = &files[pidx[i].file];
		/* 同じ中身のページ (0 の詰め物など) は、ファイルの中の位置とファイルの大きさで見分ける */
		if (pidx[i].off != fileoff || f->size != filesize)
			continue;
		uint64_t got = 0;
		memset(orig, 0, sizeof orig);
		if (read_at(f->h, pidx[i].off, orig, sizeof orig, &got) < 0 || memcmp(orig, p, sizeof orig))
			continue;
		apply_patches(f, pidx[i].off, orig, sizeof orig);
		undo_note(p, orig);
		memcpy(p, orig, sizeof orig);
		InterlockedIncrement64(&npatched_pages);
		return 1;
	}
	return PP_MISS;
}

static int32_t page_patch_scan(const uint8_t *p)
{
	/*
	 * 表に無いページ: syscall の強い形 (mov %rcx,%r10; syscall) があれば -2 (書き換えの漏れ。--patchdir に無い
	 * ファイルかもしれない。書き換えずに走らせると Windows の syscall になる)。arch 層がファイルの名前を出す
	 */
	/* 頭のバイト (0x49) は memchr で探す (1 バイトずつ比べる輪より速い。12-09) */
	for (const uint8_t *q = p, *e = p + 4096 - 4; q < e && (q = memchr(q, 0x49, (size_t)(e - q))) != NULL; q++)
		if (q[1] == 0x89 && q[2] == 0xca && q[3] == 0x0f && q[4] == 0x05)
			return -2;
	return 0;
}

int hostfs_finish(char *err, size_t errlen)
{
	nvisible = nfiles;
	for (unsigned d = 0; d < npatchdirs; d++)
		if (walk_patch(patchdirs[d], err, errlen) < 0)
			return -1;
	if (dumping())
		for (uint32_t i = 0; i < nfiles; i++)
			fprintf(dump_txt, "F %u %llu %s\n", i, (unsigned long long)files[i].size, files[i].win);
	int r = hostfs_finish_scan(err, errlen);
	if (r == 0)
		dsc_manifest_load_all(); /* 写しの無い共有キャッシュの組 (見出しのファイルから) */
	if (r == 0 && (nfiles > nvisible || npidx))
		r = build_page_index(err, errlen); /* 表 (.ydktab) のページは walk_patch の tab_load で pidx に入っている */
	if (r == 0)
		r = rt_keys_init(err, errlen);
	if (r == 0 && tab_abs_skipped)
		eprintf("ydkd-xnu: 低い番地の置き場の表 %lld 個を読まなかった (YDK_GS_ABS=1 が無い)。そのファイルは取り込み直す (遅い形の表になる)\n",
			(long long)tab_abs_skipped);
	if (r == 0 && (tab_files || tab_stale))
		eprintf("ydkd-xnu: 書き換えの表だけの形: %lld 個 (%.1f KB、ページ %zu 枚)。形が違って読まなかった表 %lld 個\n",
			(long long)tab_files, (double)tab_bytes / 1024.0, ntpages, (long long)tab_stale);
	if (r == 0 && nlazytabs)
		eprintf("ydkd-xnu: ページ 0 枚の表 %zu 個は、そのファイルを使う時に開く\n", nlazytabs);
	if (r == 0)
		tab_compact_all();
	if (r == 0)
		dsc_tab_start();
	if (dumping()) {
		fprintf(dump_txt, "E %d\n", r);
		fflush(dump_txt);
		fflush(dump_rng);
	}
	return r;
}

/*
 * x86_64 の共有キャッシュのファイルの頭か。arm64 のものは書き換える命令が無いので数えない。名前は 15 文字になるように空白で右に寄せてある:
 * Mac は "dyld_v1  arm64e"、iOS シミュレーターは "dyld_v1   arm64"。空白 2 つだけを見ていた時は、シミュレーターのキャッシュを x86_64 とみなして
 * 2931 ページを書き換えていた (2026-12-24)
 */
static int dsc_x86(const uint8_t *h)
{
	int i = 7;
	if (memcmp(h, "dyld_v1", 7))
		return 0;
	while (i < 10 && h[i] == ' ')
		i++;
	return memcmp(h + i, "arm64", 5) != 0;
}

static int hostfs_finish_scan(char *err, size_t errlen)
{
	for (uint32_t i = 0; i < nfiles; i++) {
		struct hfile *f = &files[i];
		uint8_t h[0x200];
		uint64_t got = 0;
		if (read_at(f->h, 0, h, sizeof h, &got) < 0)
			continue;
		if (got >= 0x1c8 && dsc_x86(h)) {
			/* 本体だけ (subcache は本体の欄に並ぶ。名前の終わりが .01 などの数) */
			const char *dot = strrchr(f->win, '.');
			int sub = dot && dot[1] && strspn(dot + 1, "0123456789") == strlen(dot + 1);
			if (!sub && dsc_scan(i, err, errlen) < 0)
				return -1;
		} else if (got >= 4 && (*(uint32_t *)h == MH_MAGIC_64 || *(uint32_t *)h == FAT_MAGIC_BE)) {
			if (sites_macho_file(f) < 0) {
				snprintf(err, errlen, "%s: Mach-O が壊れている", f->win);
				return -1;
			}
		}
	}
	return 0;
}

const struct ydk_hfile *hostfs_table(uint32_t *n)
{
	*n = nvisible < nfiles ? nvisible : nfiles;
	return table;
}

static SRWLOCK hrange_lock = SRWLOCK_INIT;

/* f の覚えた範囲のうち [off, off + len) を含むもの (hrange_lock の中で) */
static const struct hrange *hrange_find(const struct hfile *f, uint64_t off, uint64_t len)
{
	for (size_t i = 0; i < f->nrg; i++)
		if (off >= f->rg[i].off && off + len <= f->rg[i].off + f->rg[i].len)
			return &f->rg[i];
	return NULL;
}

static void hrange_add(struct hfile *f, uint64_t off, const void *p, uint64_t len)
{
	AcquireSRWLockExclusive(&hrange_lock);
	if (!hrange_find(f, off, len)) {
		struct hrange *n = grow(f->rg, &f->rgcap, f->nrg + 1, sizeof *f->rg);
		uint8_t *c = n ? malloc((size_t)len) : NULL;
		if (n)
			f->rg = n;
		if (c) {
			memcpy(c, p, (size_t)len);
			f->rg[f->nrg++] = (struct hrange){off, len, c};
		}
	}
	ReleaseSRWLockExclusive(&hrange_lock);
}

int32_t hostfs_read(uint32_t idx, uint64_t off, void *buf, uint64_t len)
{
	if (idx >= nfiles)
		return -1;
	struct hfile *f = &files[idx];
	uint64_t got = 0;
	if (f->h == INVALID_HANDLE_VALUE) {
		/* 写しの無い共有キャッシュの組のファイル: 覚えた範囲だけ答える (中身のページは読めない。影を作り直す道に行かせない) */
		AcquireSRWLockShared(&hrange_lock);
		const struct hrange *r = hrange_find(f, off, len);
		if (r)
			memcpy(buf, r->p + (off - r->off), (size_t)len);
		ReleaseSRWLockShared(&hrange_lock);
		if (!r)
			return -1;
		apply_patches(f, off, buf, len);
		return 0;
	}
	if (read_at(f->h, off, buf, len, &got) < 0)
		return -1;
	if (got < len)
		memset((uint8_t *)buf + got, 0, (size_t)(len - got));
	if (f->dsc_rec && len <= ((uint64_t)16 << 20))
		hrange_add(f, off, buf, len); /* 元の中身 (パッチを当てる前) */
	apply_patches(f, off, buf, len);
	return 0;
}

/* 元の中身を読んだ buf (ファイルの off から len バイト) に、掛かるパッチを当てる */
static void apply_patches(const struct hfile *f, uint64_t off, uint8_t *p, uint64_t len)
{
	/* off より前から始まるパッチ (長さは MAX_PATCH_LEN まで) も、この範囲に掛かる */
	size_t lo = 0, hi = f->npt;
	uint64_t from = off > MAX_PATCH_LEN ? off - MAX_PATCH_LEN : 0;
	while (lo < hi) {
		size_t mid = (lo + hi) / 2;
		if (f->pt[mid].off < from)
			lo = mid + 1;
		else
			hi = mid;
	}
	for (size_t i = lo; i < f->npt && f->pt[i].off < off + len; i++) {
		const struct hpatch *q = &f->pt[i];
		for (uint32_t k = 0; k < q->len; k++) {
			uint64_t at = q->off + k;
			if (at >= off && at < off + len)
				p[at - off] = f->blob[q->blob + k];
		}
	}
}

/*
 * --- 実行時の取り込み (--rtpatch。host ops 版 20 の code_ingest、src/xnu-arch/ingest_ydk.c) ---
 *
 * ファイルは「頭 4KB のハッシュと大きさ」で見分ける (Mach-O の頭には load command と LC_UUID が入る)。--patchdir と
 * --rtpatch のファイルは起動の時にこの鍵を作る。知らないファイルは --rtpatch に「鍵-大きさ-名前」で書き、patchdir の
 * ファイルと同じく調べて表に足す。files[] は大きさの決まった配列なので、足しても読み手の番地は動かない。pidx は
 * page_patch_lock の中でだけ触る。共有キャッシュ (いくつものファイルの組で、調べるのに数分かかる) はまだ取り込まない
 */
struct rtkey {
	uint64_t h, size;
};
static char *rt_dir;
static struct rtkey *rtkeys;
static size_t nrtkeys, rtkcap;
static SRWLOCK rt_lock = SRWLOCK_INIT;     /* rtkeys と rtslots */
static SRWLOCK rt_add_lock = SRWLOCK_INIT; /* files[] に足すのは 1 つずつ */
#define RT_SLOTS 32
static struct rtslot {
	HANDLE h;
	char *tmp, *fin, *guest;
	struct rtkey key;
	uint64_t done;
	int used, dsc;
	/* 時間 (初回の起動の取り込み。todo の firstrun): 始め、書きに掛かった分 (ms) */
	ULONGLONG t0;
	double wms;
	/* 細かい時間 (todo の firstfast): 始め (QueryPerformanceCounter)、一時ファイルを作るのに掛かった分、ゲストの読み (END で届く) */
	LARGE_INTEGER q0;
	double cms, gms;
	uint32_t gcalls;
	/* 中身をメモリに持つ (inmem。共有キャッシュと YDK_INGEST_MEM=0 のほか)。mem は調べる時に files[] へ渡す (渡したら NULL) */
	int inmem;
	uint8_t *mem;
	/* 送ってほしい範囲 (YDK_INGEST_WANT。下の rt_want)。want はゲストが聞いてきた、want_ready は範囲が決まった */
#define RT_WANT_MAX 16
	int want, want_ready, nwr;
	uint64_t need_off, need_end, slice_end, sent;
	uint64_t wr[RT_WANT_MAX][2];
} rtslots[RT_SLOTS];

/*
 * 共有キャッシュ: 本体 (image の表がある) と subcache (.01 など。本体の頭に UUID と名前の後ろが並ぶ) の組。届いたものを
 * dsc-staging に置き、組がそろったら dsc-<本体の UUID>\ に本体の名前と後ろで並べて (dsc_scan が名前で探す)、別の
 * スレッドで調べる。dyld は組の全部の署名を足してから写すので、そろえた最後のファイルの END だけ調べ終わるまで待たせる
 */
static char *rt_stage;
#define RT_DSC_GROUPS 8
#define RT_DSC_SUBS 63
struct dscmember {
	uint8_t uuid[16];
	char suffix[33];
	char *staged;
	struct rtkey key;
};
static struct dscgrp {
	int used, state; /* 0 集めている、1 調べている、2 済み、-1 失敗 */
	uint8_t uuid[16];
	char *main_staged, *main_base;
	struct rtkey main_key;
	uint32_t nsub;
	struct dscmember sub[RT_DSC_SUBS];
} dscgrps[RT_DSC_GROUPS];
#define RT_DSC_ORPHANS 64
static struct dscmember dscorphans[RT_DSC_ORPHANS]; /* 本体より先に届いた subcache */

static int cmp_rtkey(const void *a, const void *b)
{
	const struct rtkey *x = a, *y = b;
	if (x->h != y->h)
		return x->h < y->h ? -1 : 1;
	return x->size < y->size ? -1 : x->size > y->size;
}

static int rt_known(struct rtkey k)
{
	return bsearch(&k, rtkeys, nrtkeys, sizeof *rtkeys, cmp_rtkey) != NULL;
}

static int rt_key_add(struct rtkey k)
{
	struct rtkey *n = grow(rtkeys, &rtkcap, nrtkeys + 1, sizeof *rtkeys);
	if (!n)
		return -1;
	rtkeys = n;
	size_t i = nrtkeys;
	while (i > 0 && cmp_rtkey(&rtkeys[i - 1], &k) > 0) {
		rtkeys[i] = rtkeys[i - 1];
		i--;
	}
	rtkeys[i] = k;
	nrtkeys++;
	return 0;
}

/* rt_lock の中で: 1 まだ知らない、0 集めた (組がそろうのを待つ)、YDK_INGEST_BUSY 調べている、-1 組が失敗した */
static int rt_dsc_state(struct rtkey k)
{
	for (int i = 0; i < RT_DSC_ORPHANS; i++)
		if (dscorphans[i].staged && !cmp_rtkey(&dscorphans[i].key, &k))
			return 0;
	for (int g = 0; g < RT_DSC_GROUPS; g++) {
		struct dscgrp *d = &dscgrps[g];
		if (!d->used)
			continue;
		int in = d->main_staged && !cmp_rtkey(&d->main_key, &k);
		for (uint32_t i = 0; !in && i < d->nsub; i++)
			in = d->sub[i].staged && !cmp_rtkey(&d->sub[i].key, &k);
		if (in)
			return d->state == 0 ? 0 : d->state == 1 ? YDK_INGEST_BUSY : d->state == 2 ? 0 : -1;
	}
	return 1;
}

static void hex16(char *o, const uint8_t *u)
{
	for (int i = 0; i < 16; i++)
		sprintf(o + i * 2, "%02x", u[i]);
}

/* 組を調べる (別のスレッド)。済めば鍵を足し、表に混ぜる */
static DWORD WINAPI rt_dsc_scan_thread(void *arg)
{
	struct dscgrp *d = arg;
	char err[512] = "";
	uint32_t members[1 + RT_DSC_SUBS], nm = 0;
	struct pageidx *tab = NULL;
	size_t ntab = 0, tcap = 0;
	AcquireSRWLockExclusive(&rt_add_lock);
	/* 組のファイルは finalize で files[] に足してある。本体の番号を名前で探す */
	char dir[MAX_PATH * 2], u[33];
	hex16(u, d->uuid);
	snprintf(dir, sizeof dir, "%s\\dsc-%s\\%s", rt_dir, u, d->main_base);
	int mi = find_file_by_win(dir);
	int r = mi < 0 ? -1 : dsc_scan((uint32_t)mi, err, sizeof err);
	if (r == 0) {
		members[nm++] = (uint32_t)mi;
		for (uint32_t i = 0; i < d->nsub; i++) {
			char sp[MAX_PATH * 2];
			snprintf(sp, sizeof sp, "%s%s", dir, d->sub[i].suffix);
			int si = find_file_by_win(sp);
			if (si < 0) {
				r = -1;
				break;
			}
			members[nm++] = (uint32_t)si;
		}
	}
	for (uint32_t i = 0; r == 0 && i < nm; i++)
		r = index_file(members[i], &tab, &ntab, &tcap, err, sizeof err);
	if (r == 0 && ntab) {
		qsort(tab, ntab, sizeof *tab, cmp_pidx);
		AcquireSRWLockExclusive(&page_patch_lock);
		struct pageidx *n = grow(pidx, &pidx_cap, npidx + ntab, sizeof *pidx);
		if (n) {
			pidx = n;
			size_t a = npidx, b = ntab, o = npidx + ntab;
			while (b > 0) {
				if (a > 0 && pidx[a - 1].hash > tab[b - 1].hash)
					pidx[--o] = pidx[--a];
				else
					pidx[--o] = tab[--b];
			}
			npidx += ntab;
		} else {
			r = -1;
		}
		ReleaseSRWLockExclusive(&page_patch_lock);
	}
	ReleaseSRWLockExclusive(&rt_add_lock);
	free(tab);
	AcquireSRWLockExclusive(&rt_lock);
	if (r == 0) {
		rt_key_add(d->main_key);
		for (uint32_t i = 0; i < d->nsub; i++)
			rt_key_add(d->sub[i].key);
	}
	d->state = r == 0 ? 2 : -1;
	ReleaseSRWLockExclusive(&rt_lock);
	if (r == 0)
		eprintf("ydkd-xnu: 共有キャッシュを書き換えの表に取り込んだ: %s (subcache %u 個、ページ %zu 枚)\n", dir,
			d->nsub, ntab);
	else
		eprintf("ydkd-xnu: 共有キャッシュを取り込めない: %s: %s\n", dir, err);
	return 0;
}

/* rt_lock の中で: 組がそろっていれば dsc-<UUID>\ に並べ、files[] に足して調べ始める。YDK_INGEST_SCANNING か 0 か -1 */
static int64_t rt_dsc_try_finish(struct dscgrp *d)
{
	if (!d->main_staged)
		return 0;
	for (uint32_t i = 0; i < d->nsub; i++)
		if (!d->sub[i].staged)
			return 0;
	char dir[MAX_PATH * 2], u[33];
	hex16(u, d->uuid);
	snprintf(dir, sizeof dir, "%s\\dsc-%s", rt_dir, u);
	if (!CreateDirectoryA(dir, NULL) && GetLastError() != ERROR_ALREADY_EXISTS)
		goto fail;
	char mp[MAX_PATH * 2];
	if ((size_t)snprintf(mp, sizeof mp, "%s\\%s", dir, d->main_base) >= sizeof mp - 40 ||
	    !MoveFileExA(d->main_staged, mp, MOVEFILE_REPLACE_EXISTING))
		goto fail;
	for (uint32_t i = 0; i < d->nsub; i++) {
		char sp[MAX_PATH * 2];
		snprintf(sp, sizeof sp, "%s%s", mp, d->sub[i].suffix);
		if (!MoveFileExA(d->sub[i].staged, sp, MOVEFILE_REPLACE_EXISTING))
			goto fail;
	}
	AcquireSRWLockExclusive(&rt_add_lock);
	char err[512];
	int ok = 1;
	for (uint32_t i = 0; ok && i <= d->nsub; i++) {
		char p[MAX_PATH * 2];
		if (i == 0)
			snprintf(p, sizeof p, "%s", mp);
		else
			snprintf(p, sizeof p, "%s%s", mp, d->sub[i - 1].suffix);
		WIN32_FIND_DATAA fd;
		HANDLE fh = FindFirstFileA(p, &fd);
		ok = fh != INVALID_HANDLE_VALUE;
		if (ok) {
			FindClose(fh);
			ok = add_file("", p, &fd, err, sizeof err) == 0;
		}
	}
	ReleaseSRWLockExclusive(&rt_add_lock);
	if (!ok)
		goto fail;
	d->state = 1;
	HANDLE th = CreateThread(NULL, 8 << 20, rt_dsc_scan_thread, d, 0, NULL);
	if (!th) {
		d->state = -1;
		return -1;
	}
	CloseHandle(th);
	eprintf("ydkd-xnu: 共有キャッシュの組がそろった。調べる: %s (subcache %u 個)\n", mp, d->nsub);
	return YDK_INGEST_SCANNING;
fail:
	eprintf("ydkd-xnu: 共有キャッシュの組を並べられない: %s (err=%lu)\n", dir, GetLastError());
	d->state = -1;
	return -1;
}

/* rt_lock の中で: 共有キャッシュのファイルが 1 つ届いた (staged に置いた) */
static int64_t rt_dsc_arrived(const char *staged, struct rtkey key, const char *guest)
{
	HANDLE h = CreateFileA(staged, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
	if (h == INVALID_HANDLE_VALUE)
		return -1;
	uint8_t hd[0x200];
	uint64_t got = 0;
	if (read_at(h, 0, hd, sizeof hd, &got) < 0 || got != sizeof hd) {
		CloseHandle(h);
		return -1;
	}
	uint32_t mapoff = *(uint32_t *)(hd + 16);
	uint32_t subarr = mapoff > 392 ? *(uint32_t *)(hd + 392) : 0, subcnt = mapoff > 396 ? *(uint32_t *)(hd + 396) : 0;
	const uint8_t *uuid = hd + 88;
	const char *base = strrchr(guest, '/');
	base = base ? base + 1 : guest;
	int64_t r = 0;
	/*
	 * subcache はヘッダーを本体から写していて (image の表も同じ)、違うのは subcache の数 (0) だけ。subcache の無い
	 * 1 つだけのキャッシュも 0 なので、名前で見分ける: 本体は dyld_shared_cache_<arch>、subcache はその後ろに .01 など
	 */
	if (subcnt == 0 && strchr(base, '.')) {
		/* subcache: 本体が先に来ていれば組に、無ければ待たせる */
		for (int g = 0; g < RT_DSC_GROUPS; g++) {
			struct dscgrp *d = &dscgrps[g];
			for (uint32_t i = 0; d->used && d->state == 0 && i < d->nsub; i++)
				if (!memcmp(d->sub[i].uuid, uuid, 16) && !d->sub[i].staged) {
					d->sub[i].staged = _strdup(staged);
					d->sub[i].key = key;
					CloseHandle(h);
					return rt_dsc_try_finish(d);
				}
		}
		for (int i = 0; i < RT_DSC_ORPHANS; i++)
			if (!dscorphans[i].staged) {
				memcpy(dscorphans[i].uuid, uuid, 16);
				dscorphans[i].staged = _strdup(staged);
				dscorphans[i].key = key;
				CloseHandle(h);
				return 0;
			}
		CloseHandle(h);
		return -1;
	}
	if (subcnt > RT_DSC_SUBS) {
		CloseHandle(h);
		return -1;
	}
	struct dscgrp *d = NULL;
	for (int g = 0; g < RT_DSC_GROUPS && !d; g++)
		if (!dscgrps[g].used)
			d = &dscgrps[g];
	if (!d) {
		CloseHandle(h);
		return -1;
	}
	memset(d, 0, sizeof *d);
	d->used = 1;
	memcpy(d->uuid, uuid, 16);
	d->main_base = _strdup(base);
	d->main_staged = _strdup(staged);
	d->main_key = key;
	d->nsub = subcnt;
	for (uint32_t i = 0; i < subcnt; i++) {
		uint8_t e[56];
		if (read_at(h, subarr + (uint64_t)i * 56, e, 56, &got) < 0 || got != 56) {
			r = -1;
			break;
		}
		memcpy(d->sub[i].uuid, e, 16);
		if (e[24] == '.') {
			memcpy(d->sub[i].suffix, e + 24, 32);
			d->sub[i].suffix[32] = 0;
		} else {
			snprintf(d->sub[i].suffix, sizeof d->sub[i].suffix, ".%u", i + 1);
		}
		for (int k = 0; k < RT_DSC_ORPHANS; k++)
			if (dscorphans[k].staged && !memcmp(dscorphans[k].uuid, e, 16)) {
				d->sub[i].staged = dscorphans[k].staged;
				d->sub[i].key = dscorphans[k].key;
				dscorphans[k].staged = NULL;
			}
	}
	CloseHandle(h);
	if (r < 0) {
		d->state = -1;
		return -1;
	}
	return rt_dsc_try_finish(d);
}

int hostfs_set_rtpatch(const char *windir, char *err, size_t errlen)
{
	char w[MAX_PATH * 2];
	snprintf(w, sizeof w, "%s", windir);
	for (char *q = w; *q; q++)
		if (*q == '/')
			*q = '\\';
	size_t wl = strlen(w);
	while (wl > 0 && w[wl - 1] == '\\')
		w[--wl] = 0;
	if (!CreateDirectoryA(w, NULL) && GetLastError() != ERROR_ALREADY_EXISTS) {
		snprintf(err, errlen, "--rtpatch のディレクトリを作れない: %s (err=%lu)", w, GetLastError());
		return -1;
	}
	/* 書きかけ (前の起動が途中で終わった) は捨てる。残すと壊れた Mach-O として読んでしまう */
	char pat[MAX_PATH * 2];
	snprintf(pat, sizeof pat, "%s\\*.tmp", w);
	WIN32_FIND_DATAA fd;
	HANDLE fh = FindFirstFileA(pat, &fd);
	if (fh != INVALID_HANDLE_VALUE) {
		do {
			char p[MAX_PATH * 2];
			snprintf(p, sizeof p, "%s\\%s", w, fd.cFileName);
			DeleteFileA(p);
		} while (FindNextFileA(fh, &fd));
		FindClose(fh);
	}
	rt_dir = _strdup(w);
	gsabs_init(w); /* 表 (walk_patch) を読む前に */
	/* 共有キャッシュの組の集めかけも捨てる (そろわないまま読むと subcache が無いで止まる。walk_patch も見ない) */
	char st[MAX_PATH * 2];
	if ((size_t)snprintf(st, sizeof st, "%s\\dsc-staging", w) >= sizeof st - 2 ||
	    (size_t)snprintf(pat, sizeof pat, "%s\\*", st) >= sizeof pat) {
		snprintf(err, errlen, "--rtpatch のパスが長すぎる");
		return -1;
	}
	fh = FindFirstFileA(pat, &fd);
	if (fh != INVALID_HANDLE_VALUE) {
		do {
			char p[MAX_PATH * 2];
			if ((size_t)snprintf(p, sizeof p, "%s\\%s", st, fd.cFileName) < sizeof p &&
			    !(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY))
				DeleteFileA(p);
		} while (FindNextFileA(fh, &fd));
		FindClose(fh);
	}
	if (!CreateDirectoryA(st, NULL) && GetLastError() != ERROR_ALREADY_EXISTS) {
		snprintf(err, errlen, "ディレクトリを作れない: %s (err=%lu)", st, GetLastError());
		return -1;
	}
	rt_stage = _strdup(st);
	/*
	 * 取り込みの途中のファイルの置き場 (12-06、todo の firstfast)。表だけの形では、送られたファイルを調べて表を書いた後に消す。
	 * rtpatch が USB の HDD だと、ファイルを作る、名前を変える、消すのたびにシークを待ち、1 MB 未満のファイルでも送る約 78 ms と
	 * 調べる約 78 ms がかかっていた。今の既定は中身をメモリに持つ形 (ingest_mem_on) で、この置き場は YDK_INGEST_MEM=0 の時に
	 * 環境変数 YDK_INGEST_TMP=<パス> で決めた時だけ使う (切り分けの道具。RAM ディスクには頼らない)。元のファイルを残す形
	 * (YDK_RTPATCH_BIN=1) では使わない。表 (.ydktab) は rtpatch に書く (tab_path)
	 */
	{
		const char *e = getenv("YDK_INGEST_TMP");
		const char *bin = getenv("YDK_RTPATCH_BIN");
		char td[MAX_PATH * 2] = "";
		if (e && *e && *e != '0' && !(bin && *bin == '1')) {
			if (!_stricmp(e, "temp")) {
				char t[MAX_PATH];
				DWORD tn = GetTempPathA(sizeof t, t);
				if (tn > 0 && tn < sizeof t)
					snprintf(td, sizeof td, "%sydk-ingest-%lu", t, (unsigned long)GetCurrentProcessId());
			} else {
				snprintf(td, sizeof td, "%s", e);
			}
		}
		size_t tl = strlen(td);
		while (tl > 0 && (td[tl - 1] == '\\' || td[tl - 1] == '/'))
			td[--tl] = 0;
		if (tl > 0 && (CreateDirectoryA(td, NULL) || GetLastError() == ERROR_ALREADY_EXISTS)) {
			rt_fast = _strdup(td);
			eprintf("ydkd-xnu: 取り込みの途中のファイルの置き場: %s\n", rt_fast);
		} else if (tl > 0) {
			eprintf("ydkd-xnu: 取り込みの途中のファイルの置き場を作れない (rtpatch に置く): %s (err=%lu)\n", td, GetLastError());
		}
	}
	return hostfs_add_patchdir(w, err, errlen);
}

/* 表 (--patchdir、--rtpatch) のコードのファイルの鍵 */
static int rt_keys_init(char *err, size_t errlen)
{
	for (uint32_t i = nvisible; i < nfiles; i++) {
		uint8_t hd[4096];
		uint64_t got = 0;
		memset(hd, 0, sizeof hd);
		if (read_at(files[i].h, 0, hd, sizeof hd, &got) < 0 || got < 8)
			continue;
		if (rt_key_add((struct rtkey){page_hash(hd), files[i].size}) < 0) {
			snprintf(err, errlen, "取り込みの鍵のメモリが足りない");
			return -1;
		}
	}
	qsort(lazytabs, nlazytabs, sizeof *lazytabs, cmp_lazytab);
	/* 表だけの形 (.ydktab) のファイル */
	for (size_t i = 0; i < ntabkeys; i++) {
		if (rt_key_add((struct rtkey){tabkeys[i].h, tabkeys[i].size}) < 0) {
			snprintf(err, errlen, "取り込みの鍵のメモリが足りない");
			return -1;
		}
	}
	return 0;
}

static void rt_want_plan(struct rtslot *s, const uint8_t *hd);
static int rt_is_failed(struct rtkey k);

/*
 * 頭 4KB (hd) から、x86_64 の分の無い Mach-O と分かるか (12-25。環境変数 YDK_INGEST_ARCH=0 で見ない = 前の形)。調べ (sites_macho_file) は
 * x86_64 の分しか見ないので、arm64 だけのファイルは丸ごと送って調べても必ずパッチ 0 個だった (macOS 27 の arm64 の起動 1 回で 957 個、
 * 958 MB。exec と dlopen をその間待たせ、空の表も 1 つずつ書いていた)。fat は、表が頭 4KB に収まっていて x86 の分が 1 つも無い時だけ
 */
static int rt_no_x86(const uint8_t *hd)
{
	static volatile LONG on = -1;
	if (on < 0) {
		const char *e = getenv("YDK_INGEST_ARCH");
		InterlockedExchange(&on, !(e && *e == '0'));
	}
	if (!on)
		return 0;
	uint32_t magic = *(const uint32_t *)hd;
	if (magic == MH_MAGIC_64)
		return *(const uint32_t *)(hd + 4) != CPU_TYPE_X86_64;
	if (magic != FAT_MAGIC_BE)
		return 0;
	uint32_t narch = _byteswap_ulong(*(const uint32_t *)(hd + 4));
	if (narch == 0 || narch > (4096 - 8) / 20)
		return 0;
	for (uint32_t i = 0; i < narch; i++)
		if ((_byteswap_ulong(*(const uint32_t *)(hd + 8 + i * 20)) | 0x01000000u) == CPU_TYPE_X86_64)
			return 0; /* x86_64 か i386 */
	return 1;
}

/* 起動の時に開かなかった表 (tab_lazy_add) に k があれば、今開いて確かめ、使えれば鍵に足す。rt_lock は持たずに呼ぶ (ファイルを開くので) */
static void rt_lazy_check(struct rtkey k)
{
	struct lazytab want = {k.h, k.size, NULL, 0};
	struct lazytab *l = nlazytabs ? bsearch(&want, lazytabs, nlazytabs, sizeof *lazytabs, cmp_lazytab) : NULL;
	if (!l || l->done)
		return;
	struct tab_head th;
	FILE *fp = fopen(l->path, "rb");
	int ok = fp && fread(&th, sizeof th, 1, fp) == 1 && tab_head_ok(&th) && th.npages == 0 && th.blen == 0 && th.key == k.h &&
		 th.size == k.size;
	if (fp)
		fclose(fp);
	AcquireSRWLockExclusive(&rt_lock);
	if (ok && !rt_known(k))
		(void)rt_key_add(k); /* メモリが足りなければ、知らないファイルとして取り込み直すだけ */
	l->done = 1;
	ReleaseSRWLockExclusive(&rt_lock);
	InterlockedIncrement64(ok ? &tab_files : &tab_stale);
}

static int64_t rt_begin(const uint8_t *hd, uint64_t size, const char *guest)
{
	if (!rt_dir)
		return 0;
	uint32_t magic = *(const uint32_t *)hd;
	int dsc = dsc_x86(hd);
	if (!dsc && magic != MH_MAGIC_64 && magic != FAT_MAGIC_BE)
		return 0;
	if (!dsc && rt_no_x86(hd)) {
		if (ydk_perf)
			InterlockedIncrement64(&perf_ing_arch);
		return 0; /* 書き換える命令が無い (知っているファイルと同じ答え) */
	}
	struct rtkey k = {page_hash(hd), size};
	if (!dsc)
		rt_lazy_check(k);
	if (!dsc && size > ((uint64_t)512 << 20)) {
		eprintf("ydkd-xnu: 大きすぎて取り込まない (書き換えずに走る): %s\n", guest);
		return 0;
	}
	AcquireSRWLockExclusive(&rt_lock);
	int64_t r = 0;
	for (int d = 0; d < ndsckeys; d++)
		if (dsckeys[d].key == k.h && dsckeys[d].size == size && !InterlockedExchange(&dsckeys[d].seen, 1))
			eprintf("ydkd-xnu: 共有キャッシュのファイルを引いた (表で知っている): %s (%s)\n", dsckeys[d].name, guest);
	if (rt_known(k))
		goto out;
	if (rt_is_failed(k)) {
		r = -1; /* 裏のスレッドで調べるのに失敗した (rt_scan_file) */
		goto out;
	}
	if (dsc) {
		r = rt_dsc_state(k);
		if (r != 1)
			goto out; /* 集めた (0)、調べている (BUSY)、失敗 (-1) */
		r = 0;
	}
	int slot = -1;
	for (int i = 0; i < RT_SLOTS; i++) {
		if (rtslots[i].used && !cmp_rtkey(&rtslots[i].key, &k)) {
			r = YDK_INGEST_BUSY;
			goto out;
		}
		if (!rtslots[i].used && slot < 0)
			slot = i;
	}
	if (slot < 0) {
		r = YDK_INGEST_BUSY;
		goto out;
	}
	/* 名前: 鍵-大きさ-元の名前 (Windows で使えない文字は _) */
	const char *base = strrchr(guest, '/');
	base = base ? base + 1 : guest;
	char nm[96];
	size_t j = 0;
	for (const char *c = base; *c && j < sizeof nm - 1; c++)
		nm[j++] = (isalnum((unsigned char)*c) || strchr("._-+ ", *c)) ? *c : '_';
	nm[j] = 0;
	/*
	 * 途中の中身の置き場: 共有キャッシュは集めて残すので rtpatch\dsc-staging のファイル。ほかは既定でメモリ (名前は rtpatch の
	 * 表の名前に使うだけ)。YDK_INGEST_MEM=0 ならファイルで、速い置き場 (rt_fast) があればそこ
	 */
	int inmem = !dsc && ingest_mem_on();
	const char *dir = dsc ? rt_stage : (inmem || !rt_fast ? rt_dir : rt_fast);
	size_t n = strlen(dir) + sizeof nm + 64;
	struct rtslot *s = &rtslots[slot];
	s->fin = malloc(n);
	s->tmp = malloc(n + 4);
	s->guest = _strdup(guest);
	if (!s->fin || !s->tmp || !s->guest) {
		free(s->fin), free(s->tmp), free(s->guest);
		r = -1;
		goto out;
	}
	snprintf(s->fin, n, "%s\\%016llx-%llu-%s", dir, (unsigned long long)k.h, (unsigned long long)size, nm);
	snprintf(s->tmp, n + 4, "%s.tmp", s->fin);
	s->dsc = dsc;
	/*
	 * 一時ファイルの印 (FILE_ATTRIBUTE_TEMPORARY): 表だけの形では調べた後に消すので、Windows がなるべく HDD に書き出さずに
	 * キャッシュに置く (アプリの初回の起動の取り込みの時間。共有キャッシュは集めて残すので前のまま)
	 */
	LARGE_INTEGER qc;
	QueryPerformanceCounter(&s->q0);
	s->mem = NULL;
	s->inmem = 0;
	if (inmem) {
		/* 穴 (送らない所) は 0 のまま読める (VirtualAlloc は 0 で埋める。触らないページは物理メモリを使わない) */
		s->mem = VirtualAlloc(NULL, (SIZE_T)size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
		s->inmem = s->mem != NULL;
	}
	if (s->inmem) {
		memcpy(s->mem, hd, (size_t)(size < 4096 ? size : 4096));
		s->h = INVALID_HANDLE_VALUE;
	} else {
		s->h = CreateFileA(s->tmp, GENERIC_WRITE | GENERIC_READ, 0, NULL, CREATE_ALWAYS,
				   dsc ? FILE_ATTRIBUTE_NORMAL : FILE_ATTRIBUTE_TEMPORARY, NULL);
	}
	QueryPerformanceCounter(&qc);
	s->cms = qpc_ms(s->q0, qc);
	s->gms = 0;
	s->gcalls = 0;
	if (!s->inmem && s->h == INVALID_HANDLE_VALUE) {
		eprintf("ydkd-xnu: 取り込みのファイルを作れない: %s (err=%lu)\n", s->tmp, GetLastError());
		free(s->fin), free(s->tmp), free(s->guest);
		r = -1;
		goto out;
	}
	s->key = k;
	s->done = 0;
	s->used = 1;
	s->t0 = GetTickCount64();
	s->wms = 0;
	s->want = 0;
	s->sent = 0;
	s->slice_end = 0;
	s->nwr = 0;
	if (!dsc && s->inmem) {
		rt_want_plan(s, hd);
	} else if (!dsc) {
		/* 送らない所は穴のまま (NTFS が 0 を書き込まない) */
		DWORD br = 0;
		DeviceIoControl(s->h, FSCTL_SET_SPARSE, NULL, 0, NULL, 0, &br, NULL);
		/* 頭 4KB (fat の表) はもう持っている: 書いておく (送ってほしい範囲は x86_64 の分だけなので、ここが穴だと fat と分からない) */
		OVERLAPPED ov0 = {0};
		DWORD w0 = 0;
		WriteFile(s->h, hd, (DWORD)(size < 4096 ? size : 4096), &w0, &ov0);
		rt_want_plan(s, hd);
	}
	r = slot + 1;
out:
	ReleaseSRWLockExclusive(&rt_lock);
	return r;
}

static struct rtslot *rt_slot(uint64_t h)
{
	return h >= 1 && h <= RT_SLOTS && rtslots[h - 1].used ? &rtslots[h - 1] : NULL;
}

/*
 * 取り込みで送ってほしい範囲 (YDK_INGEST_WANT。todo の firstrun)。単体か fat の x86_64 の分の Mach-O の、頭と load command、
 * 命令のセクションのある segment、関数の先頭の表 (LC_FUNCTION_STARTS) だけ。調べ (sites_macho_file) と表 (tab_write) は
 * ここしか読まない。ほかは一時のファイルの穴 (sparse) のまま。mh は Mach-O の頭 (len バイト)、base はファイルの中の位置。
 * load command が len に収まらなければ -1
 */
static int rt_ranges_macho(struct rtslot *s, const uint8_t *mh, size_t len, uint64_t base, uint64_t limit)
{
	if (len < 32 || *(const uint32_t *)mh != MH_MAGIC_64)
		return -1;
	uint32_t ncmds = *(const uint32_t *)(mh + 16), sizeofcmds = *(const uint32_t *)(mh + 20);
	if ((uint64_t)32 + sizeofcmds > len)
		return -1;
	s->nwr = 0;
#define RT_ADD(lo, hi)                                                                                                         \
	do {                                                                                                                   \
		uint64_t l_ = (lo), h_ = (hi) < limit ? (hi) : limit;                                                         \
		if (h_ > l_ && s->nwr < RT_WANT_MAX) {                                                                         \
			s->wr[s->nwr][0] = l_;                                                                                 \
			s->wr[s->nwr][1] = h_;                                                                                 \
			s->nwr++;                                                                                              \
		}                                                                                                              \
	} while (0)
	RT_ADD(base, base + 32 + sizeofcmds);
	size_t off = 32;
	for (uint32_t i = 0; i < ncmds; i++) {
		if (off + 8 > 32 + (size_t)sizeofcmds)
			return -1;
		uint32_t cmd = *(const uint32_t *)(mh + off), cs = *(const uint32_t *)(mh + off + 4);
		if (cs < 8 || off + cs > 32 + (size_t)sizeofcmds)
			return -1;
		if (cmd == LC_FUNCTION_STARTS && cs >= 16)
			RT_ADD(base + *(const uint32_t *)(mh + off + 8),
			       base + *(const uint32_t *)(mh + off + 8) + *(const uint32_t *)(mh + off + 12));
		if (cmd == LC_SEGMENT_64 && cs >= 72) {
			uint64_t fo = *(const uint64_t *)(mh + off + 40), fsz = *(const uint64_t *)(mh + off + 48);
			uint32_t nsects = *(const uint32_t *)(mh + off + 64);
			int code = 0;
			for (uint32_t k = 0; k < nsects && 72 + (size_t)(k + 1) * 80 <= cs; k++) {
				uint32_t fl = *(const uint32_t *)(mh + off + 72 + (size_t)k * 80 + 64);
				code |= (fl & (S_ATTR_PURE_INSTRUCTIONS | S_ATTR_SOME_INSTRUCTIONS)) != 0;
			}
			if (code)
				RT_ADD(base + fo, base + fo + fsz);
		}
		off += cs;
	}
#undef RT_ADD
	if (s->nwr >= RT_WANT_MAX)
		return -1; /* 数えきれない形: 全部を送ってもらう */
	/* 並べてつなぐ */
	for (int i = 1; i < s->nwr; i++)
		for (int j = i; j > 0 && s->wr[j - 1][0] > s->wr[j][0]; j--) {
			uint64_t t0 = s->wr[j][0], t1 = s->wr[j][1];
			s->wr[j][0] = s->wr[j - 1][0], s->wr[j][1] = s->wr[j - 1][1];
			s->wr[j - 1][0] = t0, s->wr[j - 1][1] = t1;
		}
	int m = 0;
	for (int i = 0; i < s->nwr; i++) {
		if (m && s->wr[i][0] <= s->wr[m - 1][1]) {
			if (s->wr[i][1] > s->wr[m - 1][1])
				s->wr[m - 1][1] = s->wr[i][1];
		} else {
			s->wr[m][0] = s->wr[i][0], s->wr[m][1] = s->wr[i][1];
			m++;
		}
	}
	s->nwr = m;
	return 0;
}

/* BEGIN の頭 4KB から、送ってほしい範囲を決める (決めきれなければ、x86_64 の分の頭 1MB を先にもらう) */
static void rt_want_plan(struct rtslot *s, const uint8_t *hd)
{
	s->want_ready = 0;
	s->need_off = UINT64_MAX;
	uint64_t size = s->key.size;
	uint32_t magic = *(const uint32_t *)hd;
	if (magic == MH_MAGIC_64) {
		if (rt_ranges_macho(s, hd, 4096, 0, size) == 0) {
			s->want_ready = 1;
			return;
		}
		s->need_off = 0;
		s->need_end = size < (1u << 20) ? size : (1u << 20);
		return;
	}
	if (magic == FAT_MAGIC_BE) {
		uint32_t narch = _byteswap_ulong(*(const uint32_t *)(hd + 4));
		/* x86_64 の分が 2 つ以上 (x86_64 と x86_64h など): sites_macho_file はどれも調べるので、全部を送ってもらう */
		int nx = 0;
		for (uint32_t i = 0; i < narch && 8 + (i + 1) * 20 <= 4096; i++)
			nx += _byteswap_ulong(*(const uint32_t *)(hd + 8 + i * 20)) == CPU_TYPE_X86_64;
		for (uint32_t i = 0; nx == 1 && i < narch && 8 + (i + 1) * 20 <= 4096; i++) {
			const uint8_t *a = hd + 8 + i * 20;
			uint32_t cpu = _byteswap_ulong(*(const uint32_t *)a);
			uint32_t off = _byteswap_ulong(*(const uint32_t *)(a + 8)), sz = _byteswap_ulong(*(const uint32_t *)(a + 12));
			if (cpu != CPU_TYPE_X86_64 || (uint64_t)off + sz > size)
				continue;
			s->need_off = off;
			s->need_end = off + (sz < (1u << 20) ? sz : (1u << 20));
			s->slice_end = (uint64_t)off + sz;
			return;
		}
	}
	/* 分からない形: 全部 */
	s->wr[0][0] = 0;
	s->wr[0][1] = size;
	s->nwr = 1;
	s->want_ready = 1;
}

/* WANT: 次に送ってほしい位置 (off 以上)。大きさ以上なら送り終わり */
static int64_t rt_want(uint64_t h, uint64_t off)
{
	struct rtslot *s = rt_slot(h);
	if (!s)
		return -1;
	s->want = 1;
	if (s->dsc)
		return (int64_t)off; /* 共有キャッシュは全部 */
	if (!s->want_ready) {
		if (s->done < s->need_end)
			return (int64_t)(off > s->need_off ? off : s->need_off); /* まず x86_64 の分の頭 */
		/* 頭が届いた: 一時のファイルから読んで範囲を決める */
		uint64_t n = s->need_end - s->need_off, got = 0;
		uint8_t *b = malloc((size_t)n);
		if (b && s->inmem) {
			memcpy(b, s->mem + s->need_off, (size_t)n); /* need_end は大きさを超えない (rt_want_plan) */
			got = n;
		}
		int ok = b && (s->inmem || read_at(s->h, s->need_off, b, n, &got) == 0) && got == n &&
			 rt_ranges_macho(s, b, (size_t)n, s->need_off, s->slice_end ? s->slice_end : s->key.size) == 0;
		free(b);
		if (!ok) {
			/* 決めきれない: 残りを全部 */
			s->wr[0][0] = s->need_off;
			s->wr[0][1] = s->key.size;
			s->nwr = 1;
		}
		s->want_ready = 1;
	}
	for (int i = 0; i < s->nwr; i++)
		if (s->wr[i][1] > off)
			return (int64_t)(off > s->wr[i][0] ? off : s->wr[i][0]);
	return (int64_t)s->key.size;
}


static int64_t rt_write(uint64_t h, uint64_t off, const void *buf, uint64_t len)
{
	struct rtslot *s = rt_slot(h);
	if (!s || off + len > s->key.size || (s->want ? off < s->done : off != s->done))
		return -1;
	OVERLAPPED ov = {0};
	ov.Offset = (DWORD)off;
	ov.OffsetHigh = (DWORD)(off >> 32);
	DWORD w = 0;
	LARGE_INTEGER q0, q1, qf;
	QueryPerformanceCounter(&q0);
	if (s->inmem)
		memcpy(s->mem + off, buf, (size_t)len);
	else if (!WriteFile(s->h, buf, (DWORD)len, &w, &ov) || w != len)
		return -1;
	QueryPerformanceCounter(&q1);
	QueryPerformanceFrequency(&qf);
	s->wms += (double)(q1.QuadPart - q0.QuadPart) * 1000.0 / (double)qf.QuadPart;
	s->done = off + len;
	s->sent += len;
	return 0;
}

static void rt_release(struct rtslot *s, int keep_key)
{
	AcquireSRWLockExclusive(&rt_lock);
	if (keep_key && rt_key_add(s->key) < 0)
		eprintf("ydkd-xnu: 取り込みの鍵のメモリが足りない\n");
	free(s->fin), free(s->tmp), free(s->guest);
	s->fin = s->tmp = s->guest = NULL;
	s->used = 0;
	ReleaseSRWLockExclusive(&rt_lock);
}

static void rt_abort(uint64_t h)
{
	struct rtslot *s = rt_slot(h);
	if (!s)
		return;
	if (s->h != INVALID_HANDLE_VALUE)
		CloseHandle(s->h);
	if (s->mem)
		VirtualFree(s->mem, 0, MEM_RELEASE);
	s->mem = NULL;
	if (!s->inmem)
		DeleteFileA(s->tmp);
	rt_release(s, 0);
}

/*
 * 調べるのに失敗した取り込みの鍵 (裏のスレッドで調べた時。BEGIN が -1 を返し、ゲストは取り込めないと見る。覚えないと BEGIN が
 * 新しい枠を渡し、待っているゲストの道が枠を漏らす)
 */
#define RT_FAILED 64
static struct rtkey rt_failed[RT_FAILED];
static unsigned rt_nfailed;

static int rt_is_failed(struct rtkey k)
{
	for (unsigned i = 0; i < rt_nfailed && i < RT_FAILED; i++)
		if (!cmp_rtkey(&rt_failed[i], &k))
			return 1;
	return 0;
}

/*
 * 書き終えたファイルを調べて表に足す (裏のスレッドか END の中で)。0 か -1。錠 (rt_add_lock) は files[] に足す所だけで取る。
 * 調べる所 (sites_macho_file、index_file、tab_write) はファイルごとのものしか触らないので、並べて走らせてよい
 * (置き場の id は gsabs_lock、表を当てる索引は page_patch_lock)
 */
static int rt_scan_file(struct rtslot *s, ULONGLONG t_sent, LARGE_INTEGER q_sent)
{
	char err[512] = "";
	int r = -1;
	(void)t_sent; /* 前の粗い時計 (GetTickCount64)。細かい時間は q_sent */
	/* 調べる所ごとの時間 (ms): 足す、解く、索引、表を書く、読み戻す、消す、混ぜる (todo の firstfast) */
	double ph[7] = {0};
	LARGE_INTEGER q_scan, qa, qb;
	QueryPerformanceCounter(&q_scan);
	qa = q_scan;
#define RT_PH(k) do { QueryPerformanceCounter(&qb); ph[k] += qpc_ms(qa, qb); qa = qb; } while (0)
	WIN32_FIND_DATAA fd;
	HANDLE fh = INVALID_HANDLE_VALUE;
	if (s->inmem) {
		/* メモリに持った中身: ファイルの代わりに大きさと時刻を作る */
		memset(&fd, 0, sizeof fd);
		fd.nFileSizeLow = (DWORD)s->key.size;
		fd.nFileSizeHigh = (DWORD)(s->key.size >> 32);
		GetSystemTimeAsFileTime(&fd.ftLastWriteTime);
	} else {
		fh = FindFirstFileA(s->fin, &fd);
	}
	uint32_t i = UINT32_MAX;
	struct pageidx *tab = NULL;
	size_t ntab = 0, tcap = 0;
	long tabpages = -1; /* 表だけの形にした (.ydktab) ならページの数 */
	if (s->inmem || fh != INVALID_HANDLE_VALUE) {
		if (fh != INVALID_HANDLE_VALUE)
			FindClose(fh);
		/* nfiles を増やしても、pidx に載るまではページの書き換えから見えない */
		AcquireSRWLockExclusive(&rt_add_lock);
		uint32_t at = nfiles;
		int ra;
		if (s->inmem) {
			struct memfile *m = malloc(sizeof *m);
			ra = -1;
			if (m) {
				m->p = s->mem;
				m->size = s->key.size;
				ra = add_file_h(s->guest, s->fin, memfile_handle(m), &fd);
				if (ra == 0)
					s->mem = NULL; /* files[] が持つ (閉じる時に hclose が返す) */
				else
					free(m);
			}
			if (ra != 0)
				snprintf(err, sizeof err, "ホストのファイルが多すぎるか、メモリが足りない");
		} else {
			ra = add_file(s->guest, s->fin, &fd, err, sizeof err);
		}
		ReleaseSRWLockExclusive(&rt_add_lock);
		RT_PH(0);
		if (ra == 0) {
			i = at;
			files[i].gsabs_allow = 1; /* 取り込みのファイル: 表にして page_patch が物理ページを覚えるので置き場を使ってよい */
			int sm = sites_macho_file(&files[i]);
			RT_PH(1);
			if (sm < 0)
				snprintf(err, sizeof err, "Mach-O が壊れている");
			else if (index_file(i, &tab, &ntab, &tcap, err, sizeof err) == 0)
				r = 0;
			RT_PH(2);
		}
	} else {
		snprintf(err, sizeof err, "書いたファイルが無い");
	}
	/*
	 * 表だけの形 (既定。環境変数 YDK_RTPATCH_BIN=1 で前の形 = 元のファイルを残す): 表を書いて索引に混ぜ、元のファイルは
	 * 閉じて消す。表を書けなければ前の形のまま (元のファイルを使う)
	 */
	if (r == 0 && files[i].gsabs_used && !tab_defer_on() && gsabs_save() < 0) {
		/* 表が gsabs.bin に無い id を持たないように、表だけの形にしない (元のファイルを残し、次の起動で調べ直す) */
		eprintf("ydkd-xnu: gsabs.bin を書けない (元のファイルを残す): %s\n", s->guest);
	} else if (r == 0 && !(getenv("YDK_RTPATCH_BIN") && *getenv("YDK_RTPATCH_BIN") == '1')) {
		char terr[512] = "";
		tabpages = tab_write(i, s->key.h, terr, sizeof terr, 1, NULL);
		RT_PH(3);
		if (tabpages < 0) {
			eprintf("ydkd-xnu: 表だけの形にできない (元のファイルを残す): %s: %s%s\n", s->guest, terr,
				files[i].gsabs_used ? "。低い番地の置き場のサイトがあるので、そのページを踏むと SIGSEGV になる" : "");
		} else {
			/* 表は tab_write が確かめて索引に足した (ディスクへはその場か裏で書く)。元の中身は閉じて捨てる */
			RT_PH(4);
			free(tab);
			tab = NULL;
			ntab = 0;
			hclose(files[i].h);
			files[i].h = INVALID_HANDLE_VALUE;
			if (!s->inmem)
				DeleteFileA(s->fin);
			RT_PH(5);
		}
	}
	if (r != 0) {
		/* 残すと次の起動が壊れた Mach-O として止まる */
		if (i != UINT32_MAX && files[i].h != INVALID_HANDLE_VALUE) {
			hclose(files[i].h);
			files[i].h = INVALID_HANDLE_VALUE;
		}
		if (s->mem) {
			VirtualFree(s->mem, 0, MEM_RELEASE);
			s->mem = NULL;
		}
		if (!s->inmem)
			DeleteFileA(s->fin);
	}
	if (r == 0 && ntab) {
		qsort(tab, ntab, sizeof *tab, cmp_pidx);
		AcquireSRWLockExclusive(&page_patch_lock);
		struct pageidx *n = grow(pidx, &pidx_cap, npidx + ntab, sizeof *pidx);
		if (n) {
			pidx = n;
			/* 後ろから並べて混ぜる */
			size_t a = npidx, b = ntab, o = npidx + ntab;
			while (b > 0) {
				if (a > 0 && pidx[a - 1].hash > tab[b - 1].hash)
					pidx[--o] = pidx[--a];
				else
					pidx[--o] = tab[--b];
			}
			npidx += ntab;
		} else {
			snprintf(err, sizeof err, "ページの表のメモリが足りない");
			r = -1;
		}
		ReleaseSRWLockExclusive(&page_patch_lock);
		RT_PH(6);
	}
#undef RT_PH
	free(tab);
	LARGE_INTEGER q_end;
	QueryPerformanceCounter(&q_end);
	if (r == 0)
		eprintf("ydkd-xnu: 書き換えの表に取り込んだ: %s (%llu バイト、パッチ %zu 個、ページ %zu 枚%s。送る %.0f ms (%.1f MB、うちホストの書き "
			"%.1f ms、作る %.1f ms、ゲストの読み %.1f ms / %u 回)、順番を待つ %.0f ms、調べる %.0f ms (足す %.1f、解く %.1f、索引 %.1f、"
			"表を書く %.1f、読み戻す %.1f、消す %.1f、混ぜる %.1f)%s)\n", s->guest, (unsigned long long)s->key.size, files[i].npt,
			tabpages >= 0 ? (size_t)tabpages : ntab, tabpages >= 0 ? "、表だけ" : "", qpc_ms(s->q0, q_sent),
			(double)s->sent / 1048576.0, s->wms, s->cms, s->gms, s->gcalls, qpc_ms(q_sent, q_scan), qpc_ms(q_scan, q_end),
			ph[0], ph[1], ph[2], ph[3], ph[4], ph[5], ph[6],
			tabpages < 0 && (rt_fast || s->inmem) ? "。元の中身はメモリか途中の置き場にあり、次の起動で取り込み直す" : "");
	else
		eprintf("ydkd-xnu: 書き換えの表に取り込めない: %s: %s\n", s->guest, err);
	if (r != 0) {
		AcquireSRWLockExclusive(&rt_lock);
		rt_failed[rt_nfailed++ % RT_FAILED] = s->key;
		ReleaseSRWLockExclusive(&rt_lock);
	}
	rt_release(s, r == 0);
	return r;
}

/*
 * 裏のスレッドで調べる (環境変数 YDK_INGEST_ASYNC=0 で前の形 = END の中で調べる)。END は YDK_INGEST_SCANNING を返し、ゲストは
 * 眠りながら BEGIN で終わりを待つ (共有キャッシュと同じ道)。前は END の中で調べ、その間ゲストの CPU が 1 つ止まり、ほかの
 * ファイルは rt_add_lock の順番を待った (Safari の更新の後の初回で 34 個、調べる 5.5〜8.0 秒の多くが順番待ち)。
 * 同時に調べる数はホストの CPU の数 - 2 (2〜12。環境変数 YDK_INGEST_THREADS で決める)。12-06 の昼に 8 → 12: iOS シミュレーターの
 * 初めての起動で、launchd_sim が 70 ほどのデーモンを一度に起こし、1 個あたり 2.5〜3.4 秒の順番待ちが出た (todo の firstfast)
 */
static HANDLE rt_sem;
struct rt_job {
	struct rtslot *s;
	ULONGLONG t_sent;
	LARGE_INTEGER q_sent;
};

static DWORD WINAPI rt_scan_thread(void *arg)
{
	struct rt_job *j = arg;
	WaitForSingleObject(rt_sem, INFINITE);
	rt_scan_file(j->s, j->t_sent, j->q_sent);
	ReleaseSemaphore(rt_sem, 1, NULL);
	free(j);
	return 0;
}

static int rt_async_on(void)
{
	static volatile LONG v = -1;
	if (v < 0) {
		const char *e = getenv("YDK_INGEST_ASYNC");
		int on = !(e && *e == '0');
		if (on) {
			SYSTEM_INFO si;
			GetSystemInfo(&si);
			LONG n = (LONG)si.dwNumberOfProcessors - 2;
			n = n < 2 ? 2 : (n > 12 ? 12 : n);
			const char *te = getenv("YDK_INGEST_THREADS");
			if (te && atoi(te) > 0)
				n = atoi(te) > 64 ? 64 : atoi(te);
			HANDLE sem = CreateSemaphoreA(NULL, n, n, NULL);
			if (sem && InterlockedCompareExchangePointer((PVOID volatile *)&rt_sem, sem, NULL) != NULL)
				CloseHandle(sem);
			on = rt_sem != NULL;
		}
		InterlockedExchange(&v, on);
	}
	return v > 0;
}

/* 書き終えたファイルを調べて表に足す。gns と gcalls はゲストがファイルを読むのに掛かった時間 (ns) と回数 (前のゲストは 0) */
static int64_t rt_end(uint64_t h, uint64_t gns, uint64_t gcalls)
{
	struct rtslot *s = rt_slot(h);
	if (!s)
		return -1;
	s->gms = (double)gns / 1e6;
	s->gcalls = (uint32_t)gcalls;
	/* 範囲だけ送ってもらった: ファイルの大きさを元に (後ろの送らない所も穴) */
	int part = s->want && !s->dsc && s->want_ready;
	if (s->inmem) {
		if (part ? s->done > s->key.size : s->done != s->key.size) {
			eprintf("ydkd-xnu: 取り込みを終えられない: %s\n", s->guest);
			rt_abort(h);
			return -1;
		}
	} else if (part) {
		LARGE_INTEGER e;
		e.QuadPart = (LONGLONG)s->key.size;
		if (!SetFilePointerEx(s->h, e, NULL, FILE_BEGIN) || !SetEndOfFile(s->h))
			part = 0;
	}
	/* メモリに持った中身はファイルにしない (調べる時に中身を files[] に渡す) */
	if (!s->inmem) {
		CloseHandle(s->h);
		s->h = INVALID_HANDLE_VALUE;
		if ((part ? s->done > s->key.size : s->done != s->key.size) || !MoveFileExA(s->tmp, s->fin, MOVEFILE_REPLACE_EXISTING)) {
			eprintf("ydkd-xnu: 取り込みを終えられない: %s\n", s->guest);
			rt_abort(h);
			return -1;
		}
	}
	if (s->dsc) {
		AcquireSRWLockExclusive(&rt_lock);
		int64_t d = rt_dsc_arrived(s->fin, s->key, s->guest);
		ReleaseSRWLockExclusive(&rt_lock);
		if (d < 0)
			eprintf("ydkd-xnu: 共有キャッシュのファイルを組にできない: %s\n", s->guest);
		rt_release(s, 0);
		return d;
	}
	ULONGLONG t_sent = GetTickCount64(); /* ゲストが送り終えた (ここから調べる) */
	LARGE_INTEGER q_sent;
	QueryPerformanceCounter(&q_sent);
	if (rt_async_on()) {
		struct rt_job *j = malloc(sizeof *j);
		HANDLE th = j ? CreateThread(NULL, 0, rt_scan_thread, j, CREATE_SUSPENDED, NULL) : NULL;
		if (th) {
			j->s = s;
			j->t_sent = t_sent;
			j->q_sent = q_sent;
			ResumeThread(th);
			CloseHandle(th);
			return YDK_INGEST_SCANNING; /* 枠は使ったまま: 調べ終わるまで BEGIN は BUSY */
		}
		free(j);
	}
	return rt_scan_file(s, t_sent, q_sent);
}

static int64_t code_ingest(uint32_t phase, uint64_t a, uint64_t b, uint64_t c, uint64_t d)
{
	switch (phase) {
	case YDK_INGEST_BEGIN:
		return rt_begin((const uint8_t *)(uintptr_t)a, b, (const char *)(uintptr_t)c);
	case YDK_INGEST_WRITE:
		return rt_write(a, b, (const void *)(uintptr_t)c, d);
	case YDK_INGEST_END:
		return rt_end(a, b, c);
	case YDK_INGEST_ABORT:
		rt_abort(a);
		return 0;
	case YDK_INGEST_DSC_REF:
	case YDK_INGEST_DSC_BOX:
	case YDK_INGEST_DSC_NEXT:
	case YDK_INGEST_DSC_DATA:
		return dscfill_ingest(phase, a, b, c, d); /* 共有キャッシュの中身をゲストに読ませる (dscfill.c) */
	case YDK_INGEST_WANT:
		return rt_want(a, b);
	}
	return -1;
}

int64_t hostfs_code_ingest(uint32_t phase, uint64_t a, uint64_t b, uint64_t c, uint64_t d)
{
	uint64_t t0 = ydk_perf ? __rdtsc() : 0;
	int64_t r = code_ingest(phase, a, b, c, d);
	if (ydk_perf && phase < 4) {
		InterlockedIncrement64(&perf_ing_n[phase]);
		InterlockedAdd64(&perf_ing_t[phase], (LONG64)(__rdtsc() - t0));
	}
	return r;
}

/*
 * 今の --rtpatch の元のファイル (前の形で取り込んだもの) を表だけの形にする (環境変数 YDK_RTPATCH_COMPACT=1。起動の時、
 * 索引を作った後で 1 度)。共有キャッシュ (dsc-*) はまだ前の形。表を書いて確かめるだけで、元のファイルは消さない
 * (確かめた後で手で脇へ移す。次の起動からは横の表が使われ、元のファイルは読まれない)
 */
static void tab_compact_all(void)
{
	const char *e = getenv("YDK_RTPATCH_COMPACT"); /* 1 か only (main.c が変えた後でゲストを起こさずに終わる) */
	if (!e || (strcmp(e, "1") && strcmp(e, "only")) || !rt_dir)
		return;
	size_t rl = strlen(rt_dir);
	long nf = 0, np = 0, nfail = 0;
	for (uint32_t i = nvisible; i < nfiles; i++) {
		struct hfile *f = &files[i];
		if (f->h == INVALID_HANDLE_VALUE || _strnicmp(f->win, rt_dir, rl) || f->win[rl] != '\\' || strchr(f->win + rl + 1, '\\'))
			continue; /* --rtpatch の直下だけ (dsc-* の下は共有キャッシュ) */
		uint8_t hd[4096];
		uint64_t got = 0;
		memset(hd, 0, sizeof hd);
		if (read_at(f->h, 0, hd, sizeof hd, &got) < 0 || got < 8)
			continue;
		char err[512] = "";
		long r = tab_write(i, page_hash(hd), err, sizeof err, 0, NULL);
		if (r < 0) {
			nfail++;
			eprintf("ydkd-xnu: 表だけの形にできない: %s\n", err);
		} else {
			nf++;
			np += r;
		}
	}
	eprintf("ydkd-xnu: 表だけの形に変えた: ファイル %ld 個 (ページ %ld 枚)、できなかった %ld 個。確かめ済み\n", nf, np, nfail);
}

/*
 * 共有キャッシュの組のファイル (本体と subcache) の表を、単体のファイルと同じ形 (.ydktab) で rtpatch の直下に書く (環境変数
 * YDK_DSCTAB=1。12-06、元の写しをディスクから消す段の 1 歩目)。名前は <頭 4KB のハッシュ>-<大きさ>-<名前>.ydktab で、次の起動から
 * tab_load が索引と取り込みの鍵に足す (写しが無くても、ゲストが送り直さず、ページは表の道で書き換わる)。dsc-<UUID>\ の中に
 * 置かないのは、横に表があると walk_patch が元のファイルを足さず、組 (影の元) ができなくなるため。tab_write が書き換えのある
 * ページごとに「表で当てた結果 = 写しで当てた結果」を確かめてから書く。写しの読みは HDD で遅いので、起動を待たせず裏で
 */
static DWORD WINAPI dsc_tab_thread(void *arg)
{
	(void)arg;
	long nf = 0, np = 0, nskip = 0, nfail = 0;
	ULONGLONG t0 = GetTickCount64();
	LONG ng = ndscg;
	for (LONG g = 0; g < ng; g++) {
		for (uint32_t k = 0; k < dscg[g].n; k++) {
			uint32_t i = dscg[g].file[k];
			struct hfile *f = &files[i];
			uint8_t hd[4096];
			uint64_t got = 0;
			memset(hd, 0, sizeof hd);
			if (f->h == INVALID_HANDLE_VALUE) {
				nskip++; /* 写しの無い組 (見出しから): 表はもうある */
				continue;
			}
			if (read_at(f->h, 0, hd, sizeof hd, &got) < 0 || got < 8) {
				nfail++;
				continue;
			}
			const char *base = strrchr(f->win, '\\');
			base = base ? base + 1 : f->win;
			char path[MAX_PATH * 2 + 64];
			if ((size_t)snprintf(path, sizeof path, "%s\\%016llx-%llu-%s.ydktab", rt_dir, (unsigned long long)page_hash(hd),
					     (unsigned long long)f->size, base) >= sizeof path) {
				nfail++;
				continue;
			}
			if (tab_valid(path)) {
				nskip++;
				continue;
			}
			char err[512] = "";
			long r = tab_write(i, page_hash(hd), err, sizeof err, 0, path);
			if (r < 0) {
				nfail++;
				eprintf("ydkd-xnu: 共有キャッシュの表を書けない: %s\n", err);
			} else {
				nf++;
				np += r;
			}
		}
	}
	eprintf("ydkd-xnu: 共有キャッシュの表 (YDK_DSCTAB): 書いた %ld 個 (ページ %ld 枚)、もうあった %ld 個、できなかった %ld 個 (%llu ms)\n",
		nf, np, nskip, nfail, (unsigned long long)(GetTickCount64() - t0));
	return 0;
}

static void dsc_tab_start(void)
{
	const char *e = getenv("YDK_DSCTAB");
	if (!e || !rt_dir || !ndscg)
		return;
	if (!strcmp(e, "only")) {
		dsc_tab_thread(NULL); /* その場で書く (main.c がゲストを起こさずに終わる) */
		return;
	}
	if (*e != '1')
		return;
	HANDLE th = CreateThread(NULL, 0, dsc_tab_thread, NULL, 0, NULL);
	if (th) {
		SetThreadPriority(th, THREAD_PRIORITY_BELOW_NORMAL);
		CloseHandle(th);
	}
}
/*
 * 共有キャッシュの組の見出しのファイル (rtpatch\dsc-<UUID>.ydkdsch。12-06、元の写しをディスクから消す段)。写しのある起動で、影の
 * 見出しと __DATA_CONST の影の見出しを作り終えた時 (shadow.c の build_thread) に書く。中身: 組の各ファイルの名前と大きさ、書き換えの
 * 一覧 (.ydkpatch と同じ)、hostfs_read で読んだ範囲の元の中身 (ヘッダー、mapping の表、slide の表など)、作った時の切り替え。
 * 写しの無い起動では、これから中身の無い項目 (h は INVALID_HANDLE_VALUE) を作って組を登録する。影 (.ydkshadow) が今の表と合えば
 * そのまま使い、合わなければ作れずに影なしで動く (写しが無いので作り直さない)。ページは共有キャッシュの表 (YDK_DSCTAB) で書き換わる
 */
#define DSCH_MAGIC "YDKDSCH1"
static void dsch_tag(char *out, size_t n)
{
	snprintf(out, n, "g%ds%xgs%dsc%dsi%d%s", GEN_VERSION, YDK_TSD_TEB_OFF, gs_enabled(), sys_enabled(), sidt_enabled(),
		 gsmove_enabled() ? "gm1" : "");
}

/*
 * 書く時の名前は dsc-<UUID>-<切り替え>.ydkdsch (12-13、todo の dsctag)。前は dsc-<UUID>.ydkdsch の 1 つで、書き換えの切り替えの違う起動
 * (インストールの稽古の -Fast なし) が毎日の見出しを上書きし、毎日の起動が影なしになった。切り替えごとに並べて残す。読む側
 * (dsc_manifest_load_all) は dsc-*.ydkdsch を全部見て、中の切り替えが今と同じ物だけ使う (前の名前のファイルもそのまま読める)
 */
static int dsch_path(const uint8_t uuid[16], char *out, size_t n)
{
	char u[33], tag[32] = {0};
	for (int i = 0; i < 16; i++)
		snprintf(u + i * 2, 3, "%02x", uuid[i]);
	dsch_tag(tag, sizeof tag);
	return rt_dir && (size_t)snprintf(out, n, "%s\\dsc-%s-%s.ydkdsch", rt_dir, u, tag) < n;
}

void hostfs_dsc_manifest_save(const uint8_t uuid[16])
{
	uint32_t grp[64];
	int n = hostfs_dsc_group(uuid, grp, 64);
	char path[MAX_PATH * 2 + 64], tmp[MAX_PATH * 2 + 72];
	if (n <= 0 || !dsch_path(uuid, path, sizeof path))
		return;
	for (int k = 0; k < n; k++)
		if (files[grp[k]].h == INVALID_HANDLE_VALUE)
			return; /* 見出しから作った組 (写しが無い): 書き直さない */
	snprintf(tmp, sizeof tmp, "%s.tmp", path);
	FILE *fp = fopen(tmp, "wb");
	if (!fp)
		return;
	char tag[32] = {0};
	dsch_tag(tag, sizeof tag);
	uint32_t un = (uint32_t)n;
	uint64_t nr = 0, bytes = 0;
	int ok = fwrite(DSCH_MAGIC, 1, 8, fp) == 8 && fwrite(uuid, 1, 16, fp) == 16 && fwrite(tag, 1, sizeof tag, fp) == sizeof tag &&
		 fwrite(&un, 4, 1, fp) == 1;
	AcquireSRWLockShared(&hrange_lock);
	for (int k = 0; ok && k < n; k++) {
		const struct hfile *f = &files[grp[k]];
		char name[96] = {0};
		const char *b = strrchr(f->win, '\\');
		snprintf(name, sizeof name, "%s", b ? b + 1 : f->win);
		uint64_t size = f->size, npt = f->npt, blen = f->blen, nrg = f->nrg;
		ok = fwrite(name, 1, sizeof name, fp) == sizeof name && fwrite(&size, 8, 1, fp) == 1 && fwrite(&npt, 8, 1, fp) == 1 &&
		     fwrite(&blen, 8, 1, fp) == 1 && (npt == 0 || fwrite(f->pt, sizeof *f->pt, (size_t)npt, fp) == npt) &&
		     (blen == 0 || fwrite(f->blob, 1, (size_t)blen, fp) == blen) && fwrite(&nrg, 8, 1, fp) == 1;
		for (size_t r = 0; ok && r < f->nrg; r++) {
			ok = fwrite(&f->rg[r].off, 8, 1, fp) == 1 && fwrite(&f->rg[r].len, 8, 1, fp) == 1 &&
			     fwrite(f->rg[r].p, 1, (size_t)f->rg[r].len, fp) == f->rg[r].len;
			nr++;
			bytes += f->rg[r].len;
		}
	}
	ReleaseSRWLockShared(&hrange_lock);
	if (fclose(fp) != 0)
		ok = 0;
	if (!ok || !MoveFileExA(tmp, path, MOVEFILE_REPLACE_EXISTING)) {
		DeleteFileA(tmp);
		eprintf("ydkd-xnu: 共有キャッシュの見出しを書けない: %s\n", path);
		return;
	}
	eprintf("ydkd-xnu: 共有キャッシュの見出しを書いた: %s (ファイル %d 個、範囲 %llu 個、%.1f KB、%s)\n", path, n, (unsigned long long)nr,
		(double)bytes / 1024.0, tag);
}

/* 写しの無い組を見出しのファイルから登録する (hostfs_finish。walk_patch と hostfs_finish_scan の後) */
static void dsc_manifest_load_all(void)
{
	if (!rt_dir)
		return;
	char pat[MAX_PATH * 2 + 16];
	snprintf(pat, sizeof pat, "%s\\dsc-*.ydkdsch", rt_dir);
	WIN32_FIND_DATAA fd;
	HANDLE fh = FindFirstFileA(pat, &fd);
	if (fh == INVALID_HANDLE_VALUE)
		return;
	do {
		char path[MAX_PATH * 2 + 64];
		snprintf(path, sizeof path, "%s\\%s", rt_dir, fd.cFileName);
		FILE *fp = fopen(path, "rb");
		if (!fp)
			continue;
		char magic[8], tag[32], want[32] = {0};
		uint8_t uuid[16];
		uint32_t n = 0, gtmp[64];
		dsch_tag(want, sizeof want);
		int ok = fread(magic, 1, 8, fp) == 8 && !memcmp(magic, DSCH_MAGIC, 8) && fread(uuid, 1, 16, fp) == 16 &&
			 fread(tag, 1, sizeof tag, fp) == sizeof tag && fread(&n, 4, 1, fp) == 1 && n > 0 && n <= 64;
		if (ok && hostfs_dsc_group(uuid, gtmp, 64) > 0) {
			fclose(fp); /* 写しのある組 (今の起動で登録した): 見出しは要らない */
			continue;
		}
		if (ok && memcmp(tag, want, sizeof tag)) {
			eprintf("ydkd-xnu: 共有キャッシュの見出しは書き換えの切り替えが違うので使わない (影なしで動く): %s (%.32s、今 %s)\n", path, tag, want);
			fclose(fp);
			continue;
		}
		uint32_t first = nfiles, group[64];
		char hex[33];
		for (int i = 0; i < 16; i++)
			snprintf(hex + i * 2, 3, "%02x", uuid[i]);
		for (uint32_t k = 0; ok && k < n; k++) {
			char name[96];
			uint64_t size = 0, npt = 0, blen = 0, nrg = 0;
			ok = nfiles < MAX_HFILES && fread(name, 1, sizeof name, fp) == sizeof name && fread(&size, 8, 1, fp) == 1 &&
			     fread(&npt, 8, 1, fp) == 1 && fread(&blen, 8, 1, fp) == 1 && npt < (1u << 26) && blen < (1u << 30);
			if (!ok)
				break;
			name[sizeof name - 1] = 0;
			struct hfile *f = &files[nfiles];
			memset(f, 0, sizeof *f);
			char w[MAX_PATH * 2 + 128];
			snprintf(w, sizeof w, "%s\\dsc-%s\\%s", rt_dir, hex, name);
			f->guest = _strdup("");
			f->win = _strdup(w);
			f->h = INVALID_HANDLE_VALUE;
			f->size = size;
			f->pt = malloc((size_t)(npt ? npt : 1) * sizeof *f->pt);
			f->blob = malloc((size_t)(blen ? blen : 1));
			f->npt = f->ptcap = (size_t)npt;
			f->blen = f->bcap = (size_t)blen;
			ok = f->guest && f->win && f->pt && f->blob && (npt == 0 || fread(f->pt, sizeof *f->pt, (size_t)npt, fp) == npt) &&
			     (blen == 0 || fread(f->blob, 1, (size_t)blen, fp) == blen) && fread(&nrg, 8, 1, fp) == 1 && nrg < 65536;
			for (uint64_t r = 0; ok && r < nrg; r++) {
				uint64_t off = 0, len = 0;
				ok = fread(&off, 8, 1, fp) == 1 && fread(&len, 8, 1, fp) == 1 && len <= ((uint64_t)16 << 20);
				uint8_t *p = ok ? malloc((size_t)(len ? len : 1)) : NULL;
				struct hrange *g = ok ? grow(f->rg, &f->rgcap, f->nrg + 1, sizeof *f->rg) : NULL;
				ok = p && g && fread(p, 1, (size_t)len, fp) == len;
				if (g)
					f->rg = g;
				if (ok)
					f->rg[f->nrg++] = (struct hrange){off, len, p};
				else
					free(p);
			}
			table[nfiles] = (struct ydk_hfile){f->guest, f->size, 0, 0644u, 0};
			group[k] = nfiles++;
		}
		fclose(fp);
		if (!ok) {
			eprintf("ydkd-xnu: 共有キャッシュの見出しを読めない (使わない): %s\n", path);
			nfiles = first; /* 足しかけた項目は捨てる (メモリは起動の間そのまま) */
			continue;
		}
		dsc_record(uuid, group, n);
		eprintf("ydkd-xnu: 共有キャッシュの組を見出しから登録した (写しなし): %s (ファイル %u 個)\n", path, n);
	} while (FindNextFileA(fh, &fd));
	FindClose(fh);
}
/* --- 小さな塊 (host ops 版 35 の blob_get / blob_put。shadow_ydk.c の名前ごとの単位の表など、起動をまたいで覚えるもの) --- */

static int blob_path(const char *name, char *out, size_t cap)
{
	if (!rt_dir || !name || !name[0])
		return -1;
	size_t n = 0;
	for (const char *c = name; *c; c++, n++)
		if (n >= 32 || !(isalnum((unsigned char)*c) || *c == '-' || *c == '.' || *c == '_'))
			return -1;
	return (size_t)snprintf(out, cap, "%s\\blob-%s.bin", rt_dir, name) < cap ? 0 : -1;
}

int64_t hostfs_blob_get(const char *name, void *buf, uint64_t len)
{
	char p[MAX_PATH * 2];
	if (blob_path(name, p, sizeof p) < 0)
		return -1;
	HANDLE h = CreateFileA(p, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
	if (h == INVALID_HANDLE_VALUE)
		return 0;
	uint64_t got = 0;
	int r = read_at(h, 0, buf, len, &got);
	CloseHandle(h);
	return r < 0 ? -1 : (int64_t)got;
}

int64_t hostfs_blob_put(const char *name, const void *buf, uint64_t len)
{
	char p[MAX_PATH * 2], t[MAX_PATH * 2 + 8];
	if (blob_path(name, p, sizeof p) < 0 || len > (16u << 20))
		return -1;
	snprintf(t, sizeof t, "%s.tmp", p);
	FILE *fp = fopen(t, "wb");
	int ok = fp && fwrite(buf, 1, (size_t)len, fp) == len;
	if (fp && fclose(fp) != 0)
		ok = 0;
	if (!ok || !MoveFileExA(t, p, MOVEFILE_REPLACE_EXISTING)) {
		DeleteFileA(t);
		return -1;
	}
	return 0;
}
