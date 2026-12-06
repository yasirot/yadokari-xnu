/*
 * SPDX-License-Identifier: MIT
 *
 * XNU の dylib のローダー (kload.h)。
 *
 * 形式は Mach-O の定義 (XNU の EXTERNAL_HEADERS/mach-o/loader.h) に従う。値はそこから写した。
 */
#include <windows.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "kload.h"

#define MH_MAGIC_64 0xfeedfacfu
#define CPU_TYPE_X86_64 0x01000007u
#define MH_DYLIB 6
#define LC_SEGMENT_64 0x19u
#define LC_SYMTAB 0x2u
#define LC_DYLD_INFO 0x22u
#define LC_DYLD_INFO_ONLY 0x80000022u
#define LC_DYLD_CHAINED_FIXUPS 0x80000034u
#define VM_PROT_READ 1
#define VM_PROT_WRITE 2
#define VM_PROT_EXECUTE 4
#define N_EXT 0x01
#define N_TYPE 0x0e
#define N_SECT 0x0e
#define N_STAB 0xe0

/* rebase と bind の命令 (mach-o/loader.h) */
#define REBASE_TYPE_POINTER 1
#define REBASE_OPCODE_MASK 0xf0
#define REBASE_IMMEDIATE_MASK 0x0f
#define REBASE_OPCODE_DONE 0x00
#define REBASE_OPCODE_SET_TYPE_IMM 0x10
#define REBASE_OPCODE_SET_SEGMENT_AND_OFFSET_ULEB 0x20
#define REBASE_OPCODE_ADD_ADDR_ULEB 0x30
#define REBASE_OPCODE_ADD_ADDR_IMM_SCALED 0x40
#define REBASE_OPCODE_DO_REBASE_IMM_TIMES 0x50
#define REBASE_OPCODE_DO_REBASE_ULEB_TIMES 0x60
#define REBASE_OPCODE_DO_REBASE_ADD_ADDR_ULEB 0x70
#define REBASE_OPCODE_DO_REBASE_ULEB_TIMES_SKIPPING_ULEB 0x80
#define BIND_TYPE_POINTER 1
#define BIND_OPCODE_MASK 0xf0
#define BIND_IMMEDIATE_MASK 0x0f
#define BIND_OPCODE_DONE 0x00
#define BIND_OPCODE_SET_DYLIB_ORDINAL_IMM 0x10
#define BIND_OPCODE_SET_DYLIB_ORDINAL_ULEB 0x20
#define BIND_OPCODE_SET_DYLIB_SPECIAL_IMM 0x30
#define BIND_OPCODE_SET_SYMBOL_TRAILING_FLAGS_IMM 0x40
#define BIND_OPCODE_SET_TYPE_IMM 0x50
#define BIND_OPCODE_SET_ADDEND_SLEB 0x60
#define BIND_OPCODE_SET_SEGMENT_AND_OFFSET_ULEB 0x70
#define BIND_OPCODE_ADD_ADDR_ULEB 0x80
#define BIND_OPCODE_DO_BIND 0x90
#define BIND_OPCODE_DO_BIND_ADD_ADDR_ULEB 0xa0
#define BIND_OPCODE_DO_BIND_ADD_ADDR_IMM_SCALED 0xb0
#define BIND_OPCODE_DO_BIND_ULEB_TIMES_SKIPPING_ULEB 0xc0

#define MAX_SEGS 32
#define MAX_MISSING 8
#define PAGE 0x1000ull

struct seg {
	char name[17];
	uint64_t vmaddr, vmsize, fileoff, filesize;
	uint32_t initprot;
};

struct ctx {
	struct kload_image *img;
	struct seg segs[MAX_SEGS];
	int nsegs;
	uint64_t span; /* リンクしたときの番地の上限 (予約の大きさ) */
	kload_resolve_fn resolve;
	void *rctx;
	char *err;
	size_t errlen;
	const char *missing[MAX_MISSING];
	int nmissing;
	int failed;
};

static uint32_t rd32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static uint64_t rd64(const uint8_t *p) { uint64_t v; memcpy(&v, p, 8); return v; }

static int fail(struct ctx *c, const char *fmt, ...) __attribute__((format(gnu_printf, 2, 3)));
static int fail(struct ctx *c, const char *fmt, ...)
{
	if (!c->failed) {
		va_list ap;
		va_start(ap, fmt);
		vsnprintf(c->err, c->errlen, fmt, ap);
		va_end(ap);
	}
	c->failed = 1;
	return -1;
}

/* ULEB128 / SLEB128。[*p, end) を超えたら失敗 */
static int uleb(const uint8_t **p, const uint8_t *end, uint64_t *out)
{
	uint64_t v = 0;
	int shift = 0;
	for (;;) {
		if (*p >= end || shift > 63)
			return -1;
		uint8_t b = *(*p)++;
		v |= (uint64_t)(b & 0x7f) << shift;
		shift += 7;
		if (!(b & 0x80))
			break;
	}
	*out = v;
	return 0;
}

static int sleb(const uint8_t **p, const uint8_t *end, int64_t *out)
{
	int64_t v = 0;
	int shift = 0;
	uint8_t b;
	do {
		if (*p >= end || shift > 63)
			return -1;
		b = *(*p)++;
		v |= (int64_t)(b & 0x7f) << shift;
		shift += 7;
	} while (b & 0x80);
	if (shift < 64 && (b & 0x40))
		v |= -((int64_t)1 << shift);
	*out = v;
	return 0;
}

/* セグメント seg の中の offset の 8 バイトの置き場所 (リンクしたときの番地の範囲の中か確かめる) */
static uint64_t *slot(struct ctx *c, uint64_t seg, uint64_t offset)
{
	if (seg >= (uint64_t)c->nsegs) {
		fail(c, "セグメントの番号 %llu が範囲の外", (unsigned long long)seg);
		return NULL;
	}
	const struct seg *s = &c->segs[seg];
	if (offset > s->vmsize || s->vmsize - offset < 8) {
		fail(c, "%s の中の位置 %#llx が範囲の外", s->name, (unsigned long long)offset);
		return NULL;
	}
	return (uint64_t *)(c->img->base + s->vmaddr + offset);
}

static int do_rebase(struct ctx *c, const uint8_t *p, const uint8_t *end)
{
	uint64_t seg = 0, off = 0, n, skip;
	int type = 0;
	uint64_t slide = (uint64_t)c->img->base;
	while (p < end && !c->failed) {
		uint8_t op = *p & REBASE_OPCODE_MASK, imm = *p & REBASE_IMMEDIATE_MASK;
		p++;
		switch (op) {
		case REBASE_OPCODE_DONE:
			return 0;
		case REBASE_OPCODE_SET_TYPE_IMM:
			type = imm;
			break;
		case REBASE_OPCODE_SET_SEGMENT_AND_OFFSET_ULEB:
			seg = imm;
			if (uleb(&p, end, &off))
				return fail(c, "rebase の表が壊れている");
			break;
		case REBASE_OPCODE_ADD_ADDR_ULEB:
			if (uleb(&p, end, &n))
				return fail(c, "rebase の表が壊れている");
			off += n;
			break;
		case REBASE_OPCODE_ADD_ADDR_IMM_SCALED:
			off += (uint64_t)imm * 8;
			break;
		case REBASE_OPCODE_DO_REBASE_IMM_TIMES:
		case REBASE_OPCODE_DO_REBASE_ULEB_TIMES:
		case REBASE_OPCODE_DO_REBASE_ADD_ADDR_ULEB:
		case REBASE_OPCODE_DO_REBASE_ULEB_TIMES_SKIPPING_ULEB:
			if (type != REBASE_TYPE_POINTER)
				return fail(c, "rebase の種類 %d は扱わない", type);
			n = 1;
			skip = 0;
			if (op == REBASE_OPCODE_DO_REBASE_IMM_TIMES)
				n = imm;
			else if (op == REBASE_OPCODE_DO_REBASE_ULEB_TIMES && uleb(&p, end, &n))
				return fail(c, "rebase の表が壊れている");
			else if (op == REBASE_OPCODE_DO_REBASE_ADD_ADDR_ULEB && uleb(&p, end, &skip))
				return fail(c, "rebase の表が壊れている");
			else if (op == REBASE_OPCODE_DO_REBASE_ULEB_TIMES_SKIPPING_ULEB &&
				 (uleb(&p, end, &n) || uleb(&p, end, &skip)))
				return fail(c, "rebase の表が壊れている");
			for (uint64_t i = 0; i < n; i++) {
				uint64_t *s = slot(c, seg, off);
				if (!s)
					return -1;
				*s += slide;
				c->img->rebases++;
				off += 8 + skip;
			}
			break;
		default:
			return fail(c, "rebase の命令 %#x は扱わない", op);
		}
	}
	return c->failed ? -1 : 0;
}

/* 遅延結合の口 (dyld_stub_binder)。読み込むときに全部結び付けるので、呼ばれたら止まる */
static void __attribute__((sysv_abi)) unexpected_stub_binder(void)
{
	fprintf(stderr, "kload: dyld_stub_binder が呼ばれた (遅延結合が残っている)\n");
	abort();
}

static void bind_one(struct ctx *c, uint64_t seg, uint64_t off, const char *name, int64_t addend)
{
	uint64_t *s = slot(c, seg, off);
	if (!s)
		return;
	void *addr = NULL;
	if (!strcmp(name, "dyld_stub_binder"))
		addr = (void *)unexpected_stub_binder;
	else
		addr = c->resolve(name, c->rctx);
	if (!addr) {
		for (int i = 0; i < c->nmissing; i++)
			if (!strcmp(c->missing[i], name))
				return;
		if (c->nmissing < MAX_MISSING)
			c->missing[c->nmissing] = name;
		c->nmissing++;
		return;
	}
	*s = (uint64_t)addr + (uint64_t)addend;
	c->img->binds++;
}

/* bind の表。lazy なら、DONE は 1 つの項目の終わりで、表の終わりまで続ける */
static int do_bind(struct ctx *c, const uint8_t *p, const uint8_t *end, int lazy)
{
	uint64_t seg = 0, off = 0, n, skip;
	int64_t addend = 0;
	const char *name = NULL;
	int type = BIND_TYPE_POINTER;
	while (p < end && !c->failed) {
		uint8_t op = *p & BIND_OPCODE_MASK, imm = *p & BIND_IMMEDIATE_MASK;
		p++;
		switch (op) {
		case BIND_OPCODE_DONE:
			if (!lazy)
				return 0;
			break;
		case BIND_OPCODE_SET_DYLIB_ORDINAL_IMM:
		case BIND_OPCODE_SET_DYLIB_SPECIAL_IMM:
			break; /* どの dylib かは見ない (記号はすべて resolve で引く) */
		case BIND_OPCODE_SET_DYLIB_ORDINAL_ULEB:
			if (uleb(&p, end, &n))
				return fail(c, "bind の表が壊れている");
			break;
		case BIND_OPCODE_SET_SYMBOL_TRAILING_FLAGS_IMM:
			name = (const char *)p;
			while (p < end && *p)
				p++;
			if (p >= end)
				return fail(c, "bind の表の記号の名前が終わらない");
			p++;
			break;
		case BIND_OPCODE_SET_TYPE_IMM:
			type = imm;
			break;
		case BIND_OPCODE_SET_ADDEND_SLEB:
			if (sleb(&p, end, &addend))
				return fail(c, "bind の表が壊れている");
			break;
		case BIND_OPCODE_SET_SEGMENT_AND_OFFSET_ULEB:
			seg = imm;
			if (uleb(&p, end, &off))
				return fail(c, "bind の表が壊れている");
			break;
		case BIND_OPCODE_ADD_ADDR_ULEB:
			if (uleb(&p, end, &n))
				return fail(c, "bind の表が壊れている");
			off += n;
			break;
		case BIND_OPCODE_DO_BIND:
		case BIND_OPCODE_DO_BIND_ADD_ADDR_ULEB:
		case BIND_OPCODE_DO_BIND_ADD_ADDR_IMM_SCALED:
		case BIND_OPCODE_DO_BIND_ULEB_TIMES_SKIPPING_ULEB:
			if (type != BIND_TYPE_POINTER)
				return fail(c, "bind の種類 %d は扱わない", type);
			if (!name)
				return fail(c, "bind の表で記号の名前より先に結び付けがある");
			n = 1;
			skip = 0;
			if (op == BIND_OPCODE_DO_BIND_ULEB_TIMES_SKIPPING_ULEB && (uleb(&p, end, &n) || uleb(&p, end, &skip)))
				return fail(c, "bind の表が壊れている");
			for (uint64_t i = 0; i < n && !c->failed; i++) {
				/* Mach-O の記号の名前は、C の名前の前に _ が付く。resolve にはそのまま渡す */
				bind_one(c, seg, off, name, addend);
				off += 8 + skip;
			}
			if (op == BIND_OPCODE_DO_BIND_ADD_ADDR_ULEB) {
				if (uleb(&p, end, &n))
					return fail(c, "bind の表が壊れている");
				off += n;
			} else if (op == BIND_OPCODE_DO_BIND_ADD_ADDR_IMM_SCALED) {
				off += (uint64_t)imm * 8;
			}
			break;
		default:
			return fail(c, "bind の命令 %#x は扱わない", op);
		}
	}
	return c->failed ? -1 : 0;
}

static DWORD win_prot(uint32_t p)
{
	if (p & VM_PROT_EXECUTE)
		return (p & VM_PROT_WRITE) ? PAGE_EXECUTE_READWRITE : PAGE_EXECUTE_READ;
	if (p & VM_PROT_WRITE)
		return PAGE_READWRITE;
	if (p & VM_PROT_READ)
		return PAGE_READONLY;
	return PAGE_NOACCESS;
}

static uint8_t *read_file(const char *path, size_t *size)
{
	HANDLE h = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
	if (h == INVALID_HANDLE_VALUE)
		return NULL;
	LARGE_INTEGER sz;
	uint8_t *buf = NULL;
	DWORD got;
	if (GetFileSizeEx(h, &sz) && sz.QuadPart > 0 && sz.QuadPart < (1ll << 31) &&
	    (buf = malloc((size_t)sz.QuadPart)) != NULL) {
		if (ReadFile(h, buf, (DWORD)sz.QuadPart, &got, NULL) && got == (DWORD)sz.QuadPart) {
			*size = (size_t)sz.QuadPart;
		} else {
			free(buf);
			buf = NULL;
		}
	}
	CloseHandle(h);
	return buf;
}

int kload_open(const char *path, kload_resolve_fn resolve, void *rctx, struct kload_image *img, char *err, size_t errlen)
{
	return kload_open_at(path, NULL, resolve, rctx, img, err, errlen);
}

int kload_open_at(const char *path, void *want, kload_resolve_fn resolve, void *rctx, struct kload_image *img, char *err,
		  size_t errlen)
{
	struct ctx c = {.img = img, .resolve = resolve, .rctx = rctx, .err = err, .errlen = errlen};
	const uint8_t *rebase = NULL, *bind = NULL, *lazy = NULL;
	uint32_t rebase_size = 0, bind_size = 0, lazy_size = 0;

	memset(img, 0, sizeof *img);
	err[0] = 0;
	img->file = read_file(path, &img->file_size);
	if (!img->file) {
		snprintf(err, errlen, "%s を読めない", path);
		return -1;
	}
	const uint8_t *m = img->file;
	size_t msize = img->file_size;
	if (msize < 32 || rd32(m) != MH_MAGIC_64 || rd32(m + 4) != CPU_TYPE_X86_64 || rd32(m + 12) != MH_DYLIB) {
		fail(&c, "x86_64 の Mach-O の dylib ではない");
		goto out;
	}
	uint32_t ncmds = rd32(m + 16), sizeofcmds = rd32(m + 20);
	if (sizeofcmds > msize - 32) {
		fail(&c, "ロードコマンドがファイルの外にはみ出す");
		goto out;
	}
	const uint8_t *p = m + 32, *end = m + 32 + sizeofcmds;
	for (uint32_t i = 0; i < ncmds && !c.failed; i++) {
		if (end - p < 8) {
			fail(&c, "ロードコマンド %u が途中で切れている", i);
			break;
		}
		uint32_t cmd = rd32(p), cmdsize = rd32(p + 4);
		if (cmdsize < 8 || cmdsize > (size_t)(end - p)) {
			fail(&c, "ロードコマンド %u の大きさが不正", i);
			break;
		}
		if (cmd == LC_SEGMENT_64) {
			if (cmdsize < 72 || c.nsegs == MAX_SEGS) {
				fail(&c, "LC_SEGMENT_64 が短いか多すぎる");
				break;
			}
			struct seg *s = &c.segs[c.nsegs++];
			memcpy(s->name, p + 8, 16);
			s->name[16] = 0;
			s->vmaddr = rd64(p + 24);
			s->vmsize = rd64(p + 32);
			s->fileoff = rd64(p + 40);
			s->filesize = rd64(p + 48);
			s->initprot = rd32(p + 60);
			if (s->fileoff > msize || s->filesize > msize - s->fileoff || s->filesize > s->vmsize ||
			    s->vmaddr % PAGE || s->vmaddr + s->vmsize < s->vmaddr)
				fail(&c, "セグメント %s の範囲が不正", s->name);
			else if (s->vmaddr + s->vmsize > c.span)
				c.span = s->vmaddr + s->vmsize;
		} else if (cmd == LC_DYLD_INFO_ONLY || cmd == LC_DYLD_INFO) {
			if (cmdsize < 48) {
				fail(&c, "LC_DYLD_INFO が短い");
				break;
			}
			uint32_t ro = rd32(p + 8), rs = rd32(p + 12), bo = rd32(p + 16), bs = rd32(p + 20);
			uint32_t lo = rd32(p + 32), ls = rd32(p + 36);
			if ((uint64_t)ro + rs > msize || (uint64_t)bo + bs > msize || (uint64_t)lo + ls > msize) {
				fail(&c, "LC_DYLD_INFO の表がファイルの外にある");
				break;
			}
			rebase = m + ro, rebase_size = rs;
			bind = m + bo, bind_size = bs;
			lazy = m + lo, lazy_size = ls;
		} else if (cmd == LC_DYLD_CHAINED_FIXUPS) {
			fail(&c, "chained fixups は扱わない (ld64.lld に -no_fixup_chains を付けてリンクする)");
		} else if (cmd == LC_SYMTAB) {
			if (cmdsize < 24) {
				fail(&c, "LC_SYMTAB が短い");
				break;
			}
			img->symoff = rd32(p + 8);
			img->nsyms = rd32(p + 12);
			img->stroff = rd32(p + 16);
			img->strsize = rd32(p + 20);
			if ((uint64_t)img->symoff + (uint64_t)img->nsyms * 16 > msize || (uint64_t)img->stroff + img->strsize > msize)
				fail(&c, "記号の表がファイルの外にある");
		}
		p += cmdsize;
	}
	if (c.failed)
		goto out;
	if (!c.nsegs || !c.span) {
		fail(&c, "置くセグメントが無い");
		goto out;
	}

	/* 置く。want が NULL なら番地は OS に選ばせる */
	img->size = (size_t)((c.span + PAGE - 1) & ~(PAGE - 1));
	img->base = VirtualAlloc(want, img->size, MEM_RESERVE, PAGE_NOACCESS);
	if (!img->base || (want && img->base != want)) {
		fail(&c, "%p から %zu バイトを予約できない (err=%lu)", want, img->size, GetLastError());
		goto out;
	}
	for (int i = 0; i < c.nsegs; i++) {
		struct seg *s = &c.segs[i];
		if (!s->vmsize)
			continue;
		uint64_t sz = (s->vmsize + PAGE - 1) & ~(PAGE - 1);
		if (!VirtualAlloc(img->base + s->vmaddr, sz, MEM_COMMIT, PAGE_READWRITE)) {
			fail(&c, "%s をコミットできない (err=%lu)", s->name, GetLastError());
			goto out;
		}
		memcpy(img->base + s->vmaddr, m + s->fileoff, s->filesize);
	}
	if (rebase && do_rebase(&c, rebase, rebase + rebase_size) < 0)
		goto out;
	if (bind && do_bind(&c, bind, bind + bind_size, 0) < 0)
		goto out;
	if (lazy && do_bind(&c, lazy, lazy + lazy_size, 1) < 0)
		goto out;
	if (c.nmissing) {
		int n = snprintf(err, errlen, "見つからない記号が %d 個:", c.nmissing);
		for (int i = 0; i < c.nmissing && i < MAX_MISSING && n > 0 && (size_t)n < errlen; i++)
			n += snprintf(err + n, errlen - (size_t)n, " %s", c.missing[i]);
		c.failed = 1;
		goto out;
	}
	for (int i = 0; i < c.nsegs; i++) {
		struct seg *s = &c.segs[i];
		if (!s->vmsize)
			continue;
		DWORD old;
		uint64_t sz = (s->vmsize + PAGE - 1) & ~(PAGE - 1);
		if (!VirtualProtect(img->base + s->vmaddr, sz, win_prot(s->initprot), &old)) {
			fail(&c, "%s の保護を変えられない (err=%lu)", s->name, GetLastError());
			goto out;
		}
		if (s->initprot & VM_PROT_EXECUTE)
			FlushInstructionCache(GetCurrentProcess(), img->base + s->vmaddr, sz);
	}
out:
	if (c.failed) {
		kload_close(img);
		return -1;
	}
	return 0;
}

static void *find_sym(const struct kload_image *img, const char *name, int ext_only)
{
	if (!img->file || !img->nsyms)
		return NULL;
	for (uint32_t i = 0; i < img->nsyms; i++) {
		const uint8_t *n = img->file + img->symoff + (size_t)i * 16;
		uint32_t strx = rd32(n);
		uint8_t type = n[4];
		uint64_t value = rd64(n + 8);
		if ((type & N_STAB) || (ext_only && !(type & N_EXT)) || (type & N_TYPE) != N_SECT || strx >= img->strsize)
			continue;
		const char *s = (const char *)img->file + img->stroff + strx;
		if (strnlen(s, img->strsize - strx) < img->strsize - strx && !strcmp(s, name))
			return img->base + value;
	}
	return NULL;
}

int kload_slide_header(struct kload_image *img)
{
	uint8_t *m = img->base;
	if (!m || rd32(m) != 0xfeedfacfu)
		return -1;
	uint32_t ncmds = rd32(m + 16), sizeofcmds = rd32(m + 20);
	uint8_t *p = m + 32, *end = m + 32 + sizeofcmds;
	uint8_t *tseg;
	size_t tsize;
	DWORD old;
	/* ヘッダは __TEXT の先頭にあり、読み出しと実行だけで置いてある。書き換える間だけ書き込みを許す */
	if (kload_segment(img, "__TEXT", &tseg, &tsize) < 0 || !VirtualProtect(m, PAGE, PAGE_READWRITE, &old))
		return -1;
	uint64_t slide = (uint64_t)(uintptr_t)img->base;
	for (uint32_t i = 0; i < ncmds && end - p >= 8; i++) {
		uint32_t cmd = rd32(p), cmdsize = rd32(p + 4);
		if (cmdsize < 8 || cmdsize > (size_t)(end - p))
			break;
		if (cmd == LC_SEGMENT_64 && cmdsize >= 72) {
			uint64_t v = rd64(p + 24) + slide;
			memcpy(p + 24, &v, 8);
			uint32_t nsects = rd32(p + 64);
			for (uint32_t k = 0; k < nsects && 72 + (size_t)(k + 1) * 80 <= cmdsize; k++) {
				uint8_t *sec = p + 72 + (size_t)k * 80;
				uint64_t a = rd64(sec + 32) + slide;
				memcpy(sec + 32, &a, 8);
			}
		}
		p += cmdsize;
	}
	VirtualProtect(m, PAGE, old, &old);
	return 0;
}

int kload_segment(const struct kload_image *img, const char *name, uint8_t **addr, size_t *size)
{
	if (!img->file || img->file_size < 32)
		return -1;
	const uint8_t *m = img->file;
	uint32_t ncmds = rd32(m + 16), sizeofcmds = rd32(m + 20);
	if (32 + (size_t)sizeofcmds > img->file_size)
		return -1;
	const uint8_t *p = m + 32, *end = m + 32 + sizeofcmds;
	for (uint32_t i = 0; i < ncmds && end - p >= 8; i++) {
		uint32_t cmd = rd32(p), cmdsize = rd32(p + 4);
		if (cmdsize < 8 || cmdsize > (size_t)(end - p))
			return -1;
		if (cmd == LC_SEGMENT_64 && cmdsize >= 72 && !strncmp((const char *)p + 8, name, 16)) {
			*addr = img->base + rd64(p + 24);
			*size = rd64(p + 32);
			return 0;
		}
		p += cmdsize;
	}
	return -1;
}

void *kload_sym(const struct kload_image *img, const char *name)
{
	return find_sym(img, name, 1);
}

void *kload_sym_any(const struct kload_image *img, const char *name)
{
	return find_sym(img, name, 0);
}

const char *kload_addr2sym(const struct kload_image *img, const void *addr, uint64_t *off)
{
	const uint8_t *a = addr;
	if (!img->base || a < img->base || a >= img->base + img->size || !img->nsyms)
		return NULL;
	uint64_t want = (uint64_t)(a - img->base), best = 0;
	const char *name = NULL;
	for (uint32_t i = 0; i < img->nsyms; i++) {
		const uint8_t *n = img->file + img->symoff + (size_t)i * 16;
		uint32_t strx = rd32(n);
		uint8_t type = n[4];
		uint64_t value = rd64(n + 8);
		if ((type & N_STAB) || (type & N_TYPE) != N_SECT || strx >= img->strsize || value > want)
			continue;
		if (!name || value >= best) {
			best = value;
			name = (const char *)img->file + img->stroff + strx;
		}
	}
	if (name && off)
		*off = want - best;
	return name;
}

void kload_close(struct kload_image *img)
{
	if (img->base)
		VirtualFree(img->base, 0, MEM_RELEASE);
	free(img->file);
	memset(img, 0, sizeof *img);
}
