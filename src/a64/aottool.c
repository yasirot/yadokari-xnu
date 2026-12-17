/*
 * SPDX-License-Identifier: MIT
 *
 * a64aot: arm64 のプログラムや共有キャッシュのライブラリを、走らせる前に変換して AOT のファイル (aot.c) に入れる。
 *   a64aot.exe <AOT のファイル> macho <Mach-O か fat>...
 *   a64aot.exe <AOT のファイル> dsc <共有キャッシュのディレクトリ> <パスの一部>...      例: /libobjc.A Foundation.framework
 *   a64aot.exe --bench <AOT のファイル> ...                                              入れる代わりに、読み込む時間を測る
 *
 * 入口は、コードを頭から見て集める: 直接の分岐の先と、戻らない命令のすぐ後 (関数の頭はどれも当てはまる)。間違って拾っても、使われない
 * 変換が増えるだけ。ファイルの鍵はページの中身なので、ここで作ったものはどの番地に置かれても使われる。
 * ydkproc.exe と同じ時に作った jit.o を使うこと (変換器が違えば、開いた時に空に戻る)。
 */
#include "jit_int.h"
#include <stdio.h>
#include <stdlib.h>
#include <x86intrin.h>

struct range {
	u64 va, size;
	const u8 *p; /* 読み込んだ中身 */
};
static struct range maps[256], code[4096];
static int nmaps, ncode, bench;
static u64 total_pages, total_blocks, bench_tsc, bench_pages;

static u8 *read_file(const char *path, u64 off, u64 size, u64 *got)
{
	FILE *f = fopen(path, "rb");
	if (!f)
		return NULL;
	if (!size) {
		_fseeki64(f, 0, SEEK_END);
		size = (u64)_ftelli64(f) - off;
	}
	_fseeki64(f, (long long)off, SEEK_SET);
	u8 *p = VirtualAlloc(NULL, (size + 0x10000) & ~(u64)0xffff, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
	u64 n = p ? fread(p, 1, size, f) : 0;
	fclose(f);
	if (got)
		*got = n;
	return p;
}
static const u8 *at(u64 va, u64 n)
{
	for (int k = 0; k < nmaps; k++)
		if (va >= maps[k].va && va + n <= maps[k].va + maps[k].size)
			return maps[k].p + (va - maps[k].va);
	return NULL;
}
static int in_code(u64 va)
{
	for (int k = 0; k < ncode; k++)
		if (va - code[k].va < code[k].size)
			return 1;
	return 0;
}

static int cmp_range(const void *a, const void *b)
{
	const struct range *x = a, *y = b;
	return x->va < y->va ? -1 : x->va > y->va;
}
/* code[] の全部を変換する */
static void run(void)
{
	if (!ncode)
		return;
	qsort(code, (size_t)ncode, sizeof *code, cmp_range);
	u64 lo = code[0].va & ~0xfffull, hi = 0;
	for (int k = 0; k < ncode; k++)
		if (code[k].va + code[k].size > hi)
			hi = code[k].va + code[k].size;
	size_t words = (size_t)((hi - lo) / 4 + 1024);
	u8 *bits = VirtualAlloc(NULL, words / 8 + 8, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
	if (!bits)
		return;
#define MARK(v) (bits[((v) - lo) / 32] |= (u8)(1u << (((v) - lo) / 4 & 7)))
	for (int k = 0; k < ncode; k++) {
		int fresh = 1;
		for (u64 o = 0; o + 4 <= code[k].size; o += 4) {
			u64 pc = code[k].va + o;
			u32 i;
			memcpy(&i, code[k].p + o, 4);
			if (fresh && i && i != 0xd503201f) { /* 詰め物の nop と 0 は飛ばす */
				MARK(pc);
				fresh = 0;
			}
			u64 to = 0;
			if ((i & 0x7c000000) == 0x14000000) {
				to = pc + (u64)((i64)((u64)i << 38) >> 36);
				fresh |= !(i >> 31);
			} else if ((i & 0xff000010) == 0x54000000 || (i & 0x7e000000) == 0x34000000) {
				to = pc + (u64)((i64)((u64)(i >> 5) << 45) >> 45 << 2);
			} else if ((i & 0x7e000000) == 0x36000000) {
				to = pc + (u64)((i64)((u64)(i >> 5) << 50) >> 50 << 2);
			} else if (i >> 24 == 0xd4 || (i >> 25 == 0x6b && (i >> 21 & 3) != 1) || !(i >> 27 & 3)) {
				fresh = 1;
			} else if (i == 0xd503237f || i == 0xd503245f) { /* PACIBSP、BTI c */
				MARK(pc);
			}
			if (to && in_code(to))
				MARK(to);
		}
	}
	u64 last = ~0ull, t0 = __rdtsc();
	int batch = 0;
	static _Alignas(64) u8 page[4096];
	for (int k = 0; k < ncode; k++)
		for (u64 pb = code[k].va & ~0xfffull; pb < code[k].va + code[k].size; pb += 4096) {
			if (pb == last)
				continue;
			last = pb;
			const u8 *src = at(pb, 4096);
			if (!src)
				continue;
			memcpy(page, src, 4096);
			AcquireSRWLockExclusive(&jit_lock);
			struct jpage *pg = jit_page(pb, 1);
			pg->aot_tried = 1;
			pg->bytes = jit_meta(4096);
			if (!pg->bytes) {
				fprintf(stderr, "帳簿の置き場が足りない\n");
				exit(1);
			}
			memcpy(pg->bytes, page, 4096);
			u64 t1 = __rdtsc();
			a64_aot_load(pg, page);
			bench_tsc += __rdtsc() - t1;
			bench_pages++;
			for (u32 w = 0; !bench && w < 1024; w++) {
				u64 pc = pb + 4 * w;
				if ((bits[(pc - lo) / 32] >> ((pc - lo) / 4 & 7) & 1) && !jit_has(pc))
					jit_translate(pc, (const u32 *)(const void *)page);
			}
			total_pages++;
			ReleaseSRWLockExclusive(&jit_lock);
			if (++batch >= 1500) {
				total_blocks += a64_jstat.blocks;
				a64_jstat.blocks = 0;
				if (!bench)
					a64_aot_save(~0ull);
				a64_jit_reset();
				batch = 0;
			}
		}
	if (!bench)
		a64_aot_save(~0ull);
	total_blocks += a64_jstat.blocks;
	a64_jstat.blocks = 0;
	a64_jit_reset();
	(void)t0;
	VirtualFree(bits, 0, MEM_RELEASE);
}

/* Mach-O の見出し h (番地 base から) の、命令の入ったセクションを code[] に足す。seg: ファイルの中身 (NULL なら at() で引く) */
static int add_macho(const u8 *h, const u8 *file, u64 fsize)
{
	u32 magic, ncmds, n = 0;
	memcpy(&magic, h, 4);
	if (magic != 0xfeedfacf)
		return -1;
	memcpy(&ncmds, h + 16, 4);
	const u8 *lc = h + 32;
	for (u32 k = 0; k < ncmds; k++) {
		u32 cmd, sz, ns;
		memcpy(&cmd, lc, 4);
		memcpy(&sz, lc + 4, 4);
		if (cmd == 0x19) {
			u64 va, vs, fo, fs;
			memcpy(&va, lc + 24, 8);
			memcpy(&vs, lc + 32, 8);
			memcpy(&fo, lc + 40, 8);
			memcpy(&fs, lc + 48, 8);
			memcpy(&ns, lc + 64, 4);
			if (file && fs && nmaps < 256 && fo + fs <= fsize) {
				/* 読み込んだファイルのセグメント。終わりのページの残りは 0 */
				u64 full = (fs + 0xfff) & ~0xfffull;
				u8 *p = VirtualAlloc(NULL, full, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
				if (!p)
					return -1;
				memcpy(p, file + fo, fs);
				maps[nmaps++] = (struct range){va, full, p};
			}
			for (u32 s = 0; s < ns; s++) {
				const u8 *sec = lc + 72 + 80 * s;
				u64 a, z;
				u32 fl;
				memcpy(&a, sec + 32, 8);
				memcpy(&z, sec + 40, 8);
				memcpy(&fl, sec + 64, 4);
				if ((fl & 0x80000400) && z && ncode < 4096) {
					const u8 *p = at(a, z);
					if (p)
						code[ncode++] = (struct range){a, z, p}, n++;
				}
			}
		}
		lc += sz;
	}
	return (int)n;
}
static u32 be32(const u8 *p)
{
	return (u32)p[0] << 24 | (u32)p[1] << 16 | (u32)p[2] << 8 | p[3];
}
static void do_macho(const char *path)
{
	u64 n = 0, off = 0;
	u8 *f = read_file(path, 0, 0, &n);
	if (!f || n < 32) {
		fprintf(stderr, "読めない: %s\n", path);
		return;
	}
	if (be32(f) == 0xcafebabe) {
		off = 0;
		for (u32 k = 0; k < be32(f + 4) && k < 16; k++)
			if (be32(f + 8 + 20 * k) == 0x0100000c)
				off = be32(f + 8 + 20 * k + 8);
	}
	u32 cpu;
	memcpy(&cpu, f + off + 4, 4);
	nmaps = ncode = 0;
	if (cpu != 0x0100000c || add_macho(f + off, f + off, n - off) <= 0) {
		fprintf(stderr, "arm64 のコードが無い: %s\n", path);
		return;
	}
	u64 p0 = total_pages;
	run();
	printf("%s: ページ %llu\n", path, (unsigned long long)(total_pages - p0));
	for (int k = 0; k < nmaps; k++)
		VirtualFree((void *)(uintptr_t)maps[k].p, 0, MEM_RELEASE);
	VirtualFree(f, 0, MEM_RELEASE);
}
static void do_dsc(const char *dir, char **pat, int npat)
{
	WIN32_FIND_DATAA fd;
	char path[1024];
	snprintf(path, sizeof path, "%s\\dyld_shared_cache_arm64e*", dir);
	HANDLE h = FindFirstFileA(path, &fd);
	if (h == INVALID_HANDLE_VALUE) {
		fprintf(stderr, "共有キャッシュが無い: %s\n", path);
		return;
	}
	const u8 *mainf = NULL;
	do { /* ファイルは全部ビューで読む */
		size_t l = strlen(fd.cFileName);
		if ((l > 4 && !strcmp(fd.cFileName + l - 4, ".map")) || (l > 6 && !strcmp(fd.cFileName + l - 6, ".atlas")))
			continue;
		snprintf(path, sizeof path, "%s\\%s", dir, fd.cFileName);
		HANDLE f = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING, 0, NULL);
		HANDLE m = f != INVALID_HANDLE_VALUE ? CreateFileMappingA(f, NULL, PAGE_READONLY, 0, 0, NULL) : NULL;
		const u8 *p = m ? MapViewOfFile(m, FILE_MAP_READ, 0, 0, 0) : NULL;
		if (!p || memcmp(p, "dyld_v1", 7))
			continue;
		if (!strcmp(fd.cFileName, "dyld_shared_cache_arm64e"))
			mainf = p;
		u32 mo, mc;
		memcpy(&mo, p + 16, 4);
		memcpy(&mc, p + 20, 4);
		for (u32 k = 0; k < mc && nmaps < 256; k++) {
			u64 v[3];
			memcpy(v, p + mo + 32 * k, 24);
			maps[nmaps++] = (struct range){v[0], v[1], p + v[2]};
		}
	} while (FindNextFileA(h, &fd));
	FindClose(h);
	if (!mainf)
		return;
	u32 io, ic;
	memcpy(&io, mainf + 0x1c0, 4);
	memcpy(&ic, mainf + 0x1c4, 4);
	for (u32 k = 0; k < ic; k++) {
		u64 a;
		u32 po;
		memcpy(&a, mainf + io + 32 * k, 8);
		memcpy(&po, mainf + io + 32 * k + 24, 4);
		const char *nm = (const char *)mainf + po;
		int hit = 0;
		for (int q = 0; q < npat; q++)
			hit |= strstr(nm, pat[q]) != NULL;
		const u8 *mh = hit ? at(a, 4096) : NULL;
		if (!mh)
			continue;
		ncode = 0;
		if (add_macho(mh, NULL, 0) <= 0)
			continue;
		u64 p0 = total_pages;
		run();
		printf("%s: ページ %llu\n", nm, (unsigned long long)(total_pages - p0));
		fflush(stdout);
	}
}

int main(int argc, char **argv)
{
	if (argc > 1 && !strcmp(argv[1], "--bench")) {
		bench = 1;
		argc--;
		argv++;
	}
	if (argc < 4) {
		fprintf(stderr, "使い方: a64aot [--bench] <AOT のファイル> macho <ファイル>... | dsc <ディレクトリ> <パスの一部>...\n");
		return 2;
	}
	if (!a64_jit_init(0, (size_t)1 << 30) || !a64_aot_open(argv[1], 0)) {
		fprintf(stderr, "始められない (%lu)\n", GetLastError());
		return 1;
	}
	if (!strcmp(argv[2], "macho"))
		for (int k = 3; k < argc; k++)
			do_macho(argv[k]);
	else if (!strcmp(argv[2], "dsc"))
		do_dsc(argv[3], argv + 4, argc - 4);
	printf("合計: ページ %llu、ブロック %llu、変換 %.0f ms、書いたページ %llu\n", (unsigned long long)total_pages, (unsigned long long)total_blocks, (double)a64_jstat.trans_tsc / 3.9e6,
	       (unsigned long long)a64_jstat.aot_saved);
	if (bench && bench_pages)
		printf("読み込み: 1 ページ %.2f µs (あった %llu、無かった %llu)\n", (double)bench_tsc / 3900 / (double)bench_pages, (unsigned long long)a64_jstat.aot_pages, (unsigned long long)a64_jstat.aot_miss);
	return 0;
}
