/*
 * SPDX-License-Identifier: MIT
 *
 * zbmdec: APFS の透過圧縮 (decmpfs の型 14、LZBITMAP) のリソースフォークを展開する。
 *   zbmdec <フォーク (apfsr.py fork)> <出力> <元の大きさ>
 * フォークの頭は塊の位置の表 (u32 が 塊の数 + 1 個)、塊は 64 KB ずつ。LZBITMAP の形は libzbitmap (Corellium、MIT) を読んで参考にした (コードは写していない)。
 * 塊 = "ZBM\x09" の後に 32 KB までの節の並び。節の頭は u24 が 2 つ (節の長さ、展開した長さ)。長さの差が 6 なら生のまま。ほかは u24 が 3 つ
 * (距離の列、ビットの列、命令の列の位置)、その後が文字の列。終わりの 17 バイトは 10 ビットずつ 12 個の、よく使う (ビット 8、距離のバイト数 2)。
 * 命令は 4 ビット: 0〜2 はビットの列から 1 バイト取り距離を 0〜2 バイト読む、3〜14 は表。次が 15 なら 4 + 続く数だけくり返す。
 * 1 つの命令で 8 バイト書く (ビットが 1 なら文字の列から、0 なら「距離」だけ前から)
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>
typedef uint8_t u8; typedef uint32_t u32; typedef uint64_t u64;
#define BLK 65536u
static u32 u24(const u8 *p) { return p[0] | (u32)p[1] << 8 | (u32)p[2] << 16; }

static int section(const u8 *s, u32 len, u8 *out, u8 *o, u32 dlen)
{
	if (len < 15 + 17) return -10;
	const u8 *e = s + len, *lit = s + 15, *dist = s + u24(s + 6), *bits = s + u24(s + 9), *ops = s + u24(s + 12); u32 nib = 0, period = 8;
	if (dist > e || bits > e || ops > e) return -11;
	u8 bm[16] = {0}, nb[16] = {0, 1, 2};
	for (int i = 0; i < 12; i++) { u32 at = 10u * (u32)i; const u8 *t = e - 17 + at / 8; u32 v = (t[0] | (u32)(t + 1 < e ? t[1] : 0) << 8) >> (at % 8); bm[i + 3] = (u8)v; nb[i + 3] = (v >> 8) & 3; if (nb[i + 3] == 3) return -12; }
	u32 nops = (u32)(e - ops) * 2, w = 0;
#define NEXT(x) do { if (nib >= nops) return -13; x = ops[nib >> 1] >> (nib & 1 ? 4 : 0) & 15; nib++; } while (0)
	while (w < dlen) {
		u32 op, rep = 1, x; NEXT(op); if (op == 15) return -14;
		if (dlen - w > 8) { NEXT(x); if (x != 15) nib--; else { rep = 4; do { NEXT(x); rep += x; } while (x == 15); } }
		while (rep--) {
			u32 b = bm[op]; if (op < 3) { if (bits >= e) return -15; b = *bits++; }
			if (nb[op]) { if (dist + nb[op] > e) return -16; period = nb[op] == 1 ? dist[0] : dist[0] | (u32)dist[1] << 8; dist += nb[op]; }
			if (!period) return -17;
			for (u32 i = 0; i < 8 && w < dlen; i++, w++) { if (b >> i & 1) { if (lit >= e) return -18; o[w] = *lit++; } else { if ((size_t)(o + w - out) < period) return -19; o[w] = o[(ptrdiff_t)w - (ptrdiff_t)period]; } }
		}
	}
	return 0;
}
static int block(const u8 *s, u32 n, u8 *out, u32 want)
{
	if (n == want + 1 && memcmp(s, "ZBM\x09", 4)) { memcpy(out, s + 1, want); return 0; } /* 縮まなかった塊 (印 1 バイトと生の中身) */
	if (n < 4 || memcmp(s, "ZBM\x09", 4)) return -1;
	u32 at = 4, w = 0;
	for (;;) {
		if (n - at < 6) return -2;
		u32 len = u24(s + at), d = u24(s + at + 3); if (len < 6 || len > n - at || d > 0x8000 || d > want - w) return -3;
		if (!d) break;
		if (len == d + 6) memcpy(out + w, s + at + 6, d); else { int r = section(s + at, len, out, out + w, d); if (r) return r; }
		w += d; at += len;
	}
	return w == want ? 0 : -4;
}
static const u8 *f; static u8 *g; static u64 fsz, size; static u32 nb; static const u32 *tab; static volatile LONG nxt, bad;
static DWORD WINAPI work(void *a)
{
	(void)a;
	for (;;) {
		u32 i = (u32)InterlockedIncrement(&nxt) - 1; if (i >= nb) return 0;
		u64 at = (u64)i * BLK; u32 want = size - at < BLK ? (u32)(size - at) : BLK; int r = tab[i + 1] < tab[i] || tab[i + 1] > fsz ? -100 : block(f + tab[i], tab[i + 1] - tab[i], g + at, want);
		if (r && InterlockedIncrement(&bad) <= 5) printf("塊 %u (位置 %#x、長さ %u) が展開できない: %d\n", i, tab[i], tab[i + 1] - tab[i], r);
	}
}
int main(int argc, char **argv)
{
	setvbuf(stdout, NULL, _IONBF, 0); if (argc != 4) { puts("zbmdec <フォーク> <出力> <元の大きさ>"); return 2; }
	size = strtoull(argv[3], NULL, 0); HANDLE h = CreateFileA(argv[1], GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL), m, o; LARGE_INTEGER z;
	if (!size || h == INVALID_HANDLE_VALUE || !GetFileSizeEx(h, &z)) { puts("入力が読めない"); return 2; }
	fsz = (u64)z.QuadPart; m = CreateFileMappingA(h, NULL, PAGE_READONLY, 0, 0, NULL); f = m ? MapViewOfFile(m, FILE_MAP_READ, 0, 0, 0) : NULL; tab = (const u32 *)f; nb = (u32)((size + BLK - 1) / BLK);
	if (!f || fsz < 4ull * (nb + 1) || tab[0] != 4 * (nb + 1)) { printf("位置の表が合わない (塊 %u、頭 %#x)\n", nb, f ? tab[0] : 0); return 2; }
	o = CreateFileA(argv[2], GENERIC_READ | GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL); m = CreateFileMappingA(o, NULL, PAGE_READWRITE, (DWORD)(size >> 32), (DWORD)size, NULL); g = m ? MapViewOfFile(m, FILE_MAP_WRITE, 0, 0, 0) : NULL; if (!g) { printf("出力を作れない (%lu)\n", GetLastError()); return 2; }
	HANDLE t[12]; for (int i = 0; i < 12; i++) t[i] = CreateThread(NULL, 0, work, NULL, 0, NULL); WaitForMultipleObjects(12, t, TRUE, INFINITE); UnmapViewOfFile(g); CloseHandle(m); CloseHandle(o);
	if (bad) printf("失敗: 塊 %ld / %u\n", bad, nb); return bad != 0;
}
