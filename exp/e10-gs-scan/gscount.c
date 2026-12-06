/*
 * SPDX-License-Identifier: MIT
 * E10: 共有キャッシュの命令のセクション (index.py の一覧) を x86dec で線形スイープし、%gs の接頭辞 (0x65) を持つ命令を
 * 数える。ファイルごとの数、長さごとの数、5 バイトより短いもの、命令の形 (接頭辞の後の opcode と ModRM) ごとの数。
 *   gscount.exe index.txt [sites.txt]
 * sites.txt に 1 行 1 個: ファイルの番号 位置 番地 長さ バイト列
 * 作り方 (MSYS2): x86_64-w64-mingw32-gcc -O2 -o build/gscount.exe exp/e10-gs-scan/gscount.c src/core/x86dec.c
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include "../../src/core/x86dec.h"

static const uint8_t *cur;
static uint64_t curva, curoff;
static int curfile;
static long perfile[64], bylen[16], shortn;
static long forms[65536];
static FILE *out;

static int is_prefix(uint8_t b)
{
	return b == 0x66 || b == 0x67 || b == 0xf0 || b == 0xf2 || b == 0xf3 || b == 0x2e || b == 0x36 || b == 0x3e ||
	       b == 0x26 || b == 0x64 || b == 0x65;
}

static void cb(uint64_t addr, int len, int flags, void *ctx)
{
	(void)flags;
	(void)ctx;
	if (len <= 0)
		return;
	const uint8_t *p = cur + (addr - curva);
	int gs = 0, i = 0;
	while (i < len && is_prefix(p[i])) {
		if (p[i] == 0x65)
			gs = 1;
		i++;
	}
	if (!gs)
		return;
	if (i < len && (p[i] & 0xf0) == 0x40)
		i++; /* REX */
	perfile[curfile]++;
	bylen[len < 15 ? len : 15]++;
	if (len < 5)
		shortn++;
	uint8_t op = i < len ? p[i] : 0, modrm = i + 1 < len ? p[i + 1] : 0;
	forms[(op << 8) | modrm]++;
	if (out) {
		fprintf(out, "%d %llx %llx %d ", curfile, (unsigned long long)(curoff + (addr - curva)),
			(unsigned long long)addr, len);
		for (int k = 0; k < len; k++)
			fprintf(out, "%02x", p[k]);
		fputc('\n', out);
	}
}

int main(int argc, char **argv)
{
	FILE *ix = fopen(argv[1], "r");
	if (!ix)
		return 1;
	out = argc > 2 ? fopen(argv[2], "w") : NULL;
	static char line[65536];
	char *names[64];
	int nf = 0;
	if (!fgets(line, sizeof line, ix))
		return 1;
	for (char *t = strtok(line, " \r\n"); t && nf < 64; t = strtok(NULL, " \r\n"))
		names[nf++] = strdup(t);
	FILE *fp[64];
	for (int i = 0; i < nf; i++)
		fp[i] = fopen(names[i], "rb");
	uint8_t *buf = NULL;
	size_t cap = 0;
	int fi;
	unsigned long long off, size, va, img;
	long nsect = 0;
	while (fscanf(ix, "%d %llu %llu %llu %llu", &fi, &off, &size, &va, &img) == 5) {
		if (size > cap) {
			free(buf);
			cap = size;
			buf = malloc(cap);
		}
		_fseeki64(fp[fi], (long long)off, SEEK_SET);
		if (fread(buf, 1, size, fp[fi]) != size)
			continue;
		cur = buf;
		curva = va;
		curoff = off;
		curfile = fi;
		x86_sweep(buf, size, va, cb, NULL);
		nsect++;
	}
	long total = 0;
	for (int i = 0; i < nf; i++) {
		printf("file %d %s: %ld\n", i, names[i], perfile[i]);
		total += perfile[i];
	}
	printf("sections %ld, gs insns %ld, shorter than 5 bytes %ld\nby length:", nsect, total, shortn);
	for (int i = 1; i < 16; i++)
		if (bylen[i])
			printf(" %d:%ld", i, bylen[i]);
	printf("\ntop forms (opcode modrm):\n");
	for (int k = 0; k < 20; k++) {
		int best = -1;
		for (int i = 0; i < 65536; i++)
			if (forms[i] && (best < 0 || forms[i] > forms[best]))
				best = i;
		if (best < 0)
			break;
		printf("  %02x %02x: %ld\n", best >> 8, best & 0xff, forms[best]);
		forms[best] = 0;
	}
	return 0;
}
