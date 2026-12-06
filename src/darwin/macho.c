/*
 * SPDX-License-Identifier: MIT
 *
 * x86_64 の Mach-O の実行ファイルを読み込んで置き、命令のセクションの syscall 命令を書き換える。
 *
 * - 受けるのは MH_EXECUTE。fat (universal) なら x86_64 の部分を使う (macOS 26 のバイナリは x86_64 と arm64 の
 *   両方を含む見込み。設計書 9 章)
 * - セグメントは指定どおりの番地に置く (スライドしない)。__PAGEZERO (保護 0、ファイルの中身なし) は置かない。
 *   置く範囲が main の予約した窓 (0x100000000 から。core_window_reserve) の中ならそのまま、外なら 1 回の予約に
 *   まとめ、セグメントごとにコミットする
 * - 書き換えるのは、実行できるセグメントの中の、命令の印 (S_ATTR_PURE_INSTRUCTIONS か S_ATTR_SOME_INSTRUCTIONS)
 *   を持つセクションだけ。__TEXT の先頭にある Mach-O のヘッダとロードコマンドを命令として読まない
 * - 始め方は LC_UNIXTHREAD (静的なバイナリ)。LC_MAIN は dyld が要る (XNU の mach_loader.c) ので、
 *   MACHO_ALLOW_LC_MAIN のときだけ dyld なしで受ける。dylib に依るものは受けない (X3)
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "darwin.h"

#define MH_MAGIC_64 0xfeedfacfu
#define FAT_MAGIC_LE 0xbebafecau /* 0xcafebabe (ビッグエンディアン) を LE で読んだもの */
#define CPU_TYPE_X86_64 0x01000007u
#define MH_EXECUTE 2
#define LC_SEGMENT_64 0x19u
#define LC_UNIXTHREAD 0x5u
#define LC_MAIN 0x80000028u
#define LC_LOAD_DYLINKER 0xeu
#define LC_LOAD_DYLIB 0xcu
#define LC_LOAD_WEAK_DYLIB 0x80000018u
#define LC_REEXPORT_DYLIB 0x8000001fu
#define LC_LAZY_LOAD_DYLIB 0x20u
#define LC_LOAD_UPWARD_DYLIB 0x80000023u
#define VM_PROT_READ 1
#define VM_PROT_WRITE 2
#define VM_PROT_EXECUTE 4
#define S_ATTR_PURE_INSTRUCTIONS 0x80000000u
#define S_ATTR_SOME_INSTRUCTIONS 0x00000400u

#define PAGE 0x1000ull
#define MAX_FILE (256u << 20)
#define MAX_SEGS 64

struct seg {
	char name[17];
	u64 vmaddr, vmsize, fileoff, filesize;
	u32 initprot;
	const u8 *sects; /* section_64 の並び */
	u32 nsects;
};

static u32 rd32(const u8 *p) { u32 v; memcpy(&v, p, 4); return v; }
static u64 rd64(const u8 *p) { u64 v; memcpy(&v, p, 8); return v; }
static u32 be32(const u8 *p) { return (u32)p[0] << 24 | (u32)p[1] << 16 | (u32)p[2] << 8 | p[3]; }

#define FAIL(...)                                    \
	do {                                         \
		snprintf(err, errlen, __VA_ARGS__);  \
		goto fail;                           \
	} while (0)

static DWORD win_prot(u32 p)
{
	if (p & VM_PROT_EXECUTE)
		return (p & VM_PROT_WRITE) ? PAGE_EXECUTE_READWRITE : PAGE_EXECUTE_READ;
	if (p & VM_PROT_WRITE)
		return PAGE_READWRITE;
	if (p & VM_PROT_READ)
		return PAGE_READONLY;
	return PAGE_NOACCESS;
}

static u8 *read_file(const char *path, size_t *size, int *missing)
{
	HANDLE h = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
	*missing = 0;
	if (h == INVALID_HANDLE_VALUE) {
		*missing = 1;
		return NULL;
	}
	LARGE_INTEGER sz;
	u8 *buf = NULL;
	if (!GetFileSizeEx(h, &sz) || sz.QuadPart > MAX_FILE)
		goto out;
	buf = malloc((size_t)sz.QuadPart + 1);
	DWORD got;
	if (!buf || !ReadFile(h, buf, (DWORD)sz.QuadPart, &got, NULL) || got != (DWORD)sz.QuadPart) {
		free(buf);
		buf = NULL;
		goto out;
	}
	*size = (size_t)sz.QuadPart;
out:
	CloseHandle(h);
	return buf;
}

int macho_load(const char *path, unsigned flags, struct macho_image *img, char *err, size_t errlen)
{
	size_t fsize = 0;
	int missing;
	u8 *file = read_file(path, &fsize, &missing);
	const u8 *m;
	size_t msize;
	struct seg segs[MAX_SEGS];
	int nsegs = 0, have_thread = 0, have_main = 0, have_dylinker = 0;
	u64 main_off = 0;
	void *reserved = NULL;
	u64 rlo = 0, rhi = 0;
	int in_window = 0; /* main が早いうちに予約した窓の中 (外すときに解放しない) */

	memset(img, 0, sizeof *img);
	if (!file) {
		snprintf(err, errlen, "%s を読めない (%s)", path, missing ? "開けない" : "大きすぎるか読み込みに失敗");
		return missing ? -2 : -1;
	}
	m = file;
	msize = fsize;
	if (fsize >= 8 && rd32(file) == FAT_MAGIC_LE) {
		u32 n = be32(file + 4);
		int found = 0;
		if (n > 64 || 8 + (size_t)n * 20 > fsize)
			FAIL("fat のヘッダが壊れている");
		for (u32 i = 0; i < n; i++) {
			const u8 *a = file + 8 + i * 20;
			if (be32(a) == CPU_TYPE_X86_64) {
				u32 off = be32(a + 8), sz = be32(a + 12);
				if ((u64)off + sz > fsize)
					FAIL("fat の x86_64 の部分がファイルの外にある");
				m = file + off;
				msize = sz;
				found = 1;
				break;
			}
		}
		if (!found)
			FAIL("fat の中に x86_64 の部分が無い (arm64 は X4 の変換器が要る)");
	}
	if (msize < 32 || rd32(m) != MH_MAGIC_64)
		FAIL("64 ビットの Mach-O ではない");
	if (rd32(m + 4) != CPU_TYPE_X86_64)
		FAIL("x86_64 ではない (cputype %#x)", rd32(m + 4));
	if (rd32(m + 12) != MH_EXECUTE)
		FAIL("実行ファイル (MH_EXECUTE) ではない (filetype %u)", rd32(m + 12));
	u32 ncmds = rd32(m + 16), sizeofcmds = rd32(m + 20);
	if (sizeofcmds > msize - 32)
		FAIL("ロードコマンドがファイルの外にはみ出す");

	const u8 *p = m + 32, *end = m + 32 + sizeofcmds;
	for (u32 i = 0; i < ncmds; i++) {
		if (end - p < 8)
			FAIL("ロードコマンド %u が途中で切れている", i);
		u32 cmd = rd32(p), cmdsize = rd32(p + 4);
		if (cmdsize < 8 || cmdsize > (size_t)(end - p) || cmdsize % 8)
			FAIL("ロードコマンド %u の大きさ %u が不正", i, cmdsize);
		switch (cmd) {
		case LC_SEGMENT_64: {
			if (cmdsize < 72)
				FAIL("LC_SEGMENT_64 が短い");
			if (nsegs == MAX_SEGS)
				FAIL("セグメントが多すぎる");
			struct seg *s = &segs[nsegs++];
			memcpy(s->name, p + 8, 16);
			s->name[16] = 0;
			s->vmaddr = rd64(p + 24);
			s->vmsize = rd64(p + 32);
			s->fileoff = rd64(p + 40);
			s->filesize = rd64(p + 48);
			s->initprot = rd32(p + 60);
			s->nsects = rd32(p + 64);
			s->sects = p + 72;
			if ((u64)s->nsects * 80 > cmdsize - 72)
				FAIL("%s のセクションの表がはみ出す", s->name);
			if (s->fileoff > msize || s->filesize > msize - s->fileoff)
				FAIL("%s の中身がファイルの外にある", s->name);
			if (s->filesize > s->vmsize)
				FAIL("%s の filesize が vmsize より大きい", s->name);
			if (s->vmaddr % PAGE || s->fileoff % PAGE)
				FAIL("%s がページ (4KB) にそろっていない", s->name);
			if (s->vmaddr + s->vmsize < s->vmaddr)
				FAIL("%s の範囲が桁あふれする", s->name);
			break;
		}
		case LC_UNIXTHREAD: {
			const u8 *q = p + 8, *qe = p + cmdsize;
			while (qe - q >= 8) {
				u32 flavor = rd32(q), count = rd32(q + 4);
				q += 8;
				if ((u64)count * 4 > (u64)(qe - q))
					FAIL("LC_UNIXTHREAD の状態がはみ出す");
				if (flavor == DARWIN_x86_THREAD_STATE64 && count == DARWIN_x86_THREAD_STATE64_COUNT) {
					memcpy(img->regs, q, sizeof img->regs);
					have_thread = 1;
				}
				q += (size_t)count * 4;
			}
			if (!have_thread)
				FAIL("LC_UNIXTHREAD に x86_THREAD_STATE64 が無い");
			break;
		}
		case LC_MAIN:
			if (cmdsize < 24)
				FAIL("LC_MAIN が短い");
			have_main = 1;
			main_off = rd64(p + 8);
			break;
		case LC_LOAD_DYLINKER:
			have_dylinker = 1;
			break;
		case LC_LOAD_DYLIB:
		case LC_LOAD_WEAK_DYLIB:
		case LC_REEXPORT_DYLIB:
		case LC_LAZY_LOAD_DYLIB:
		case LC_LOAD_UPWARD_DYLIB:
			FAIL("dylib に依っている (dyld と libSystem は X3 から)");
		default:
			break;
		}
		p += cmdsize;
	}

	if (have_thread && have_main)
		FAIL("LC_UNIXTHREAD と LC_MAIN の両方がある");
	if (have_main && !(flags & MACHO_ALLOW_LC_MAIN))
		FAIL("LC_MAIN の実行ファイルは dyld が要る (偽のカーネルで試すなら --allow-lc-main)");
	if (have_thread && have_dylinker)
		FAIL("LC_LOAD_DYLINKER がある (dyld は X3 から)");
	if (!have_thread && !have_main)
		FAIL("始める所 (LC_UNIXTHREAD か LC_MAIN) が無い");

	/* 置く範囲 */
	u64 lo = ~0ull, hi = 0;
	for (int i = 0; i < nsegs; i++) {
		struct seg *s = &segs[i];
		if (s->vmsize == 0 || (s->initprot == 0 && s->filesize == 0))
			continue; /* __PAGEZERO など */
		if (s->vmaddr < lo)
			lo = s->vmaddr;
		if (s->vmaddr + s->vmsize > hi)
			hi = s->vmaddr + s->vmsize;
	}
	if (lo >= hi)
		FAIL("置くセグメントが無い");
	if (lo < 0x10000)
		FAIL("先頭の番地 %#llx が低すぎる", (unsigned long long)lo);
	rlo = lo & ~0xffffull;
	rhi = (hi + PAGE - 1) & ~(PAGE - 1);
	if (!core_window_contains(rlo, rhi))
		reserved = VirtualAlloc((void *)rlo, rhi - rlo, MEM_RESERVE, PAGE_NOACCESS);
	else
		reserved = (void *)rlo, in_window = 1;
	if (reserved != (void *)rlo)
		FAIL("番地 [%#llx, %#llx) を予約できない (Windows が使っている。err=%lu)", (unsigned long long)rlo,
		     (unsigned long long)rhi, GetLastError());

	/* 中身を写す */
	for (int i = 0; i < nsegs; i++) {
		struct seg *s = &segs[i];
		if (s->vmsize == 0 || (s->initprot == 0 && s->filesize == 0))
			continue;
		u64 sz = (s->vmsize + PAGE - 1) & ~(PAGE - 1);
		if (!VirtualAlloc((void *)s->vmaddr, sz, MEM_COMMIT, PAGE_READWRITE))
			FAIL("%s をコミットできない (err=%lu)", s->name, GetLastError());
		memcpy((void *)s->vmaddr, m + s->fileoff, s->filesize);
	}

	/* 書き換え */
	for (int i = 0; i < nsegs; i++) {
		struct seg *s = &segs[i];
		if (!(s->initprot & VM_PROT_EXECUTE) || s->vmsize == 0)
			continue;
		if (core_region_add(s->vmaddr, s->vmaddr + s->vmsize) < 0)
			FAIL("%s をコード領域に登録できない", s->name);
		for (u32 k = 0; k < s->nsects; k++) {
			const u8 *sc = s->sects + (size_t)k * 80;
			u64 addr = rd64(sc + 32), size = rd64(sc + 40);
			u32 sflags = rd32(sc + 64);
			char sname[17];
			memcpy(sname, sc, 16);
			sname[16] = 0;
			if (!(sflags & (S_ATTR_PURE_INSTRUCTIONS | S_ATTR_SOME_INSTRUCTIONS)) || size == 0)
				continue;
			if (addr < s->vmaddr || addr + size > s->vmaddr + s->filesize || addr + size < addr)
				FAIL("%s,%s がセグメントの中身の外にある", s->name, sname);
			struct core_rw_stats st = {0};
			if (core_rewrite((u8 *)addr, size, addr, &st) < 0)
				FAIL("%s,%s を書き換えられない", s->name, sname);
			img->syscalls += st.syscalls;
			core_vlog(1, "%s,%s [%#llx, +%#llx): syscall %zu 個 (書き換えなかったもの %zu、デコードできないバイト %zu)",
				  s->name, sname, (unsigned long long)addr, (unsigned long long)size, st.syscalls, st.skipped,
				  st.undecodable);
		}
	}

	/* 保護 */
	for (int i = 0; i < nsegs; i++) {
		struct seg *s = &segs[i];
		if (s->vmsize == 0 || (s->initprot == 0 && s->filesize == 0))
			continue;
		DWORD old;
		u64 sz = (s->vmsize + PAGE - 1) & ~(PAGE - 1);
		if (!VirtualProtect((void *)s->vmaddr, sz, win_prot(s->initprot), &old))
			FAIL("%s の保護を変えられない (err=%lu)", s->name, GetLastError());
		if (s->initprot & VM_PROT_EXECUTE)
			FlushInstructionCache(GetCurrentProcess(), (void *)s->vmaddr, sz);
	}

	/* 始める所。実行できるセグメントの中でなければならない */
	if (have_main) {
		img->lc_main = 1;
		const struct seg *text = NULL;
		for (int i = 0; i < nsegs; i++)
			if (segs[i].fileoff == 0 && segs[i].filesize > 0)
				text = &segs[i];
		if (!text)
			FAIL("LC_MAIN の基準になるセグメント (ファイルの先頭を含むもの) が無い");
		img->entry = text->vmaddr + main_off;
	} else {
		img->entry = img->regs[TS_RIP];
	}
	int ok = 0;
	for (int i = 0; i < nsegs; i++)
		if ((segs[i].initprot & VM_PROT_EXECUTE) && img->entry >= segs[i].vmaddr &&
		    img->entry < segs[i].vmaddr + segs[i].vmsize)
			ok = 1;
	if (!ok)
		FAIL("始める番地 %#llx が実行できるセグメントの中に無い", (unsigned long long)img->entry);

	img->lo = lo;
	img->hi = hi;
	free(file);
	return 0;
fail:
	if (reserved) {
		core_region_remove(rlo, rhi);
		if (in_window)
			VirtualFree(reserved, rhi - rlo, MEM_DECOMMIT);
		else
			VirtualFree(reserved, 0, MEM_RELEASE);
	}
	free(file);
	return -1;
}
