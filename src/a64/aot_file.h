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
typedef int64_t i64;

#define AOT_MAGIC 0x34544f4134364159ull /* "YA64AOT4" */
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
