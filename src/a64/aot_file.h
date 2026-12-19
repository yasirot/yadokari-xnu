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

#define AOT_MAGIC 0x45544f4134364159ull /* "YA64AOTE" (2026-12-19: ブロックの帳簿を詰めた: 入口はビットの並び、rel と link は差の並び。A: BL の call に口が無い。B: map は 4 ビットずつの並び。C: その表を替えた。D: BL の call を link に書かない。E: map の表を替えた) */
/*
 * 共有キャッシュの分のファイル (dsc\<UUID>.aot。2026-12-19): 先に変換する道具 (aottool.c の build-dsc) だけが書き、ydkproc は読むだけ。
 * 鍵は共有キャッシュの UUID とページの番号 (キャッシュの頭から数えた 4 KB のページ) で、元のページの写しは持たない。代わりに塊に中身のハッシュ (8 バイト) を
 * 入れ、使う前に今の中身と比べる (ydkproc が直した命令のあるページなどは合わないので、a64.aot の側か、実行中の変換になる)。
 * ハッシュだけで見分けてよい訳: 書くのは道具だけで、ゲストは中身を足せない。ゲストが同じハッシュのページを作っても、使うのはそのプロセスだけ。
 * 並び: dhead、4096 から u32 index[npages] (塊の位置 / 64。0 は無い)、dsc_data() から塊
 */
#define DSC_MAGIC 0x3943534434364159ull /* "YA64DSC9" (塊の形は a64.aot の YA64AOTE と同じ。コードは、基点がキャッシュの頭のつもりで作ってあり (jit.h の a64_jit_bbase)、BL の前で戻り番地の積みすぎを見ない (jit.c の ras_check)) */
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
/* 見出しから link の終わりまで (次の cblk の頭まで) */
static inline u32 cblk_size(const struct cblk *cb)
{
	return ((u32)sizeof *cb + cb->nmap + (cb->n + 7u) / 8 + cb->nrel + cb->nlinkb + 3) & ~3u;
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
