/*
 * SPDX-License-Identifier: MIT
 *
 * AOT のファイル (a64.aot) の形。読み書きするのは ydkproc (aot.c)、詰め直すのは ydkd-xnu (aottidy.c)
 */
#pragma once
#include <windows.h>
#include <stdint.h>
#include <string.h>
#include <x86intrin.h>

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
typedef int32_t i32;
typedef int64_t i64;

#define AOT_MAGIC 0x46544f4134364159ull /* "YA64AOTF" (2026-12-20: F: ループ昇格 jpromo を cblk 末尾へ追加) */
#ifndef JPROMO_MAX
#define JPROMO_MAX 6
struct jpromo {
	u16 lo, hi;          /* ブロック先頭からのコード位置 [lo, hi) */
	u8 n, pad[3];        /* 昇格本数 (1..JPROMO_MAX) */
	u8 orig[JPROMO_MAX]; /* 借りた常駐ゲスト番号 */
	u8 hot[JPROMO_MAX];  /* 昇格した非常駐ゲスト番号 */
};
_Static_assert(sizeof(struct jpromo) == 20, "jpromo");
#endif
/*
 * 共有キャッシュの分のファイル (dsc\<UUID>.aot。2026-12-19): 先に変換する道具 (aottool.c の build-dsc) だけが書き、ydkproc は読むだけ。
 * 鍵は共有キャッシュの UUID とページの番号 (キャッシュの頭から数えた 4 KB のページ) で、元のページの写しは持たない。代わりに塊に中身のハッシュ (8 バイト) を
 * 入れ、使う前に今の中身と比べる (ydkproc が直した命令のあるページなどは合わないので、a64.aot の側か、実行中の変換になる)。
 * ハッシュだけで見分けてよい訳: 書くのは道具だけで、ゲストは中身を足せない。ゲストが同じハッシュのページを作っても、使うのはそのプロセスだけ。
 * 並び: dhead、4096 から u32 index[npages] (塊の位置 / 64。0 は無い)、dsc_data() から塊
 */
#define DSC_MAGIC 0x4143534434364159ull /* "YA64DSCA" (2026-12-20: A: cblk に jpromo を追加) */
#define DSC_INDEX 4096
struct dhead {
	u64 magic, stamp;
	u32 feat, npages;
	u8 uuid[16];
	u64 base; /* 道具が見た時の、キャッシュの頭の番地 (slide の前)。使う側は自分の頭の番地から数える */
	u64 used;
	u64 pad;
};
_Static_assert(sizeof(struct dhead) == 64, "dhead");
static inline u64 dsc_data(u32 npages)
{
	return (DSC_INDEX + 4ull * npages + 0xffff) & ~0xffffull;
}
/*
 * direct map 用の共有キャッシュのファイル (<dir>\<UUID>.dmaot。2026-12-20):
 * ページをコピーもリロケーションもせず PAGE_EXECUTE_READ で直に写して実行する。
 * 並び:
 *   0..4095:        struct dmhead (64 B)
 *   4096..:         u32 dindex[npages] (dmchunk の位置 >> 6。0 は無い、または TBFIX で除外)
 *   dsc_data():     island (pool_data + stub jmp [rbp+...]。約 512 MB ごと) と dmchunk の並び (VA 昇順、64 B 揃え)
 *   rev_off..:      struct dmrev drev[nrev] (host_off 昇順、フォルト・例外時の逆引き用)
 */
#define DMAP_MAGIC 0x32414d4434364159ull /* "YA64DMA2" (2026-12-20: dmblk に jpromo を追加) */
struct dmhead {
	u64 magic, stamp;
	u32 feat, npages;
	u8 uuid[16];
	u64 base;           /* 共有キャッシュの頭の番地 (slide の前) */
	u64 used;           /* ファイル全体の使用サイズ */
	u64 rev_off;        /* drev[] のファイル内位置 */
	u32 nrev, kind;     /* drev[] の要素数、種類 (0: DSC、2: dyld、3: ふつうのプログラムとライブラリ、4: iOS シミュレーターの共有キャッシュ) */
	u64 code_lo, code_hi; /* 実行コード領域のファイル内範囲 [code_lo, code_hi) */
	u64 entry_off, entry_sig; /* kind==2: エントリポイントの base からの差と先頭 8 バイト (page 0 未マップ時の照合用)。kind==3: 見出しの長さとハッシュ */
};
_Static_assert(sizeof(struct dmhead) == 104, "dmhead");
/* kind 3 のファイルと一覧は <dir>\img の下 (数千個になるので、dyld を探す所と分ける)。一覧 (images.idx) は、頭の 16 バイト (magic、数) の後ろに、UUID の順 */
#define IMGIDX_MAGIC 0x31584449494d4159ull /* "YAMIIDX1" */
#define IMG_HDR_MAX 65536u /* 見出し (load command の終わりまで) の長さの上限 */
struct imgidx {
	u8 uuid[16];
	u64 hash;
	u32 npages, mb; /* mb: ファイルの大きさ (MB、切り上げ)。席の種類を選ぶ */
};
_Static_assert(sizeof(struct imgidx) == 32, "imgidx");
struct dmchunk {
	u32 pg_idx;         /* 共有キャッシュの頭からのページ番号 */
	u16 nblk, pad;
	u32 code_off;       /* この dmchunk の頭からのコード位置 (16 B 揃え) */
	u32 code_size;
};
_Static_assert(sizeof(struct dmchunk) == 16, "dmchunk");
struct dmchk {
	u16 code_off;       /* ブロック先頭からのコード位置 */
	u16 map_nib;        /* map のニブル位置 (byte_off * 2 + hi) */
};
_Static_assert(sizeof(struct dmchk) == 4, "dmchk");
struct dmblk {
	u32 host;           /* dmchunk のコード領域の頭からの位置 (16 B 揃え) */
	u16 idx, size;      /* ページ内命令番号、コードの大きさ */
	u16 n, nmap;
	/* 直後に map[nmap]、ent[(n + 7) / 8]、2 B 揃え、chk[dmblk_nchk(n)]、4 B 揃え */
};
_Static_assert(sizeof(struct dmblk) == 12, "dmblk");
struct dmrev {
	u32 host_off_q;     /* ブロックのコードのファイル内位置 >> 4 (64 GB まで) */
	u32 chunk_off_q;    /* dmchunk のファイル内位置 >> 6 (256 GB まで) */
};
_Static_assert(sizeof(struct dmrev) == 8, "dmrev");
static inline u32 dmblk_idx(const struct dmblk *db)
{
	return db->idx & 0x3ffu;
}
static inline u32 dmblk_npromo(const struct dmblk *db)
{
	return db->idx >> 10;
}
static inline u32 dmblk_nchk(u32 n)
{
	return n > 128 ? (n - 1) >> 7 : 0; /* 128 命令ごとのチェックポイント (最大 7 個 = 28 B) */
}
static inline u32 dmblk_chk_off(const struct dmblk *db)
{
	return ((u32)sizeof *db + db->nmap + (db->n + 7u) / 8 + 1u) & ~1u;
}
static inline u32 dmblk_promo_off(const struct dmblk *db)
{
	return (dmblk_chk_off(db) + dmblk_nchk(db->n) * (u32)sizeof(struct dmchk) + 3u) & ~3u;
}
static inline u32 dmblk_size(const struct dmblk *db)
{
	return dmblk_promo_off(db) + dmblk_npromo(db) * (u32)sizeof(struct jpromo);
}
static inline const u8 *dmblk_map(const struct dmblk *db)
{
	return (const u8 *)(db + 1);
}
static inline const u8 *dmblk_ent(const struct dmblk *db)
{
	return dmblk_map(db) + db->nmap;
}
static inline const struct dmchk *dmblk_chk(const struct dmblk *db)
{
	return (const struct dmchk *)(const void *)((const u8 *)db + dmblk_chk_off(db));
}
static inline const struct jpromo *dmblk_promo(const struct dmblk *db)
{
	return (const struct jpromo *)(const void *)((const u8 *)db + dmblk_promo_off(db));
}
#define GROW ((u64)64 << 20)
#define CHUNK_MAGIC 0x4b4e4843u
#define SLOTS (1u << 19)
#define HOT_OFF ((4096 + (u64)SLOTS * sizeof(struct slot) + 0xffff) & ~(u64)0xffff)
#define DATA_OFF ((HOT_OFF + sizeof(struct hot) + 0xffff) & ~(u64)0xffff)
#define HOT_N 4096
#define HOT_CAND 65536
#define CHUNK_MAX (8u << 20) /* 塊の大きさの上限 (書く時の入れ物) */

struct slot {
	u64 hash, off;
};
struct head {
	u64 magic, stamp, limit;
	volatile u64 used;
	u32 feat, slots;
	u64 packed; /* 前に詰め直した時の used (aottidy.c)。まだなら 0 */
};
struct chunk {
	u32 magic, size; /* size: この塊の全部 (16 の倍数) */
	u64 check;       /* この後ろの全部の検査値 */
	u32 nblk, code_off, code_size;
	u32 body;        /* struct cblk の並びの頭 (塊の頭から)。見出しとの間が鍵: a64.aot は元のページの中身 (CHUNK_PAGE)、dsc のファイルは中身のハッシュ (CHUNK_HASH) */
	/* 鍵、body から struct cblk とその配列、code_off からコード */
};
#define CHUNK_PAGE ((u32)sizeof(struct chunk) + 4096)
#define CHUNK_HASH ((u32)sizeof(struct chunk) + 8)
_Static_assert(sizeof(struct chunk) == 32, "chunk");
/*
 * ブロックの帳簿 (block metadata)。20 バイトの見出しの後ろに、バイトの並びが 4 つ続く (どれも jit_int.h の struct jblk と同じ詰めた形):
 * map[nmap] (jmap_get)、入口のビット ent[(n + 7) / 8]、rel[nrel] (jrel_get)、link[nlinkb]。次の cblk は 4 の倍数から (cblk_size)。
 * link は、口のあるつなぐ所 (jmp / jcc) 1 つにつき: site (前の site からの差。uv_get。site は小さい順)、行き先 (uv_get の値 v。v & 1 なら、このブロックで
 * 前に出た行き先の (v >> 1) 番目 (初めの LINK_DICT 種類まで覚える)。そうでなければ、ページの頭からの差を命令の数にして符号を下のビットに畳んだものが v >> 1)。
 * つなぐ口 (stub) の位置は書かない: コードの終わりに JSTUB バイトずつ、link の順に並ぶ。
 * BL の call は link に書かない (1 ページに 約 100 個あった): 場所は map から分かり (JMAP_CALL の命令のコードの終わりの 6 バイトが「call rel32、pop」)、
 * 行き先は、コードのその rel32 の所に入れてある (ページの頭からの差を命令の数で、符号付き 32 ビット)。置く時に帳簿に移し、rel32 は共通の口へ向ける。
 * nlink は両方を合わせた数 (メモリの帳簿は、口のある分が前、call が後ろ)
 */
struct cblk {
	u32 host;            /* 塊のコードの中の位置 */
	u16 idx, size;       /* ページの中の命令の番号、コードの大きさ (JBLK_MAX より小さい) */
	u16 n, nmap;
	u16 nrel;            /* rel のバイトの数 */
	u16 nlink, nlinkb;   /* つなぐ所の数と、その並びのバイトの数 */
	u16 nent;
};
#define LINK_DICT 256
_Static_assert(sizeof(struct cblk) == 20, "cblk");
static inline u32 cblk_idx(const struct cblk *cb)
{
	return cb->idx & 0x3ffu;
}
static inline u32 cblk_npromo(const struct cblk *cb)
{
	return cb->idx >> 10;
}
static inline u32 cblk_promo_off(const struct cblk *cb)
{
	return ((u32)sizeof *cb + cb->nmap + (cb->n + 7u) / 8 + cb->nrel + cb->nlinkb + 3) & ~3u;
}
/* 見出しから link + promo の終わりまで (次の cblk の頭まで) */
static inline u32 cblk_size(const struct cblk *cb)
{
	return cblk_promo_off(cb) + cblk_npromo(cb) * (u32)sizeof(struct jpromo);
}
static inline const struct jpromo *cblk_promo(const struct cblk *cb)
{
	return (const struct jpromo *)(const void *)((const u8 *)cb + cblk_promo_off(cb));
}
static inline const u8 *cblk_map(const struct cblk *cb)
{
	return (const u8 *)(cb + 1);
}
static inline const u8 *cblk_ent(const struct cblk *cb)
{
	return cblk_map(cb) + cb->nmap;
}
static inline const u8 *cblk_rel(const struct cblk *cb)
{
	return cblk_ent(cb) + (cb->n + 7u) / 8;
}
static inline const u8 *cblk_link(const struct cblk *cb)
{
	return cblk_rel(cb) + cb->nrel;
}

struct hot {
	volatile u64 va; /* 共有キャッシュの頭 (スライドした後) */
	u8 uuid[16];
	volatile LONG n, made, gen; /* 一覧の数、作った ydkproc の数、数えたプロセスの数 */
	u32 pad[7];
	struct {
		volatile u64 rel, hash;
	} list[HOT_N];
	struct {
		volatile LONG tag, count;
	} cand[HOT_CAND];
};

static inline u64 hash64(const void *p, size_t n)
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
