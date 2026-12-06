/*
 * SPDX-License-Identifier: MIT
 *
 * E10 段取り 3 (internal/design/x1-plan.md の「段取り」): hostfs の書き換えの監査。hostfs の調べの記録 (ydkd-xnu を
 * YDK_HOSTFS_DUMP=<名前> で動かした <名前>.txt / .rng) を読み、命令のセクションのすべての 0x65 のバイトと 0F 05 の
 * 並びを分ける:
 *   (a) hostfs が書き換える (トランポリンか int3。syscall は CC 90) 命令の接頭辞
 *   (b) x86dec が見つけた別の命令の中 (即値、変位、opcode など)
 *   (c) 説明が付かない: x86dec が %gs の接頭辞と読んだが書き換えない命令 (cgs)、どの命令にも入らない (none)
 * それぞれに、独立なデコーダー (Intel XED) が同じ所に同じ長さの命令を見るか、その命令が本当に %gs のメモリを読み書き
 * するか、jump table の中か (下の見つけ方。LC_DATA_IN_CODE のある image で確かめる) を添える。
 *
 * 判断 (a) は hostfs の記録から取る (選び方をここで作り直さない)。x86dec のスイープは記録の区切り (--dump の .rng) で、
 * XED と jump table の見つけ方は関数の先頭の区切り (--fr の .rng。段取り 3 の後の記録) で行う。
 *
 * WSL で作る (XED は git clone intelxed/xed と mbuild、python3 mfile.py で作ったもの):
 *   gcc -O2 -o gsaudit gsaudit.c ../../src/core/x86dec.c -I$XED/obj/wkit/include $XED/obj/wkit/lib/libxed.a
 *   gsaudit --dump=記録 --fr=記録(後) --root=相対のパスの起点 [--dice=dice.txt] [--jobs=N] > 結果
 * 出力: 「C 群 名前 数」(数え) と、項目の行 (gsreport.py がまとめる)。群は dsc (共有キャッシュ) か dyld。
 */
#define _GNU_SOURCE
#include <ctype.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>
#include "../../src/core/x86dec.h"
#include "xed/xed-interface.h"

#define MAXF 64

static char *fpath[MAXF];
static int fdsc[MAXF]; /* 共有キャッシュのファイルか */
static int ffd[MAXF];

/* hostfs の判断: %gs の候補 (G) と 0F 05 の並び (Y) */
struct grec {
	uint64_t key; /* ファイルの番号 << 40 | ファイルの中の位置 */
	int len;
	char src, how;
};
struct yrec {
	uint64_t key;
	int dec, strong, take;
};
static struct grec *gr;
static size_t ngr, cgr;
static struct yrec *yr;
static size_t nyr, cyr;

struct sect {
	int file;
	uint64_t off, size, va;
	size_t ncut, nfr;
	uint32_t *cut, *fr; /* 記録の区切り、関数の先頭の区切り (セクションの先頭からの位置) */
};
static struct sect *sec;
static size_t nsec, csec;

struct dice {
	uint64_t va;
	uint32_t len, kind;
};
static struct dice *dc;
static size_t ndc, cdc;

static void *grow(void *p, size_t *cap, size_t need, size_t el)
{
	if (need <= *cap)
		return p;
	size_t c = *cap ? *cap * 2 : 1024;
	while (c < need)
		c *= 2;
	p = realloc(p, c * el);
	if (!p) {
		perror("realloc");
		exit(2);
	}
	*cap = c;
	return p;
}

static int cmp_g(const void *a, const void *b)
{
	uint64_t x = ((const struct grec *)a)->key, y = ((const struct grec *)b)->key;
	return x < y ? -1 : x > y;
}
static int cmp_y(const void *a, const void *b)
{
	uint64_t x = ((const struct yrec *)a)->key, y = ((const struct yrec *)b)->key;
	return x < y ? -1 : x > y;
}
static int cmp_d(const void *a, const void *b)
{
	uint64_t x = ((const struct dice *)a)->va, y = ((const struct dice *)b)->va;
	return x < y ? -1 : x > y;
}

/* 書き換えた %gs のサイト (how が C G I i) で key から始まるもの */
static const struct grec *g_site(uint64_t key)
{
	size_t lo = 0, hi = ngr;
	while (lo < hi) {
		size_t m = (lo + hi) / 2;
		if (gr[m].key < key)
			lo = m + 1;
		else
			hi = m;
	}
	for (; lo < ngr && gr[lo].key == key; lo++)
		if (strchr("CGIi", gr[lo].how))
			return &gr[lo];
	return NULL;
}

static const struct grec *g_any(uint64_t key)
{
	size_t lo = 0, hi = ngr;
	while (lo < hi) {
		size_t m = (lo + hi) / 2;
		if (gr[m].key < key)
			lo = m + 1;
		else
			hi = m;
	}
	const struct grec *r = NULL;
	for (; lo < ngr && gr[lo].key == key; lo++)
		if (!r || r->how == 'O')
			r = &gr[lo];
	return r;
}

static const struct yrec *y_find(uint64_t key)
{
	size_t lo = 0, hi = nyr;
	while (lo < hi) {
		size_t m = (lo + hi) / 2;
		if (yr[m].key < key)
			lo = m + 1;
		else
			hi = m;
	}
	return lo < nyr && yr[lo].key == key ? &yr[lo] : NULL;
}

static char *winpath(const char *w, const char *root)
{
	char *p = malloc(strlen(w) + strlen(root) + 16);
	if (isalpha((unsigned char)w[0]) && w[1] == ':') {
		sprintf(p, "/mnt/%c%s", tolower((unsigned char)w[0]), w + 2);
	} else {
		sprintf(p, "%s/%s", root, w);
	}
	for (char *q = p; *q; q++)
		if (*q == '\\')
			*q = '/';
	return p;
}

/* 記録 (txt と rng) を読む。fr なら区切りを sec[].fr に入れるだけ */
static void load_dump(const char *name, const char *root, int fr)
{
	char path[4096];
	snprintf(path, sizeof path, "%s.txt", name);
	FILE *t = fopen(path, "r");
	snprintf(path, sizeof path, "%s.rng", name);
	FILE *r = fopen(path, "rb");
	if (!t || !r) {
		fprintf(stderr, "記録を開けない: %s\n", name);
		exit(2);
	}
	char line[8192];
	size_t si = 0;
	while (fgets(line, sizeof line, t)) {
		line[strcspn(line, "\r\n")] = 0; /* Windows で書いた記録は CRLF */
		unsigned file;
		unsigned long long off, va, size;
		size_t n;
		if (line[0] == 'F' && !fr) {
			char w[4096];
			if (sscanf(line, "F %u %llu %4095[^\n]", &file, &size, w) == 3 && file < MAXF) {
				fpath[file] = winpath(w, root);
				fdsc[file] = strstr(w, "dyld_shared_cache") != NULL;
			}
		} else if (line[0] == 'S') {
			if (sscanf(line, "S %u %llu %llu %llu %zu", &file, &off, &size, &va, &n) != 5)
				continue;
			uint32_t *c = malloc(n * 4 + 4);
			if (fread(c, 4, n, r) != n) {
				fprintf(stderr, "rng が短い\n");
				exit(2);
			}
			if (fr) {
				if (si >= nsec || sec[si].file != (int)file || sec[si].off != off || sec[si].size != size) {
					fprintf(stderr, "--fr の記録のセクションが合わない (%zu)\n", si);
					exit(2);
				}
				sec[si].fr = c;
				sec[si].nfr = n;
			} else {
				sec = grow(sec, &csec, nsec + 1, sizeof *sec);
				sec[nsec++] = (struct sect){(int)file, off, size, va, n, 0, c, NULL};
			}
			si++;
		} else if (line[0] == 'G' && !fr) {
			int len;
			char src, how;
			if (sscanf(line, "G %u %llu %llu %d %c %c", &file, &off, &va, &len, &src, &how) == 6) {
				gr = grow(gr, &cgr, ngr + 1, sizeof *gr);
				gr[ngr++] = (struct grec){((uint64_t)file << 40) | off, len, src, how};
			}
		} else if (line[0] == 'Y' && !fr) {
			int d, s, k;
			if (sscanf(line, "Y %u %llu %llu %d %d %d", &file, &off, &va, &d, &s, &k) == 6) {
				yr = grow(yr, &cyr, nyr + 1, sizeof *yr);
				yr[nyr++] = (struct yrec){((uint64_t)file << 40) | off, d, s, k};
			}
		}
	}
	if (fr && si != nsec) {
		fprintf(stderr, "--fr の記録のセクションの数が合わない\n");
		exit(2);
	}
	fclose(t);
	fclose(r);
}

/* --- 数え --- */

enum {
	/* 0x65 のバイト */
	G_ALL,
	G_A,          /* 書き換える命令の接頭辞 */
	G_A_XEDOK,    /* うち XED も同じ所に同じ長さの %gs のメモリの命令を見る */
	G_A_TAB,      /* うち jump table の中 (書き換えるとデータが壊れる) */
	G_A_REACH,    /* うち関数の先頭から制御の流れで届く */
	G_B,          /* 別の命令の中 */
	G_B_TAB,      /* うち jump table の中 */
	G_B_XEDGS,    /* うち XED はそこから始まる %gs のメモリの命令を見る (見落としの疑い) */
	G_CGS,        /* x86dec は %gs の接頭辞と読むが書き換えない */
	G_CGS_TAB,    /* うち jump table の中 (屑) */
	G_CGS_REAL,   /* うち表の外で、XED も同じ命令を見て %gs のメモリを読み書きする (本物で書き換えない形) */
	G_CGS_REAL_REACH, /* うち制御の流れで届く */
	G_CGS_NOMEM,  /* うち表の外で、XED も同じ命令を見るが %gs のメモリを使わない (接頭辞は意味が無い) */
	G_CGS_XEDDIS, /* うち表の外で、XED が同じ所に同じ長さの命令を見ない */
	G_CGS_DUP,    /* (c) の命令の 2 つ目以降の 0x65 (65 65 ... の形。命令ごとに数えるため分ける) */
	G_NONE,       /* どの命令にも入らない (デコードできないバイト) */
	G_NONE_TAB,
	G_NONE_XEDGS, /* うち XED はそこから %gs のメモリの命令を見る */
	G_XEDONLY,    /* XED が %gs のメモリの命令を見るが hostfs は書き換えない (表の外) */
	G_XEDONLY_TAB,
	/* 0F 05 */
	Y_ALL,
	Y_A,
	Y_A_XEDOK,
	Y_A_TAB,
	Y_REJ,        /* x86dec は命令の境に見つけたが、番号を入れる命令が無いのでデータと見た */
	Y_REJ_TAB,
	Y_REJ_XEDOK,  /* うち XED も syscall と見る */
	Y_B,
	Y_B_TAB,
	Y_B_XEDSYS,   /* 別の命令の中だが XED は syscall と見る (見落としの疑い) */
	Y_NONE,
	Y_NONE_XEDSYS,
	Y_SKIPPED,    /* 接頭辞付き (hostfs は書き換えない) */
	/* jump table の見つけ方 */
	T_BYTES,
	T_TABLES,
	D_BYTES,      /* LC_DATA_IN_CODE の jump table のバイト */
	D_COVERED,    /* うち見つけ方も表と見た */
	D_TAB_OUT,    /* DATA_IN_CODE のある image のセクションで、表と見たが DATA_IN_CODE に無いバイト */
	/* hostfs の jump table の判断 (記録の 'T') と、ここの見つけ方の突き合わせ (%gs の候補の先頭ごと) */
	H_T_TAB,      /* hostfs も表、ここも表 */
	H_T_NOTAB,    /* hostfs は表、ここは表でない */
	H_NOT_TAB,    /* hostfs は表と見ず、ここは表 */
	/* デコーダーの食い違い (関数の先頭の区切りで、両方が命令の先頭と見る所での長さ) */
	X_BOTH,
	X_LENDIFF,
	X_X86ONLY,    /* x86dec だけが命令の先頭と見る */
	X_XEDONLY,
	NCNT
};
static const char *cname[NCNT] = {
	"g_all", "g_a", "g_a_xedok", "g_a_tab", "g_a_reach", "g_b", "g_b_tab", "g_b_xedgs", "g_cgs", "g_cgs_tab", "g_cgs_real", "g_cgs_real_reach",
	"g_cgs_nomem", "g_cgs_xeddis", "g_cgs_dup", "g_none", "g_none_tab", "g_none_xedgs", "g_xedonly", "g_xedonly_tab",
	"y_all", "y_a", "y_a_xedok", "y_a_tab", "y_rej", "y_rej_tab", "y_rej_xedok", "y_b", "y_b_tab", "y_b_xedsys",
	"y_none", "y_none_xedsys", "y_skipped", "t_bytes", "t_tables", "d_bytes", "d_covered", "d_tab_out", "h_t_tab", "h_t_notab", "h_not_tab",
	"x_both", "x_lendiff", "x86_only", "xed_only"};
static unsigned long long cnt[2][NCNT];

/* --- XED --- */

#define XI_GSMEM 1   /* %gs のメモリを読むか書く */
#define XI_SYSCALL 2 /* syscall */

static char xed_iclass_buf[64];

/* p[0..n) の先頭の命令。長さ (できなければ -1)。info に XI_* */
static int xed_one(const uint8_t *p, size_t n, int *info, const char **iclass)
{
	xed_decoded_inst_t x;
	xed_decoded_inst_zero(&x);
	xed_decoded_inst_set_mode(&x, XED_MACHINE_MODE_LONG_64, XED_ADDRESS_WIDTH_64b);
	if (xed_decode(&x, p, (unsigned)(n > 15 ? 15 : n)) != XED_ERROR_NONE)
		return -1;
	int fl = 0;
	unsigned nm = xed_decoded_inst_number_of_memory_operands(&x);
	for (unsigned i = 0; i < nm; i++)
		if (xed_decoded_inst_get_seg_reg(&x, i) == XED_REG_GS &&
		    (xed_decoded_inst_mem_read(&x, i) || xed_decoded_inst_mem_written(&x, i)))
			fl |= XI_GSMEM;
	xed_iclass_enum_t ic = xed_decoded_inst_get_iclass(&x);
	const char *icn = xed_iclass_enum_t2str(ic);
	if (!strncmp(icn, "NOP", 3) || !strncmp(icn, "PREFETCH", 8))
		fl &= ~XI_GSMEM; /* メモリを読まない (プリフェッチはフォルトしない) */
	if (ic == XED_ICLASS_SYSCALL)
		fl |= XI_SYSCALL;
	*info = fl;
	if (iclass) {
		snprintf(xed_iclass_buf, sizeof xed_iclass_buf, "%s", xed_iclass_enum_t2str(ic));
		*iclass = xed_iclass_buf;
	}
	return (int)xed_decoded_inst_get_length(&x);
}

static int is_prefix(uint8_t b)
{
	return b == 0x66 || b == 0x67 || b == 0xf0 || b == 0xf2 || b == 0xf3 || b == 0x2e || b == 0x36 || b == 0x3e ||
	       b == 0x26 || b == 0x64 || b == 0x65;
}

/* 区切りごとに x86_sweep と同じ規則 (命令の境の 00 00 から 0 を飛ばす、デコードできなければ 1 バイト進む) でたどる */
static void sweep_len(const uint8_t *p, size_t n, const uint32_t *cut, size_t ncut, uint8_t *len, int xed, uint8_t *info)
{
	for (size_t k = 0; k < ncut; k++) {
		size_t i = cut[k], e = k + 1 < ncut ? cut[k + 1] : n;
		while (i < e) {
			if (p[i] == 0 && i + 1 < e && p[i + 1] == 0) {
				while (i < e && p[i] == 0)
					i++;
				continue;
			}
			int l, fl = 0;
			if (xed) {
				l = xed_one(p + i, e - i, &fl, NULL);
			} else {
				l = x86_insn_decode(p + i, e - i, &fl);
				fl = 0;
			}
			if (l <= 0) {
				i++;
				continue;
			}
			len[i] = (uint8_t)l;
			if (info)
				info[i] = (uint8_t)fl;
			i += (size_t)l;
		}
	}
}

/* o を含む命令の先頭 (len の表で)。無ければ -1 */
static long containing(const uint8_t *len, size_t o)
{
	for (size_t k = 0; k < 15 && k <= o; k++)
		if (len[o - k] > k)
			return (long)(o - k);
	return -1;
}

static int in_prefix(const uint8_t *p, size_t start, size_t o)
{
	for (size_t i = start; i < o; i++)
		if (!is_prefix(p[i]))
			return 0;
	return is_prefix(p[o]);
}

/* 制御の移り方 (x86dec で長さ l の命令 p[i..)) */
#define CF_NEXT 0 /* 次へ */
#define CF_STOP 1 /* ret、間接の jmp、ud2、hlt、int3 */
#define CF_JMP 2  /* 直接の jmp (行き先だけ) */
#define CF_JCC 3  /* 条件分岐 (行き先と次) */
static int cf_kind(const uint8_t *p, size_t i, int l)
{
	size_t j = i, e = i + (size_t)l;
	while (j < e && is_prefix(p[j]))
		j++;
	if (j < e && (p[j] & 0xf0) == 0x40)
		j++;
	if (j >= e)
		return CF_NEXT;
	uint8_t op = p[j];
	if (op == 0xc3 || op == 0xc2 || op == 0xcb || op == 0xca || op == 0xcf || op == 0xf4 || op == 0xcc)
		return CF_STOP;
	if (op == 0xe9 || op == 0xeb)
		return CF_JMP;
	if ((op >= 0x70 && op <= 0x7f) || (op >= 0xe0 && op <= 0xe3))
		return CF_JCC;
	if (op == 0x0f && j + 1 < e) {
		if (p[j + 1] >= 0x80 && p[j + 1] <= 0x8f)
			return CF_JCC;
		if (p[j + 1] == 0x0b)
			return CF_STOP;
	}
	if (op == 0xff && j + 1 < e && (((p[j + 1] >> 3) & 7) == 4 || ((p[j + 1] >> 3) & 7) == 5))
		return CF_STOP;
	return CF_NEXT;
}

/*
 * 関数の先頭の区切りごとに調べる:
 * - jump table: x86dec でたどり、間接の jmp (ff /4) があれば、lea disp32(%rip),R の行き先 t (区切りの中で、lea より後ろ、
 *   4 バイト境界) から int32 の項 e を読み、t + e が区切りの中で表の外を指す間を表とする (clang の x86_64 の jump table は
 *   表の先頭からの相対の int32)。2 項以上
 * - 届く命令: 関数の先頭と表の項の行き先から、x86dec で制御の流れをたどって届く命令の先頭 (reach)。届かないのは
 *   データか、分岐では届かないコード (例外の landing pad など)
 */
static void find_tables(const uint8_t *p, size_t n, uint64_t va, const uint32_t *fr, size_t nfr, uint8_t *tab,
			uint8_t *reach, int g)
{
	size_t *wl = NULL, nwl = 0, cwl = 0, *tg = NULL, ntg = 0, ctg = 0;
	for (size_t k = 0; k < nfr; k++) {
		size_t a = fr[k], b = k + 1 < nfr ? fr[k + 1] : n;
		ntg = 0; /* lea の行き先 (大きな関数では 64 個を超える) */
		int ijmp = 0;
		nwl = 0;
		wl = grow(wl, &cwl, 1, sizeof *wl);
		wl[nwl++] = a;
		size_t i = a;
		while (i < b) {
			if (p[i] == 0 && i + 1 < b && p[i + 1] == 0) {
				while (i < b && p[i] == 0)
					i++;
				continue;
			}
			int fl;
			int l = x86_insn_decode(p + i, b - i, &fl);
			if (l <= 0) {
				i++;
				continue;
			}
			size_t j = i;
			if ((p[j] & 0xf0) == 0x40)
				j++;
			if (j + 1 < i + (size_t)l && p[j] == 0xff && ((p[j + 1] >> 3) & 7) == 4)
				ijmp = 1;
			if (j + 6 <= i + (size_t)l && p[j] == 0x8d && (p[j + 1] & 0xc7) == 0x05) {
				int32_t d;
				memcpy(&d, p + j + 2, 4);
				int64_t t = (int64_t)(i + (size_t)l) + d;
				if (t > (int64_t)i && t < (int64_t)b && ((va + (uint64_t)t) & 3) == 0) {
					tg = grow(tg, &ctg, ntg + 1, sizeof *tg);
					tg[ntg++] = (size_t)t;
				}
			}
			i += (size_t)l;
		}
		for (size_t q = 0; ijmp && q < ntg; q++) {
			size_t t = tg[q], m = 0;
			while (t + 4 * (m + 1) <= b) {
				int32_t e;
				memcpy(&e, p + t + 4 * m, 4);
				int64_t dst = (int64_t)t + e;
				if (dst < (int64_t)a || dst >= (int64_t)b || (dst >= (int64_t)t && dst < (int64_t)(t + 4 * (m + 1))))
					break;
				m++;
			}
			if (m >= 2) {
				cnt[g][T_TABLES]++;
				for (size_t z = t; z < t + 4 * m; z++) {
					tab[z] = 1;
					if ((z - t) % 4 == 0) {
						int32_t e;
						memcpy(&e, p + z, 4);
						wl = grow(wl, &cwl, nwl + 1, sizeof *wl);
						wl[nwl++] = (size_t)((int64_t)t + e);
					}
				}
			}
		}
		/* 届く命令をたどる */
		while (nwl) {
			size_t i = wl[--nwl];
			while (i >= a && i < b && !reach[i] && !tab[i]) {
				int fl;
				int l = x86_insn_decode(p + i, b - i, &fl);
				if (l <= 0)
					break;
				reach[i] = 1;
				int cf = cf_kind(p, i, l);
				if (cf == CF_JMP || cf == CF_JCC) {
					int64_t rel = 0;
					if (fl & X86_F_REL8)
						rel = (int8_t)p[i + (size_t)l - 1];
					else if (fl & X86_F_REL32) {
						int32_t r;
						memcpy(&r, p + i + (size_t)l - 4, 4);
						rel = r;
					}
					int64_t t = (int64_t)i + l + rel;
					if ((fl & (X86_F_REL8 | X86_F_REL32)) && t >= (int64_t)a && t < (int64_t)b) {
						wl = grow(wl, &cwl, nwl + 1, sizeof *wl);
						wl[nwl++] = (size_t)t;
					}
				}
				if (cf == CF_STOP || cf == CF_JMP)
					break;
				i += (size_t)l;
			}
		}
	}
	free(wl);
	free(tg);
}

static void hex(FILE *o, const uint8_t *p, size_t n)
{
	for (size_t i = 0; i < n; i++)
		fprintf(o, "%02x", p[i]);
}

static void do_section(const struct sect *s, FILE *out)
{
	int g = fdsc[s->file] ? 0 : 1;
	size_t n = (size_t)s->size;
	uint8_t *p = malloc(n + 16), *xl = calloc(n + 16, 1), *dl = calloc(n + 16, 1), *xi = calloc(n + 16, 1),
		*tab = calloc(n + 16, 1), *reach = calloc(n + 16, 1);
	if (!p || !xl || !dl || !xi || !tab || !reach) {
		fprintf(stderr, "メモリが足りない\n");
		exit(2);
	}
	memset(p + n, 0, 16);
	if (pread(ffd[s->file], p, n, (off_t)s->off) != (ssize_t)n) {
		fprintf(stderr, "読めない: %s\n", fpath[s->file]);
		exit(2);
	}
	/* x86dec: 記録の区切りで (hostfs と同じ)。XED と表: 関数の先頭の区切りで */
	sweep_len(p, n, s->cut, s->ncut, dl, 0, NULL);
	sweep_len(p, n, s->fr, s->nfr, xl, 1, xi);
	find_tables(p, n, s->va, s->fr, s->nfr, tab, reach, g);
	for (size_t o = 0; o < n; o++)
		cnt[g][T_BYTES] += tab[o];

	/* LC_DATA_IN_CODE との突き合わせ */
	size_t lo = 0, hi = ndc;
	while (lo < hi) {
		size_t m = (lo + hi) / 2;
		if (dc[m].va < s->va)
			lo = m + 1;
		else
			hi = m;
	}
	if (lo < ndc && dc[lo].va < s->va + n) {
		uint8_t *dm = calloc(n, 1);
		for (size_t k = lo; k < ndc && dc[k].va < s->va + n; k++)
			if (dc[k].kind >= 2 && dc[k].kind <= 5)
				for (uint64_t z = dc[k].va - s->va; z < dc[k].va - s->va + dc[k].len && z < n; z++)
					dm[z] = 1;
		for (size_t o = 0; o < n; o++) {
			cnt[g][D_BYTES] += dm[o];
			cnt[g][D_COVERED] += dm[o] && tab[o];
			cnt[g][D_TAB_OUT] += !dm[o] && tab[o];
		}
		free(dm);
	}

	/* デコーダーの食い違い (関数の先頭の区切りでの x86dec と XED) */
	{
		uint8_t *fl = calloc(n + 16, 1);
		sweep_len(p, n, s->fr, s->nfr, fl, 0, NULL);
		for (size_t o = 0; o < n; o++) {
			if (fl[o] && xl[o]) {
				cnt[g][X_BOTH]++;
				if (fl[o] != xl[o]) {
					cnt[g][X_LENDIFF]++;
					if (!tab[o]) {
						fprintf(out, "XL %d %llu %llu %d %d ", s->file, (unsigned long long)(s->off + o),
							(unsigned long long)(s->va + o), fl[o], xl[o]);
						hex(out, p + o, fl[o] > xl[o] ? fl[o] : xl[o]);
						fputc('\n', out);
					}
				}
			} else if (fl[o]) {
				cnt[g][X_X86ONLY]++;
			} else if (xl[o]) {
				cnt[g][X_XEDONLY]++;
			}
		}
		free(fl);
	}

	for (size_t o = 0; o < n; o++) {
		uint64_t key = ((uint64_t)s->file << 40) | (s->off + o);
		const struct grec *gq = p[o] == 0x65 || is_prefix(p[o]) ? g_any(key) : NULL;
		if (gq) {
			int ht = 0;
			for (const struct grec *q = gq; q >= gr && q->key == key; q--)
				ht |= q->how == 'T';
			for (const struct grec *q = gq; q < gr + ngr && q->key == key; q++)
				ht |= q->how == 'T';
			int tt = 0;
			for (int k = 0; k < gq->len; k++)
				tt |= tab[o + (size_t)k];
			if (ht && tt)
				cnt[g][H_T_TAB]++;
			else if (ht)
				cnt[g][H_T_NOTAB]++;
			else if (tt)
				cnt[g][H_NOT_TAB]++;
		}
		if (p[o] == 0x65) {
			cnt[g][G_ALL]++;
			/* (a) 書き換える命令の接頭辞 */
			const struct grec *site = NULL;
			size_t sstart = 0;
			for (size_t k = 0; k < 15 && k <= o && !site; k++) {
				const struct grec *q = g_site(key - k);
				if (q && q->len > (int)k) {
					site = q;
					sstart = o - k;
				}
			}
			const char *ic = "";
			if (site && in_prefix(p, sstart, o)) {
				cnt[g][G_A]++;
				int fl = 0;
				int xlen = xed_one(p + sstart, n - sstart, &fl, &ic);
				int ok = xl[sstart] == site->len && xlen == site->len && (fl & XI_GSMEM);
				cnt[g][G_A_XEDOK] += ok;
				cnt[g][G_A_TAB] += tab[o];
				cnt[g][G_A_REACH] += reach[sstart];
				{ /* 全部書く (gsreport.py が形ごとに数える) */
					fprintf(out, "A %d %llu %llu %d %c %c %d %d %d %s ", s->file,
						(unsigned long long)(s->off + sstart), (unsigned long long)(s->va + sstart), site->len,
						site->how, site->src, tab[o], xl[sstart] == site->len, reach[sstart], ic);
					hex(out, p + sstart, (size_t)site->len);
					fputc('\n', out);
				}
				continue;
			}
			long st = site ? (long)sstart : containing(dl, o);
			int len = site ? site->len : st >= 0 ? dl[st] : 0;
			if (st >= 0 && !in_prefix(p, (size_t)st, o)) {
				/* (b) 別の命令の中 */
				cnt[g][G_B]++;
				cnt[g][G_B_TAB] += tab[o];
				if (xl[o] && (xi[o] & XI_GSMEM)) {
					cnt[g][G_B_XEDGS]++;
					fprintf(out, "BX %d %llu %llu %d %d %d ", s->file, (unsigned long long)(s->off + o),
						(unsigned long long)(s->va + o), tab[o], reach[o], (int)(o - (size_t)st));
					hex(out, p + st, (size_t)len);
					fputc(' ', out);
					hex(out, p + o, xl[o]);
					fputc('\n', out);
				}
			} else if (st >= 0 && memchr(p + st, 0x65, o - (size_t)st)) {
				cnt[g][G_CGS_DUP]++;
			} else if (st >= 0) {
				/* (c) x86dec は %gs の接頭辞と読むが書き換えない */
				cnt[g][G_CGS]++;
				const struct grec *q = g_any(((uint64_t)s->file << 40) | (s->off + (size_t)st));
				int fl = 0;
				int xlen = xed_one(p + st, n - (size_t)st, &fl, &ic);
				int agree = xl[st] == len && xlen == len;
				const char *cls;
				if (tab[o]) {
					cnt[g][G_CGS_TAB]++;
					cls = "tab";
				} else if (!agree) {
					cnt[g][G_CGS_XEDDIS]++;
					cls = "xeddis";
				} else if (fl & XI_GSMEM) {
					cnt[g][G_CGS_REAL]++;
					cnt[g][G_CGS_REAL_REACH] += reach[st];
					cls = "real";
				} else {
					cnt[g][G_CGS_NOMEM]++;
					cls = "nomem";
				}
				fprintf(out, "U %d %llu %llu %d %c %s %d %d %d %d %s ", s->file, (unsigned long long)(s->off + st),
					(unsigned long long)(s->va + st), len, q ? q->how : '-', cls, reach[st], xl[st], xlen,
					(fl & XI_GSMEM) != 0, xlen > 0 ? ic : "-");
				hex(out, p + st, (size_t)len);
				fputc(' ', out);
				hex(out, p + st + len, 8); /* 後ろの文脈 */
				fputc('\n', out);
			} else {
				cnt[g][G_NONE]++;
				cnt[g][G_NONE_TAB] += tab[o];
				if (xl[o] && (xi[o] & XI_GSMEM) && !tab[o]) {
					cnt[g][G_NONE_XEDGS]++;
				}
				if (!tab[o]) {
					fprintf(out, "N %d %llu %llu %d %d %d ", s->file, (unsigned long long)(s->off + o),
						(unsigned long long)(s->va + o), reach[o], xl[o], (xi[o] & XI_GSMEM) != 0);
					hex(out, p + (o >= 8 ? o - 8 : 0), o >= 8 ? 24 : o + 16);
					fputc('\n', out);
				}
			}
		}
		/* XED だけが見る %gs のメモリの命令 (書き換えたサイトの先頭でないもの) */
		if (xl[o] && (xi[o] & XI_GSMEM) && !g_site(key)) {
			if (tab[o]) {
				cnt[g][G_XEDONLY_TAB]++;
				const char *ic = "";
				int fl;
				xed_one(p + o, n - o, &fl, &ic);
				fprintf(out, "XGT %d %llu %llu %d %s ", s->file, (unsigned long long)(s->off + o),
					(unsigned long long)(s->va + o), xl[o], ic);
				hex(out, p + o, xl[o]);
				fputc('\n', out);
			} else {
				cnt[g][G_XEDONLY]++;
				const char *ic = "";
				int fl;
				xed_one(p + o, n - o, &fl, &ic);
				long st = containing(dl, o);
				fprintf(out, "XG %d %llu %llu %d %s %d %ld %d ", s->file, (unsigned long long)(s->off + o),
					(unsigned long long)(s->va + o), xl[o], ic, reach[o], st < 0 ? -1L : (long)(o - (size_t)st),
					st >= 0 ? dl[st] : 0);
				hex(out, p + o, xl[o]);
				fputc('\n', out);
			}
		}
		if (p[o] == 0x0f && o + 1 < n && p[o + 1] == 0x05) {
			cnt[g][Y_ALL]++;
			const struct yrec *y = y_find(key);
			int xsys = xl[o] == 2 && (xi[o] & XI_SYSCALL);
			const char *cls = NULL;
			if (y && y->take) {
				cnt[g][Y_A]++;
				cnt[g][Y_A_XEDOK] += xsys;
				cnt[g][Y_A_TAB] += tab[o];
				if (!xsys || tab[o])
					cls = "a";
			} else if (y && y->dec) {
				cnt[g][Y_REJ]++;
				cnt[g][Y_REJ_TAB] += tab[o];
				cnt[g][Y_REJ_XEDOK] += xsys;
				cls = "rej";
			} else {
				long st = containing(dl, o);
				if (st >= 0 && (size_t)st != o) {
					int pre = in_prefix(p, (size_t)st, o - 1) && st < (long)o;
					if (pre && dl[st] == o - (size_t)st + 2) {
						cnt[g][Y_SKIPPED]++;
						cls = "skipped";
					} else {
						cnt[g][Y_B]++;
						cnt[g][Y_B_TAB] += tab[o];
						if (xsys) {
							cnt[g][Y_B_XEDSYS]++;
							cls = "b-xedsys";
						}
					}
				} else {
					cnt[g][Y_NONE]++;
					if (xsys) {
						cnt[g][Y_NONE_XEDSYS]++;
						cls = "none-xedsys";
					}
				}
			}
			if (cls) {
				fprintf(out, "Y %d %llu %llu %s %d %d %d ", s->file, (unsigned long long)(s->off + o),
					(unsigned long long)(s->va + o), cls, tab[o], xsys, reach[o]);
				hex(out, p + (o >= 16 ? o - 16 : 0), o >= 16 ? 18 : o + 2);
				fputc('\n', out);
			}
		}
	}
	free(p);
	free(xl);
	free(dl);
	free(xi);
	free(tab);
	free(reach);
}

int main(int argc, char **argv)
{
	const char *dump = NULL, *fr = NULL, *root = ".", *dice = NULL;
	int jobs = 8;
	for (int i = 1; i < argc; i++) {
		if (!strncmp(argv[i], "--dump=", 7))
			dump = argv[i] + 7;
		else if (!strncmp(argv[i], "--fr=", 5))
			fr = argv[i] + 5;
		else if (!strncmp(argv[i], "--root=", 7))
			root = argv[i] + 7;
		else if (!strncmp(argv[i], "--dice=", 7))
			dice = argv[i] + 7;
		else if (!strncmp(argv[i], "--jobs=", 7))
			jobs = atoi(argv[i] + 7);
	}
	if (!dump || !fr) {
		fprintf(stderr, "使い方: gsaudit --dump=記録 --fr=記録(関数の先頭の区切り) [--root=] [--dice=] [--jobs=]\n");
		return 2;
	}
	xed_tables_init();
	load_dump(dump, root, 0);
	load_dump(fr, root, 1);
	qsort(gr, ngr, sizeof *gr, cmp_g);
	qsort(yr, nyr, sizeof *yr, cmp_y);
	if (dice) {
		FILE *d = fopen(dice, "r");
		unsigned long long va;
		unsigned l, k;
		while (d && fscanf(d, "%llu %u %u", &va, &l, &k) == 3) {
			dc = grow(dc, &cdc, ndc + 1, sizeof *dc);
			dc[ndc++] = (struct dice){va, l, k};
		}
		if (d)
			fclose(d);
		qsort(dc, ndc, sizeof *dc, cmp_d);
	}
	for (int f = 0; f < MAXF; f++)
		if (fpath[f]) {
			ffd[f] = open(fpath[f], O_RDONLY);
			if (ffd[f] < 0) {
				perror(fpath[f]);
				return 2;
			}
		}
	fprintf(stderr, "セクション %zu 個、%%gs の判断 %zu 個、0F 05 %zu 個、DATA_IN_CODE %zu 個\n", nsec, ngr, nyr, ndc);
	/* jobs 個のプロセスに分け、それぞれ一時のファイルに書いてから順につなぐ */
	char tmpl[64];
	snprintf(tmpl, sizeof tmpl, "/tmp/gsaudit.%d", (int)getpid());
	for (int w = 0; w < jobs; w++) {
		if (fork() == 0) {
			char path[96];
			snprintf(path, sizeof path, "%s.%d", tmpl, w);
			FILE *o = fopen(path, "w");
			for (size_t s = (size_t)w; s < nsec; s += (size_t)jobs)
				do_section(&sec[s], o);
			for (int g = 0; g < 2; g++)
				for (int c = 0; c < NCNT; c++)
					fprintf(o, "C %s %s %llu\n", g ? "dyld" : "dsc", cname[c], cnt[g][c]);
			fclose(o);
			_exit(0);
		}
	}
	int stt, bad = 0;
	while (wait(&stt) > 0)
		bad |= !WIFEXITED(stt) || WEXITSTATUS(stt);
	for (int w = 0; w < jobs; w++) {
		char path[96], buf[65536];
		snprintf(path, sizeof path, "%s.%d", tmpl, w);
		FILE *i = fopen(path, "r");
		size_t k;
		while (i && (k = fread(buf, 1, sizeof buf, i)) > 0)
			fwrite(buf, 1, k, stdout);
		if (i)
			fclose(i);
		unlink(path);
	}
	return bad;
}
