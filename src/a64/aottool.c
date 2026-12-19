/*
 * SPDX-License-Identifier: MIT
 *
 * a64aot: arm64 のプログラムや共有キャッシュのライブラリを、走らせる前に変換して AOT のファイル (aot.c) に入れる。
 *   a64aot.exe <AOT のファイル> macho <Mach-O か fat>...
 *   a64aot.exe <AOT のファイル> dsc <共有キャッシュのディレクトリ> <パスの一部>...      例: /libobjc.A Foundation.framework
 *   a64aot.exe --bench <AOT のファイル> ...                                              入れる代わりに、読み込む時間を測る
 *   a64aot.exe <置き場のディレクトリ> build-dsc <共有キャッシュのディレクトリ> <パスの一部>...
 *        共有キャッシュの分のファイル <置き場>\<UUID>.aot を新しく作る (aot_file.h の dhead。ydkproc は YDK_A64_DSC=<置き場> で使う)。
 *        「/」なら全部のライブラリ (macOS 26 の共有キャッシュで 7 GB ほど。置き場のディスクと空きを確かめてから)。
 *        書いている間は <UUID>.aot.tmp で、書き終えてから名前を替える (途中で止まっても、前のファイルは残る)
 *   a64aot.exe --root <根> build-dsc <共有キャッシュのディレクトリ> <パスの一部>...
 *        置き場を、根の下のこの変換器の分のフォルダ <根>\v<stamp>-<feat>\dsc にする (無ければ作る。ydkproc は YDK_A64_AOTROOT=<根> で使う。
 *        ydkd-xnu は --a64 の時に exe の 1 つ上の aot を根にする)。ydkproc.exe と同じ時に作った a64aot.exe で
 *
 * 入口は、コードを頭から見て集める: 直接の分岐の先と、戻らない命令のすぐ後 (関数の頭はどれも当てはまる)。間違って拾っても、使われない
 * 変換が増えるだけ。AOT のファイルの鍵はページの中身なので、ここで作ったものはどの番地に置かれても使われる。共有キャッシュの分のファイルの
 * 鍵は、キャッシュの UUID とページの番号 (元のページの写しを持たないので、1 ページ 4 KB 小さい)。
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
static const char *dsc_out; /* build-dsc: 置き場のディレクトリ */
static char dsc_path[1024], dsc_tmp[1040], dsc_vdir[MAX_PATH];
static int save(void)
{
	return dsc_out ? a64_dsc_save() : a64_aot_save(~0ull);
}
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
/*
 * --stat: 命令の種類ごとに、変換したコードのバイト数を数える (変換器を小さくする所を探す)。ブロックの残り (めったに通らない所、
 * つなぎの口) は「(ブロックの残り)」に。種類は符号の形で大まかに分ける
 */
static int stat;
#define NCLS 64
static struct {
	const char *name;
	u64 n, bytes;
} cls[NCLS];
static u64 st_blocks, st_rest;
static const char *classify(u32 i)
{
	if ((i & 0x7f800000) == 0x11000000 || (i & 0x7f800000) == 0x51000000) return "add/sub 即値";
	if ((i & 0x7f800000) == 0x31000000 || (i & 0x7f800000) == 0x71000000) return "adds/subs 即値 (cmp/cmn)";
	if ((i & 0x9f000000) == 0x90000000) return "adrp";
	if ((i & 0x9f000000) == 0x10000000) return "adr";
	if ((i & 0x7f800000) == 0x12800000 || (i & 0x7f800000) == 0x52800000 || (i & 0x7f800000) == 0x72800000) return "movn/movz/movk";
	if ((i & 0x1f800000) == 0x12000000) return "論理 即値";
	if ((i & 0x1f800000) == 0x13000000) return "ビットの取り出し (ubfm/sbfm/bfm)";
	if ((i & 0x7f800000) == 0x13800000) return "extr";
	if ((i & 0x1f000000) == 0x0a000000) return (i >> 29 & 3) == 3 ? "ands 形 (tst)" : "論理 レジスタ (mov/orr/and)";
	if ((i & 0x1f200000) == 0x0b000000) return (i >> 29 & 1) ? "adds/subs レジスタ (cmp)" : "add/sub レジスタ";
	if ((i & 0x1f200000) == 0x0b200000) return "add/sub 拡張";
	if ((i & 0x1fe00000) == 0x1a000000) return "adc/sbc";
	if ((i & 0x1fe00800) == 0x1a400000 || (i & 0x1fe00800) == 0x1a400800) return "ccmp/ccmn";
	if ((i & 0x1fe00000) == 0x1a800000) return "csel 形";
	if ((i & 0x1f000000) == 0x1b000000) return "madd/msub/mul";
	if ((i & 0x5fe00000) == 0x1ac00000) return "div/シフト/rbit/clz";
	if ((i & 0x5fe00000) == 0x5ac00000) return "rbit/rev/clz";
	if ((i & 0xfc000000) == 0x94000000) return "bl";
	if ((i & 0xfc000000) == 0x14000000) return "b";
	if ((i & 0xff000010) == 0x54000000) return "b.cond";
	if ((i & 0x7e000000) == 0x34000000) return "cbz/cbnz";
	if ((i & 0x7e000000) == 0x36000000) return "tbz/tbnz";
	if ((i & 0xfffffc1f) == 0xd65f0000 || i == 0xd65f0bff || i == 0xd65f0fff) return "ret (retaa/retab)";
	if ((i & 0xfe000000) == 0xd6000000) return (i >> 21 & 3) == 1 ? "blr (blraa など)" : "br (braa など)";
	if ((i & 0xffffffff) == 0xd503201f) return "nop";
	if ((i & 0xfffff01f) == 0xd503201f) return "hint (pac*/bti/aut*)";
	if ((i & 0xffc00000) == 0xd5000000) return "システム (mrs/msr/dmb)";
	if ((i & 0xfffffc00) == 0xdac11800 || (i & 0xfffff800) == 0xdac10000 || (i & 0xffffc000) == 0xdac10000) return "pac/aut (レジスタ)";
	if ((i & 0x3b000000) == 0x39000000) return (i >> 26 & 1) ? "ldr/str 浮動 (符号なし)" : "ldr/str (符号なしのずれ)";
	if ((i & 0x3b200c00) == 0x38000400 || (i & 0x3b200c00) == 0x38000c00) return "ldr/str 前後の足し";
	if ((i & 0x3b200c00) == 0x38200800) return "ldr/str レジスタのずれ";
	if ((i & 0x3b200c00) == 0x38000000) return "ldur/stur";
	if ((i & 0x3a000000) == 0x28000000) return (i >> 26 & 1) ? "ldp/stp 浮動" : "ldp/stp";
	if ((i & 0x3b000000) == 0x18000000) return "ldr リテラル";
	if ((i & 0x3f000000) == 0x08000000) return "排他 / 獲得解放 (ldxr/ldar)";
	if ((i & 0x3b200c00) == 0x38200000) return "原子 (ldadd/swp)";
	if ((i & 0x3fa07c00) == 0x08a07c00) return "cas";
	if ((i & 0x3b600000) == 0x38200000) return "原子 (ldadd/swp)";
	if ((i & 0x0e000000) == 0x0e000000 || (i & 0x1f000000) == 0x1e000000) return "浮動 / SIMD";
	if ((i & 0x0e000000) == 0x0c000000) return "SIMD のロード / ストア";
	return "(ほか)";
}
static void st_block(const struct jblk *b, const u8 *page)
{
	st_blocks++;
	u64 sum = 0;
	struct jmit mp = {b->map, 0};
	for (u32 k = 0; k < b->n; k++) {
		u32 i, form, len = jmap_get(&mp, &form);
		if (form == JMAP_SKIP)
			continue; /* 変換していない命令 (詰め物や、どこからも来ない所) */
		memcpy(&i, page + ((b->pc & 0xfff) + 4 * k), 4);
		const char *nm = classify(i);
		int c = 0;
		while (c < NCLS - 1 && cls[c].name && strcmp(cls[c].name, nm))
			c++;
		cls[c].name = nm;
		cls[c].n++;
		cls[c].bytes += len;
		sum += len;
		/* map の JMAP_CALL の約束: コードの終わりの 1 バイトが、戻る所の pop (blk_kill がここを書き換える)。スキップの長さは 0 なので sum が位置 */
		const u32 want = (i & 0xfc000000) == 0x94000000 ? JMAP_CALL : (i & 0xfe000000) == 0xd6000000 && (i >> 21 & 3) == 1 ? JMAP_CALLR : 0;
		if (JMAP_ISCALL(form) ? form != want || sum < 6 || b->host[sum - 1] != JLAND || (form == JMAP_CALL && b->host[sum - 6] != 0xe8) : want && len >= 20) {
			fprintf(stderr, "NG: BL / BLR の戻る所が map と合わない (pc %#llx、命令 %08x、形 %u)\n", (unsigned long long)(b->pc + 4ull * k), i, form);
			exit(1);
		}
	}
	st_rest += b->size - sum;
}
static int st_cmp(const void *a, const void *b)
{
	const u64 x = ((const typeof(cls[0]) *)a)->bytes, y = ((const typeof(cls[0]) *)b)->bytes;
	return x < y ? 1 : x > y ? -1 : 0;
}
static void st_print(void)
{
	u64 tb = st_rest, tn = 0;
	for (int c = 0; c < NCLS && cls[c].name; c++)
		tb += cls[c].bytes, tn += cls[c].n;
	qsort(cls, NCLS, sizeof cls[0], st_cmp);
	printf("変換したコード %llu バイト、命令 %llu (1 命令 %.1f バイト)、ブロック %llu (1 ブロックの残り %.1f バイト)\n", (unsigned long long)tb,
	       (unsigned long long)tn, (double)tb / (double)tn, (unsigned long long)st_blocks, (double)st_rest / (double)st_blocks);
	printf("  %-36s %6s %7s %6s\n", "種類", "命令%", "バイト%", "1 命令");
	printf("  %-36s %6s %6.1f%%\n", "(ブロックの残り: 冷えた所、つなぎの口)", "", 100.0 * (double)st_rest / (double)tb);
	for (int c = 0; c < NCLS && cls[c].name; c++)
		printf("  %-36s %5.1f%% %6.1f%% %6.1f\n", cls[c].name, 100.0 * (double)cls[c].n / (double)tn, 100.0 * (double)cls[c].bytes / (double)tb,
		       (double)cls[c].bytes / (double)cls[c].n);
}

/* 入口の印 (run の間だけ)。--overlap でなければ、変換器はページの入口から終わりまでを 1 つのブロックにまとめる (a64_jit_cut、jit_int.h の JIT_MAXP) */
static u8 *bits, *calls; /* calls: そのうち、BL の先 (呼ばれる入口。jit.h の a64_jit_cut のビット 1)。共有キャッシュの分のファイルを作る時だけ付ける */
static u64 lo, hi;
static int overlap;
static int cut_at(uint64_t pc)
{
	if (pc < lo || pc >= hi)
		return 0;
	return (bits[(pc - lo) / 32] >> ((pc - lo) / 4 & 7) & 1) | (calls[(pc - lo) / 32] >> ((pc - lo) / 4 & 7) & 1) << 1;
}
static void mark(uint64_t pc, int call)
{
	bits[(pc - lo) / 32] |= (u8)(1u << ((pc - lo) / 4 & 7));
	if (call && dsc_out)
		calls[(pc - lo) / 32] |= (u8)(1u << ((pc - lo) / 4 & 7));
}
/* code[] の全部を変換する */
static void run(void)
{
	if (!ncode)
		return;
	qsort(code, (size_t)ncode, sizeof *code, cmp_range);
	lo = code[0].va & ~0xfffull, hi = 0;
	for (int k = 0; k < ncode; k++)
		if (code[k].va + code[k].size > hi)
			hi = code[k].va + code[k].size;
	size_t words = (size_t)((hi - lo) / 4 + 1024);
	bits = VirtualAlloc(NULL, 2 * (words / 8 + 8), MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
	if (!bits)
		return;
	calls = bits + words / 8 + 8;
	a64_jit_cut = overlap ? NULL : cut_at;
	for (int k = 0; k < ncode; k++)
		a64_jit_scan(code[k].p, code[k].va, code[k].size, mark, in_code);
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
				if ((bits[(pc - lo) / 32] >> ((pc - lo) / 4 & 7) & 1) && !jit_has(pc)) {
					const struct jblk *b = jit_translate(pc, (const u32 *)(const void *)page);
					if (b && stat)
						st_block(b, page);
				}
			}
			total_pages++;
			ReleaseSRWLockExclusive(&jit_lock);
			if (++batch >= 1500) {
				total_blocks += a64_jstat.blocks;
				a64_jstat.blocks = 0;
				if (!bench)
					save();
				a64_jit_reset();
				batch = 0;
			}
		}
	if (!bench)
		save();
	total_blocks += a64_jstat.blocks;
	a64_jstat.blocks = 0;
	a64_jit_reset();
	(void)t0;
	a64_jit_cut = NULL;
	VirtualFree(bits, 0, MEM_RELEASE);
	bits = NULL;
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
	u64 top = 0;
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
			top = v[0] + v[1] > top ? v[0] + v[1] : top;
		}
	} while (FindNextFileA(h, &fd));
	FindClose(h);
	if (!mainf)
		return;
	if (dsc_out) { /* 頭の番地は、本体のファイルの最初の割り当て (dyld の聞く共有キャッシュの頭が、ここに当たる) */
		u32 mo;
		u64 base;
		memcpy(&mo, mainf + 16, 4);
		memcpy(&base, mainf + mo, 8);
		int n = snprintf(dsc_path, sizeof dsc_path, "%s\\", dsc_out);
		for (int k = 0; k < 16; k++)
			n += snprintf(dsc_path + n, sizeof dsc_path - (size_t)n, "%02x", mainf[0x58 + k]);
		snprintf(dsc_path + n, sizeof dsc_path - (size_t)n, ".aot");
		snprintf(dsc_tmp, sizeof dsc_tmp, "%s.tmp", dsc_path);
		if (top <= base || (top - base) >> 12 > 0xffffffffull || !a64_dsc_create(dsc_tmp, mainf + 0x58, base, (u32)((top - base + 0xfff) >> 12))) {
			fprintf(stderr, "作れない: %s (%lu)\n", dsc_tmp, GetLastError());
			exit(1);
		}
	}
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
	const char *root = NULL;
	for (;;) {
		if (argc > 2 && !strcmp(argv[1], "--root")) {
			root = argv[2]; /* 置き場の根: 下の build-dsc の置き場の代わりに、その下のこの変換器の分のフォルダ */
			argc--;
			argv++;
		} else if (argc > 1 && !strcmp(argv[1], "--bench"))
			bench = 1;
		else if (argc > 1 && !strcmp(argv[1], "--overlap"))
			overlap = 1; /* 前の形: ブロックを入口で切らない (比べる時) */
		else if (argc > 1 && !strcmp(argv[1], "--stat"))
			stat = 1; /* 命令の種類ごとのバイト数を出す */
		else
			break;
		argc--;
		argv++;
	}
	if (root) { /* 根の値の欄を、置き場の欄にする (下で、この変換器の分のフォルダに替える) */
		argc++;
		argv--;
	}
	const int where = root && argc == 3 && !strcmp(argv[2], "where"); /* この変換器の分のフォルダの名前を出すだけ */
	if (!where && (argc < 4 || (root && strcmp(argv[2], "build-dsc")))) {
		fprintf(stderr, "使い方: a64aot [--bench] <AOT のファイル> macho <ファイル>... | dsc <ディレクトリ> <パスの一部>...\n"
				"        a64aot <置き場のディレクトリ> build-dsc <共有キャッシュのディレクトリ> <パスの一部>...\n"
				"        a64aot --root <根> build-dsc <共有キャッシュのディレクトリ> <パスの一部>... | where\n");
		return 2;
	}
	if (!strcmp(argv[2], "build-dsc") || where)
		dsc_out = argv[1];
	if (!a64_jit_init(0, (size_t)1 << 30) || (!dsc_out && !a64_aot_open(argv[1], 0))) {
		fprintf(stderr, "始められない (%lu)\n", GetLastError());
		return 1;
	}
	if (root) {
		if (!a64_dsc_vdir(root, dsc_vdir, sizeof dsc_vdir)) {
			fprintf(stderr, "根の名前が長すぎる: %s\n", root);
			return 1;
		}
		if (where) {
			printf("%s\n", dsc_vdir);
			return 0;
		}
		/* <根>、<根>\v…、<根>\v…\dsc の順に作る (もうあれば、それでよい) */
		char d[MAX_PATH];
		snprintf(d, sizeof d, "%s", dsc_vdir);
		char *v = strrchr(d, '\\');
		*v = 0;
		char *u = strrchr(d, '\\');
		*u = 0;
		CreateDirectoryA(d, NULL);
		*u = '\\';
		CreateDirectoryA(d, NULL);
		*v = '\\';
		if (!CreateDirectoryA(d, NULL) && GetLastError() != ERROR_ALREADY_EXISTS) {
			fprintf(stderr, "置き場を作れない: %s (%lu)\n", d, GetLastError());
			return 1;
		}
		dsc_out = dsc_vdir;
	}
	if (!strcmp(argv[2], "macho"))
		for (int k = 3; k < argc; k++)
			do_macho(argv[k]);
	else if (!strcmp(argv[2], "dsc") || dsc_out)
		do_dsc(argv[3], argv + 4, argc - 4);
	if (dsc_out && !a64_dsc_finish()) {
		fprintf(stderr, "書けない: %s (%lu)\n", dsc_tmp, GetLastError());
		DeleteFileA(dsc_tmp);
		return 1;
	}
	/* 前のファイルを ydkproc が写していれば替えられない (その時は、作ったものを消す) */
	if (dsc_out && !MoveFileExA(dsc_tmp, dsc_path, MOVEFILE_REPLACE_EXISTING)) {
		fprintf(stderr, "名前を替えられない: %s → %s (%lu。使っている ydkproc があるかもしれない)\n", dsc_tmp, dsc_path, GetLastError());
		DeleteFileA(dsc_tmp);
		return 1;
	}
	if (dsc_out)
		printf("%s\n", dsc_path);
	printf("合計: ページ %llu、ブロック %llu、変換 %.0f ms、書いたページ %llu\n", (unsigned long long)total_pages, (unsigned long long)total_blocks, (double)a64_jstat.trans_tsc / 3.9e6,
	       (unsigned long long)a64_jstat.aot_saved);
	if (stat)
		st_print();
	if (bench && bench_pages)
		printf("読み込み: 1 ページ %.2f µs (あった %llu、無かった %llu)\n", (double)bench_tsc / 3900 / (double)bench_pages, (unsigned long long)a64_jstat.aot_pages, (unsigned long long)a64_jstat.aot_miss);
	return 0;
}
