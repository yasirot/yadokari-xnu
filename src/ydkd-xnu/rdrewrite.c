/*
 * SPDX-License-Identifier: MIT
 *
 * ydkd-xnu: RAM ディスクに置く Mach-O の syscall 命令を、置く前に書き換える (internal/design/x1-plan.md の「busybox までの
 * 道筋」の 6)。
 *
 * Windows の syscall の入口は番号の下 12 ビットだけを使うので、Darwin の番号のまま syscall 命令を実行すると NT の
 * 別のサービスが動く。X0 の書き換え (src/core/rewrite.c: 命令の境にある 0F 05 を CC 90 = int3; nop に) を、命令の
 * セクション (S_ATTR_PURE_INSTRUCTIONS / S_ATTR_SOME_INSTRUCTIONS) ごとに掛ける。ydkproc の VEH は int3 の次が nop
 * なら syscall として扱う。
 *
 * RAM ディスクが cpio (newc。arch 層の ramfs がルートに広げる) なら、その中の Mach-O のファイルを 1 つずつ書き換える。
 *
 * これは自前で用意した静的なバイナリのための近道で、カーネルが置く Apple のバイナリ (共有キャッシュなど) には
 * 効かない (設計書 4.6 の写しのページの方式が要る)。
 */
#include <stdint.h>
#include <string.h>
#include "../core/core.h"
#include "rdrewrite.h"
#include "gstramp.h"
#include "../core/x86dec.h"

#define MH_MAGIC_64 0xfeedfacfu
#define LC_SEGMENT_64 0x19u
#define S_ATTR_PURE_INSTRUCTIONS 0x80000000u
#define S_ATTR_SOME_INSTRUCTIONS 0x00000400u

struct mh64 {
	uint32_t magic, cputype, cpusubtype, filetype, ncmds, sizeofcmds, flags, reserved;
};
struct lc {
	uint32_t cmd, cmdsize;
};
struct seg64 {
	uint32_t cmd, cmdsize;
	char segname[16];
	uint64_t vmaddr, vmsize, fileoff, filesize;
	uint32_t maxprot, initprot, nsects, flags;
};
struct sect64 {
	char sectname[16], segname[16];
	uint64_t addr, size;
	uint32_t offset, align, reloff, nreloc, flags, reserved1, reserved2, reserved3;
};

/*
 * %gs を使う命令を数える (書き換えはしない)。RAM ディスクの Mach-O は hostfs の %gs の書き換えに載らないので、macOS の
 * TSD を %gs で読むバイナリ (dyld など) を置くと、Windows の TEB を黙って読む。見つけたら知らせる (--hostdir で渡す)
 */
struct gs_count {
	const uint8_t *p;
	uint64_t va;
	size_t n;
};

static void gs_count_insn(uint64_t addr, int len, int flags, void *arg)
{
	(void)flags;
	struct gs_count *c = arg;
	if (len <= 0)
		return;
	const uint8_t *q = c->p + (addr - c->va);
	for (int i = 0; i < len && gs_is_prefix(q[i]); i++) {
		if (q[i] == 0x65) {
			uint8_t t[GS_TRAMP_MAX + 5];
			int tl = 0;
			if (gs_plan(q, len, t, &tl) != GS_UNSUPPORTED)
				c->n++;
			return;
		}
	}
}

int rd_rewrite_macho(uint8_t *buf, size_t len, size_t *nsyscalls)
{
	*nsyscalls = 0;
	if (len < sizeof(struct mh64))
		return 0;
	struct mh64 *h = (struct mh64 *)buf;
	if (h->magic != MH_MAGIC_64)
		return 0; /* Mach-O でなければ何もしない */
	size_t off = sizeof *h;
	for (uint32_t i = 0; i < h->ncmds; i++) {
		if (off + sizeof(struct lc) > len)
			return -1;
		struct lc *l = (struct lc *)(buf + off);
		if (l->cmdsize < sizeof *l || off + l->cmdsize > len)
			return -1;
		if (l->cmd == LC_SEGMENT_64) {
			struct seg64 *sg = (struct seg64 *)l;
			struct sect64 *sc = (struct sect64 *)(sg + 1);
			for (uint32_t k = 0; k < sg->nsects; k++, sc++) {
				if ((uint8_t *)(sc + 1) > buf + off + l->cmdsize)
					return -1;
				if (!(sc->flags & (S_ATTR_PURE_INSTRUCTIONS | S_ATTR_SOME_INSTRUCTIONS)) || sc->size == 0)
					continue;
				if ((uint64_t)sc->offset + sc->size > len)
					return -1;
				/* 書き換えの記録 (core の領域) は使わないので、すぐ外す (cpio の中の Mach-O は番地が重なる) */
				struct core_rw_stats st = {0};
				struct gs_count gc = {buf + sc->offset, sc->addr, 0};
				x86_sweep(buf + sc->offset, (size_t)sc->size, sc->addr, gs_count_insn, &gc);
				if (gc.n)
					core_log("RAM ディスクの Mach-O に %%gs を使う命令が %zu 個ある (書き換えない。macOS のバイナリは "
						 "--hostdir で渡す)", gc.n);
				if (core_region_add(sc->addr, sc->addr + sc->size) < 0)
					return -1;
				int r = core_rewrite(buf + sc->offset, (size_t)sc->size, sc->addr, &st);
				core_region_remove(sc->addr, sc->addr + sc->size);
				if (r < 0)
					return -1;
				*nsyscalls += st.syscalls;
			}
		}
		off += l->cmdsize;
	}
	return 1;
}

static uint32_t hex8(const uint8_t *p)
{
	uint32_t v = 0;
	for (int i = 0; i < 8; i++) {
		uint8_t c = p[i];
		v = (v << 4) | (uint32_t)(c >= 'a' ? c - 'a' + 10 : c >= 'A' ? c - 'A' + 10 : c - '0');
	}
	return v;
}

#define ALIGN4(x) (((x) + 3) & ~(size_t)3)

int rd_rewrite(uint8_t *buf, size_t len, size_t *nsyscalls, size_t *nmacho)
{
	*nsyscalls = 0;
	*nmacho = 0;
	if (len < 6 || memcmp(buf, "07070", 5) != 0) {
		int r = rd_rewrite_macho(buf, len, nsyscalls);
		*nmacho = r > 0;
		return r;
	}
	/* cpio (newc): 普通のファイルで、64 ビットの Mach-O であるものを、その場で書き換える */
	size_t off = 0;
	while (off + 110 <= len) {
		if (memcmp(buf + off, "070701", 6) != 0 && memcmp(buf + off, "070702", 6) != 0)
			return -1;
		uint32_t mode = hex8(buf + off + 14), fsize = hex8(buf + off + 54), namesize = hex8(buf + off + 94);
		if (namesize == 0 || off + 110 + namesize > len)
			return -1;
		const char *name = (const char *)buf + off + 110;
		size_t doff = ALIGN4(off + 110 + namesize);
		if (namesize == 11 && memcmp(name, "TRAILER!!!", 11) == 0)
			return 2;
		if (doff + fsize > len)
			return -1;
		if ((mode & 0170000) == 0100000) {
			size_t n = 0;
			int r = rd_rewrite_macho(buf + doff, fsize, &n);
			if (r < 0)
				return -1;
			*nmacho += r > 0;
			*nsyscalls += n;
		}
		off = ALIGN4(doff + fsize);
	}
	return 2;
}
