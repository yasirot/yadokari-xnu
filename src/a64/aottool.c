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
#include "tbfix.h"
#include "aot_file.h"
#include <stdio.h>
#include <stdlib.h>
#include <x86intrin.h>

struct range {
	u64 va, size;
	const u8 *p; /* 読み込んだ中身 */
};
static struct range maps[256], code[4096];
static u8 mapx[256]; /* maps が実行できるか (共有キャッシュの時だけ) */
static int nmaps, ncode, bench;
static const char *dsc_out; /* build-dsc / build-dmap: 置き場のディレクトリ */
static int dmap_mode;       /* 1: build-dmap (direct map 用の .dmaot を作る) */
static char dsc_path[1024], dsc_tmp[1040], dsc_vdir[MAX_PATH];
static int save(void)
{
	return dmap_mode ? a64_dmap_save() : dsc_out ? a64_dsc_save() : a64_aot_save(~0ull);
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

/*
 * 呼び出しと戻りの所のフラグ (jit.h の a64_jit_flagq。共有キャッシュの分を作る時だけ。2026-12-19)。ライブラリ 1 つ (code[] の全部) の中の BL を全部調べる:
 * - N(S): BL の所 S でフラグが要る = 呼ばれる先 T が、フラグを書く前に読むか、書かずに戻って、戻った後 (S + 4 から) で読まれる (A(S))
 * - R(r): RET の所 r でフラグが要る = r に着く関数を呼ぶ S のどれかで A(S)
 * 中の BL は N、RET は R を使うので、どれも 0 から始めて変わらなくなるまで繰り返す (増えるだけ)。分からない所 (switch の表の BR、ライブラリの外、
 * 調べる数の限り) は「要る」。ほかのライブラリへの呼び出し (スタブ)、BLR、x16 / x17 への BR (尾の呼び出し) は、呼び出しの決まり (フラグは呼び出しを
 * またがない) に従って「要らない」: コンパイラがフラグを受け渡す括り出した関数は、同じライブラリの中から BL で呼ぶものだけ。
 * BRK / UDF は止まるだけなので道の終わり、SVC は素通り (ydkproc は C のほかを変えない)。R は、呼ばれる関数の範囲 (LC_FUNCTION_STARTS) と、
 * そこから直に飛ぶ先の関数の範囲の RET を全部 (fl_func_rets)。数 (共有キャッシュの小さな組、54 万の BL): 呼ぶ所で要る 8%、戻った後で読む 10%
 */
static u8 *fl_n, *fl_r, *fl_a, *fl_bl; /* ワードごとのビット: N、R、A (調べた A)、BL の所 */
static u64 fl_lo, fl_hi;
static struct range stubs[64];
static int nstubs, noflag; /* noflag: --noflag で調べない (比べる時) */
static u64 fl_stat[8];
#define FLB(m, pc) ((m)[((pc) - fl_lo) / 32] >> (((pc) - fl_lo) / 4 & 7) & 1)
#define FLSET(m, pc) ((m)[((pc) - fl_lo) / 32] |= (u8)(1u << (((pc) - fl_lo) / 4 & 7)))
static int fl_insn(u64 pc, u32 *i)
{
	const u8 *p = in_code(pc) ? at(pc, 4) : NULL;
	if (!p)
		return 0;
	memcpy(i, p, 4);
	return 1;
}
static int is_stub(u64 pc)
{
	for (int k = 0; k < nstubs; k++)
		if (pc - stubs[k].va < stubs[k].size)
			return 1;
	return 0;
}
#define fl_use jit_fl_class
#define BITS(v, hi, lo) (((v) >> (lo)) & ((1u << ((hi) - (lo) + 1)) - 1))
#define BIT(v, n) (((v) >> (n)) & 1u)
enum { W_READ = 1, W_PASS = 2 };
/* x30 への RET (retaa、retab も)。ほかのレジスタへの ret (libunwind の `ret x16` など) は関数の戻りではなく、ただの間接の飛び先: flag は「要る」 */
static int is_ret30(u32 i)
{
	return ((i & 0xfffffc1f) == 0xd65f0000 && BITS(i, 9, 5) == 30) || i == 0xd65f0bff || i == 0xd65f0fff;
}
/*
 * pc から先を全部の道でたどる。mode 0 (A): 読む所か、R の立った RET に着けば W_READ。mode 1 (入口): 読む所で W_READ、書かずに RET に着けば W_PASS。
 * mode 2 (戻る所を集める): フラグは見ずに、着く RET に fn を呼ぶ
 */
static int fl_walk(u64 pc, int mode, void (*fn)(u64 r))
{
	enum { STACK = 256, HS = 1 << 15 };
	const int budget = mode == 2 ? 16384 : 512;
	static u64 st[STACK], seen[HS], gen[HS], cur; /* cur: 調べるたびに 1 足す (64 ビットなので一周しない) */
	int ns = 0, nseen = 0, out = 0;
	cur++;
	st[ns++] = pc;
	while (ns) {
		u64 p = st[--ns];
		for (;;) {
			u32 h = (u32)((p >> 2) * 0x9e3779b1u) >> 17;
			while (gen[h] == cur && seen[h] != p)
				h = (h + 1) & (HS - 1);
			if (gen[h] == cur)
				break; /* もう見た */
			u32 i;
			if (nseen == budget || !fl_insn(p, &i)) {
				if (mode == 2)
					fl_stat[5]++; /* 戻る所を全部は集められなかった */
				return out | W_READ; /* 分からない: 要るとみなす */
			}
			gen[h] = cur, seen[h] = p, nseen++;
			if ((i & 0xffe0001f) == 0xd4200000 || !(i >> 16))
				break; /* BRK、UDF: 止まるだけ (戻らない関数を呼んだ後に置く)。フラグは関係ない */
			if ((i & 0xffe0001f) == 0xd4000001) { /* SVC: ydkproc は C のほかのフラグを変えずに返す (a64run.c)。素通りとして続けて見る */
				p += 4;
				continue;
			}
			const int c = mode == 2 ? 0 : fl_use(i);
			if (c & 1)
				return out | W_READ;
			if (c & 2)
				break;
			if ((i & 0xfc000000) == 0x14000000) { /* B */
				p += (u64)((i64)((u64)i << 38) >> 36);
				continue;
			}
			if ((i & 0xff000010) == 0x54000000 || (i & 0x7c000000) == 0x34000000) { /* B.cond、CBZ、TBZ など: 両方へ */
				if (ns == STACK)
					return out | W_READ;
				const unsigned lo = (i & 0x7e000000) == 0x36000000 ? 14 : 19;
				st[ns++] = p + (u64)((i64)((u64)(i >> 5) << (64 - lo)) >> (64 - lo) << 2);
				p += 4;
				continue;
			}
			if ((i & 0xfc000000) == 0x94000000) { /* BL: 中の呼び出し。スタブ (他ライブラリ) は ABI でフラグが壊れる */
				const u64 t = p + (u64)((i64)((u64)i << 38) >> 36);
				if (mode != 2 && (!in_code(t) || is_stub(t)))
					break;
				if (mode != 2 && FLB(fl_n, p))
					return out | W_READ;
				p += 4;
				continue;
			}
			if (i >> 25 == 0x6b) {
				const unsigned op = BITS(i, 22, 21);
				if (op == 1 && !BIT(i, 23)) { /* BLR: 呼び出しの決まり (AAPCS64) で、フラグは渡らず破壊される */
					if (mode != 2)
						break;
					p += 4;
					continue;
				}
				if (op == 2 && !BIT(i, 23) && is_ret30(i)) { /* RET */
					if (mode == 2)
						fn(p);
					else if (mode == 1)
						out |= W_PASS;
					else if (p >= fl_lo && p < fl_hi && FLB(fl_r, p))
						return out | W_READ;
					break;
				}
				if (mode == 2)
					break; /* BR: 行き先が分からない */
				if (op == 0 && BITS(i, 9, 5) >= 16 && BITS(i, 9, 5) <= 17 && BIT(i, 11))
					break; /* x16 / x17 への署名付きの BR (braa、braaz など) は、ほかの関数への尾の呼び出し: 呼び出しの決まりで、フラグは渡らない。署名の無い br は switch の表かもしれないので「要る」 (共有キャッシュの小さな組で 0 件) */
				return out | W_READ; /* switch の表など */
			}
			if (BITS(i, 28, 27) == 0 || i >> 24 == 0xd4)
				return out | W_READ; /* 割り当てのない形、hvc など */
			p += 4;
		}
	}
	return out;
}
static void fl_mark_ret(u64 r)
{
	if (r >= fl_lo && r < fl_hi && !FLB(fl_r, r)) {
		FLSET(fl_r, r);
		fl_stat[7] = 1; /* 変わった */
	}
}
/* 関数の頭 (LC_FUNCTION_STARTS。add_macho が読む。小さい順) */
static u64 *fstarts;
static size_t nfs, capfs;
static int fs_cmp(const void *a, const void *b)
{
	u64 x = *(const u64 *)a, y = *(const u64 *)b;
	return x < y ? -1 : x > y;
}
/* pc を含む関数の範囲 [*s, *e)。関数の頭が無ければ 0 */
static int fl_func(u64 pc, u64 *s, u64 *e)
{
	size_t lo_ = 0, hi_ = nfs;
	while (lo_ < hi_) {
		size_t m = (lo_ + hi_) / 2;
		if (fstarts[m] <= pc)
			lo_ = m + 1;
		else
			hi_ = m;
	}
	if (!lo_)
		return 0;
	*s = fstarts[lo_ - 1];
	*e = lo_ < nfs ? fstarts[lo_] : *s + 4;
	if (lo_ == nfs) /* 最後の関数: そのコードの範囲の終わりまで */
		for (int k = 0; k < ncode; k++)
			if (*s - code[k].va < code[k].size)
				*e = code[k].va + code[k].size;
	return 1;
}
/*
 * 関数 t (呼ばれる入口) から呼び元へ戻る RET を全部「要る」に: t を含む関数の範囲の RET と、そこから直に飛ぶ (B、B.cond など) ほかの関数の範囲の
 * RET (尾の呼び出し、まとめた後始末)。道をたどらないのは、switch の表 (BR) の行き先も関数の範囲の中にあるから。x16 / x17 への BR はほかの関数への
 * 尾の呼び出しで、呼び出しの決まりに従う。関数の頭が分からなければ、ライブラリの RET を全部
 */
static void fl_func_rets(u64 t)
{
	/* 見た関数は、関数の頭の番号ごとの印 (呼ぶたびに gen を 1 足す)。たどる数の限りは、ライブラリの関数の数まで */
	static u64 *todo, gen;
	static u64 *fgen;
	static size_t cap;
	if (cap < nfs + 1) {
		cap = nfs + 1;
		todo = realloc(todo, cap * sizeof *todo);
		fgen = realloc(fgen, cap * sizeof *fgen);
		memset(fgen, 0, cap * sizeof *fgen);
	}
	gen++;
	size_t nt = 0;
	todo[nt++] = t;
	while (nt) {
		u64 s, e, pc = todo[--nt];
		if (!fl_func(pc, &s, &e) || e - s > (1u << 20)) {
			fl_stat[5]++;
			for (int k = 0; k < ncode; k++)
				for (u64 p = code[k].va; p + 4 <= code[k].va + code[k].size; p += 4) {
					u32 i;
					memcpy(&i, code[k].p + (p - code[k].va), 4);
					if (i >> 25 == 0x6b && !BIT(i, 23) && BITS(i, 22, 21) == 2)
						fl_mark_ret(p);
				}
			return;
		}
		size_t lo_ = 0, hi_ = nfs; /* s の番号 */
		while (lo_ < hi_) {
			size_t m = (lo_ + hi_) / 2;
			if (fstarts[m] < s)
				lo_ = m + 1;
			else
				hi_ = m;
		}
		if (fgen[lo_] == gen)
			continue;
		fgen[lo_] = gen;
		u32 last = 0;
		for (u64 p = s; p < e; p += 4) {
			u32 i;
			if (!fl_insn(p, &i))
				continue;
			last = i;
			if (i >> 25 == 0x6b && !BIT(i, 23) && BITS(i, 22, 21) == 2)
				fl_mark_ret(p);
			u64 to = 0;
			if ((i & 0xfc000000) == 0x14000000)
				to = p + (u64)((i64)((u64)i << 38) >> 36);
			else if ((i & 0xff000010) == 0x54000000 || (i & 0x7c000000) == 0x34000000) {
				const unsigned lo2 = (i & 0x7e000000) == 0x36000000 ? 14 : 19;
				to = p + (u64)((i64)((u64)(i >> 5) << (64 - lo2)) >> (64 - lo2) << 2);
			}
			if (to && (to < s || to >= e) && in_code(to) && !is_stub(to) && nt < cap)
				todo[nt++] = to;
		}
		/* 終わりの命令が流れを切らなければ (B、BR、RET、BRK / UDF のほか)、次の関数へ落ちて続く: その範囲も */
		const int stops = (last & 0xfc000000) == 0x14000000 || (last >> 25 == 0x6b && BITS(last, 22, 21) != 1) || (last & 0xffe0001f) == 0xd4200000 || !(last >> 16);
		if (!stops && in_code(e) && !is_stub(e) && nt < cap)
			todo[nt++] = e;
	}
}
static int fl_query(uint64_t pc, uint32_t i)
{
	if (pc < fl_lo || pc >= fl_hi || !fl_n)
		return -1;
	if (i == 0)
		return (fl_walk(pc, 0, NULL) & W_READ) != 0; /* ページ跨ぎ・深さ超過時の live_at 問い合わせ (2026-12-20) */
	if ((i & 0xfc000000) == 0x94000000)
		return FLB(fl_n, pc);
	if (i >> 25 == 0x6b && !BIT(i, 23)) {
		const unsigned op = BITS(i, 22, 21);
		if (op == 1)
			return 0;
		if (op == 2)
			return is_ret30(i) ? FLB(fl_r, pc) : -1;
		if (op == 0 && BITS(i, 9, 5) >= 16 && BITS(i, 9, 5) <= 17 && BIT(i, 11))
			return 0; /* ほかの関数への署名付きの尾の呼び出し (fl_walk と同じ) */
	}
	return -1;
}
/* code[] (ライブラリ 1 つ) の BL を全部調べて N と R を決める */
static void fl_analyze(void)
{
	size_t bytes = (size_t)((fl_hi - fl_lo) / 32 + 8);
	u8 *m = VirtualAlloc(NULL, 4 * bytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
	if (!m) {
		fl_n = NULL;
		return;
	}
	fl_n = m, fl_r = m + bytes, fl_a = m + 2 * bytes, fl_bl = m + 3 * bytes;
	u64 nbl = 0;
	for (int k = 0; k < ncode; k++)
		for (u64 p = code[k].va; p + 4 <= code[k].va + code[k].size; p += 4) {
			u32 i;
			memcpy(&i, code[k].p + (p - code[k].va), 4);
			if ((i & 0xfc000000) == 0x94000000)
				FLSET(fl_bl, p), nbl++;
		}
	int iter = 0;
	do {
		fl_stat[7] = 0;
		for (int k = 0; k < ncode; k++)
			for (u64 p = code[k].va; p + 4 <= code[k].va + code[k].size; p += 4) {
				if (!FLB(fl_bl, p))
					continue;
				u32 i;
				memcpy(&i, code[k].p + (p - code[k].va), 4);
				const u64 t = p + (u64)((i64)((u64)i << 38) >> 36);
				if (!in_code(t) || is_stub(t))
					continue; /* ほかのライブラリ (スタブ): 呼び出しの決まりに従う */
				const int a = (fl_walk(p + 4, 0, NULL) & W_READ) != 0;
				if (a && !FLB(fl_a, p)) {
					FLSET(fl_a, p);
					fl_func_rets(t);
					fl_stat[7] = 1;
				}
				if (!FLB(fl_n, p)) {
					const int e = fl_walk(t, 1, NULL);
					if ((e & W_READ) || ((e & W_PASS) && a)) {
						FLSET(fl_n, p);
						fl_stat[7] = 1;
					}
				}
			}
		iter++;
	} while (fl_stat[7] && iter < 64);
	if (fl_stat[7]) { /* 変わらなくなる前に打ち切った: 答えが「要る」に足りないかもしれないので、このライブラリは全部「要る」に */
		memset(fl_n, 0xff, bytes);
		memset(fl_r, 0xff, bytes);
		fl_stat[6]++;
	}
	u64 nn = 0, na = 0, nr = 0;
	for (size_t b = 0; b < bytes; b++)
		nn += (u64)__builtin_popcount(fl_n[b]), na += (u64)__builtin_popcount(fl_a[b]), nr += (u64)__builtin_popcount(fl_r[b]);
	fl_stat[0] += nbl, fl_stat[1] += nn, fl_stat[2] += na, fl_stat[3] += nr, fl_stat[4] += (u64)iter;
}
static u8 *bits, *calls; /* calls: そのうち、BL の先 (呼ばれる入口。jit.h の a64_jit_cut のビット 1)。共有キャッシュの分のファイルを作る時だけ付ける */
static u64 lo, hi;
static int overlap;
/* direct map 用の全体スキャン表 (共有キャッシュの全コードページ分。TBFIX の 5 コードページは 0xffffffffu で除外) */
static u64 dm_base;
static u32 dm_npages, dm_ndense;
static u32 *dm_dense;
static u8 *dm_bits, *dm_calls, *dm_ext, *dm_done;
static int dm_in_code(u64 pc)
{
	if (pc < dm_base || (pc & 3))
		return 0;
	u64 pg = (pc - dm_base) >> 12;
	if (pg >= dm_npages)
		return 0;
	u32 d = dm_dense[pg];
	return d >= 1 && d <= dm_ndense;
}
static void dm_mark(u64 pc, int call)
{
	if (!dm_in_code(pc))
		return;
	u32 d = dm_dense[(pc - dm_base) >> 12] - 1;
	u32 w = (u32)((pc >> 2) & 1023);
	dm_bits[(size_t)d * 128 + (w >> 3)] |= (u8)(1u << (w & 7));
	if (call & 1)
		dm_calls[(size_t)d * 128 + (w >> 3)] |= (u8)(1u << (w & 7));
	if ((call & 2) && dm_ext)
		dm_ext[(size_t)d * 128 + (w >> 3)] |= (u8)(1u << (w & 7));
}
static int dm_cut(uint64_t pc)
{
	if (!dm_in_code(pc))
		return 0;
	u32 d = dm_dense[(pc - dm_base) >> 12] - 1;
	u32 w = (u32)((pc >> 2) & 1023);
	int b = dm_bits[(size_t)d * 128 + (w >> 3)] >> (w & 7) & 1;
	int c = dm_calls[(size_t)d * 128 + (w >> 3)] >> (w & 7) & 1;
	int e = dm_ext ? (dm_ext[(size_t)d * 128 + (w >> 3)] >> (w & 7) & 1) : 0;
	return b | (c << 1) | (e << 2);
}
static int dm_canlink(uint64_t pc)
{
	return (dm_cut(pc) & 1) != 0;
}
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
	if (dmap_mode) {
		a64_jit_cut = dm_cut;
		a64_jit_cut_ext = dm_ext != NULL;
		a64_jit_canlink = dm_canlink;
	} else {
		size_t words = (size_t)((hi - lo) / 4 + 1024);
		bits = VirtualAlloc(NULL, 2 * (words / 8 + 8), MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
		if (!bits)
			return;
		calls = bits + words / 8 + 8;
		a64_jit_cut = overlap ? NULL : cut_at;
		for (int k = 0; k < ncode; k++)
			a64_jit_scan(code[k].p, code[k].va, code[k].size, mark, in_code);
	}
	if (dsc_out && !noflag) { /* 共有キャッシュの分だけ: 呼び出しと戻りの所のフラグを、ライブラリの中を調べて決める */
		fl_lo = lo, fl_hi = hi + 4;
		fl_analyze();
		if (fl_n)
			a64_jit_flagq = fl_query;
	}
	u64 last = ~0ull, t0 = __rdtsc();
	int batch = 0;
	static _Alignas(64) u8 page[4096];
	for (int k = 0; k < ncode; k++)
		for (u64 pb = code[k].va & ~0xfffull; pb < code[k].va + code[k].size; pb += 4096) {
			if (pb == last)
				continue;
			last = pb;
			if (dmap_mode) {
				if (!dm_in_code(pb))
					continue;
				u32 d = dm_dense[(pb - dm_base) >> 12] - 1;
				if (dm_done[d >> 3] >> (d & 7) & 1)
					continue;
				dm_done[d >> 3] |= (u8)(1u << (d & 7));
			}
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
			if (!dmap_mode)
				a64_aot_load(pg, page);
			bench_tsc += __rdtsc() - t1;
			bench_pages++;
			for (u32 w = 0; !bench && w < 1024; w++) {
				u64 pc = pb + 4 * w;
				int is_ent = dmap_mode ? (dm_cut(pc) & 1) : (bits[(pc - lo) / 32] >> ((pc - lo) / 4 & 7) & 1);
				if (is_ent && !jit_has(pc)) {
					const struct jblk *b = jit_translate(pc, (const u32 *)(const void *)page);
					if (b && stat)
						st_block(b, page);
					if (b && dmap_mode && b->n)
						w += b->n - 1;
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
	a64_jit_cut_ext = 0;
	a64_jit_canlink = NULL;
	a64_jit_flagq = NULL;
	if (fl_n)
		VirtualFree(fl_n, 0, MEM_RELEASE);
	fl_n = NULL;
	if (bits) {
		VirtualFree(bits, 0, MEM_RELEASE);
		bits = NULL;
	}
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
	/* 関数の頭 (共有キャッシュの分の時だけ。__LINKEDIT はキャッシュのビューで at() から引く) */
	nfs = 0;
	{
		u64 text_va = 0, le_va = 0, le_fo = 0;
		u32 fso = 0, fss = 0;
		const u8 *q = lc;
		for (u32 k = 0; k < ncmds; k++) {
			u32 cmd, sz;
			memcpy(&cmd, q, 4);
			memcpy(&sz, q + 4, 4);
			if (cmd == 0x19 && !strncmp((const char *)q + 8, "__TEXT", 16))
				memcpy(&text_va, q + 24, 8);
			if (cmd == 0x19 && !strncmp((const char *)q + 8, "__LINKEDIT", 16))
				memcpy(&le_va, q + 24, 8), memcpy(&le_fo, q + 40, 8);
			if (cmd == 0x26)
				memcpy(&fso, q + 8, 4), memcpy(&fss, q + 12, 4);
			q += sz;
		}
		const u8 *d = fss ? (file && fso + fss <= fsize ? file + fso : (le_va && fso >= le_fo ? at(le_va + (fso - le_fo), fss) : NULL)) : NULL;
		for (u64 a = text_va, j = 0; d && j < fss;) {
			u64 v = 0;
			for (int s = 0; j < fss; s += 7) {
				u8 c = d[j++];
				v |= (u64)(c & 0x7f) << s;
				if (!(c & 0x80))
					break;
			}
			if (!v)
				break;
			a += v;
			if (nfs == capfs) {
				capfs = capfs ? 2 * capfs : 65536;
				fstarts = realloc(fstarts, capfs * sizeof *fstarts);
			}
			fstarts[nfs++] = a;
		}
		qsort(fstarts, nfs, sizeof *fstarts, fs_cmp);
	}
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
					/* スタブ (ほかのライブラリへの呼び出しの中継): 呼び出しとフラグの扱い (fl_analyze) で、行き先をライブラリの外とみなす */
					if (p && nstubs < 64 && (!strncmp((const char *)sec, "__stubs", 16) || !strncmp((const char *)sec, "__auth_stubs", 16)))
						stubs[nstubs++] = (struct range){a, z, p};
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
	nmaps = ncode = nstubs = 0;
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
/*
 * 単体の Mach-O を direct map 形式 (<dir>\<UUID>.dmaot) で事前変換する。dyld は kind 2、ほか (プログラム、ライブラリ、bundle) は kind 3 (aot.c)。
 * 0: 作り始めた (finish は main)、1: もうある (img の時だけ)
 */
static u8 img_uuid[16]; /* 作っている img の UUID と見出しのハッシュ (名前を替えられなかった時に、ほかの a64aot が同じ物を作ったかを見る) */
static u64 img_hash;
static int do_bin_dmap(const char *path, int img)
{
	u64 n = 0, off = 0;
	u8 *f = read_file(path, 0, 0, &n);
	if (!f || n < 32) {
		fprintf(stderr, "読めない: %s\n", path);
		exit(1);
	}
	if (be32(f) == 0xcafebabe) {
		off = 0;
		for (u32 k = 0; k < be32(f + 4) && k < 16; k++)
			if (be32(f + 8 + 20 * k) == 0x0100000c)
				off = be32(f + 8 + 20 * k + 8);
	}
	const u8 *mh = f + off;
	u32 magic, cpu, ncmds;
	memcpy(&magic, mh, 4);
	memcpy(&cpu, mh + 4, 4);
	memcpy(&ncmds, mh + 16, 4);
	if (magic != 0xfeedfacfu || cpu != 0x0100000cu) {
		fprintf(stderr, "arm64 Mach-O でない: %s\n", path);
		exit(1);
	}
	u8 uuid[16] = {0};
	int has_uuid = 0;
	u64 text_va = 0, text_sz = 0, entry_pc = ~0ull;
	const u8 *lc = mh + 32;
	for (u32 k = 0; k < ncmds; k++) {
		u32 cmd, sz;
		memcpy(&cmd, lc, 4);
		memcpy(&sz, lc + 4, 4);
		if (cmd == 0x1bu && sz >= 24)
			memcpy(uuid, lc + 8, 16), has_uuid = 1;
		if (cmd == 0x19u && !strncmp((const char *)lc + 8, "__TEXT", 16))
			memcpy(&text_va, lc + 24, 8), memcpy(&text_sz, lc + 32, 8);
		if (cmd == 0x5u && sz >= 16 + 264) { /* LC_UNIXTHREAD: arm64 thread state の pc (+256) */
			u32 flavor;
			memcpy(&flavor, lc + 8, 4);
			if (flavor == 6)
				memcpy(&entry_pc, lc + 16 + 256, 8);
		}
		lc += sz;
	}
	if (!has_uuid || !text_sz) {
		fprintf(stderr, "LC_UUID または __TEXT が無い: %s\n", path);
		exit(1);
	}
	nmaps = ncode = nstubs = 0;
	if (add_macho(mh, mh, n - off) <= 0) {
		fprintf(stderr, "arm64 のコードが無い: %s\n", path);
		exit(1);
	}
	const u32 npages = (u32)((text_sz + 0xfff) >> 12);
	u32 ftype, scmds;
	memcpy(&ftype, mh + 12, 4);
	memcpy(&scmds, mh + 20, 4);
	const u32 hn = (32 + scmds) & ~7u;
	if (img && (scmds > IMG_HDR_MAX - 32 || hn > n - off)) {
		fprintf(stderr, "この形では作れない (種類 %u、見出し %u): %s\n", ftype, scmds, path);
		exit(1);
	}
	if (img) {
		char d[1100];
		snprintf(d, sizeof d, "%s\\img", dsc_out);
		CreateDirectoryA(d, NULL);
	}
	int pn = snprintf(dsc_path, sizeof dsc_path, "%s\\%s", dsc_out, img ? "img\\" : "");
	for (int k = 0; k < 16; k++)
		pn += snprintf(dsc_path + pn, sizeof dsc_path - (size_t)pn, "%02x", uuid[k]);
	snprintf(dsc_path + pn, sizeof dsc_path - (size_t)pn, ".dmaot");
	if (img) { /* UUID の同じ別の写しを、並んで走る別の a64aot が作っていることがある: 途中の名前は分ける */
		snprintf(dsc_tmp, sizeof dsc_tmp, "%s.%lu.tmp", dsc_path, GetCurrentProcessId());
		memcpy(img_uuid, uuid, 16);
		img_hash = hash64(mh, hn);
	} else {
		snprintf(dsc_tmp, sizeof dsc_tmp, "%s.tmp", dsc_path);
	}
	u64 entry_off = 0, entry_sig = 0;
	if (entry_pc != ~0ull && entry_pc >= text_va) {
		const u8 *ep = at(entry_pc, 8);
		if (ep) {
			entry_off = entry_pc - text_va;
			memcpy(&entry_sig, ep, 8);
		}
	}
	if (img && a64_dmap_same(dsc_path, uuid, hash64(mh, hn))) {
		printf("もうある: %s\n", dsc_path);
		return 1;
	}
	if (!(img ? a64_dmap_create_img(dsc_tmp, uuid, text_va, npages, hn, hash64(mh, hn)) : a64_dmap_create_bin(dsc_tmp, uuid, text_va, npages, entry_off, entry_sig))) {
		fprintf(stderr, "作れない: %s (%lu)\n", dsc_tmp, GetLastError());
		exit(1);
	}
	dm_base = text_va;
	dm_npages = npages;
	dm_ndense = 0;
	dm_dense = VirtualAlloc(NULL, 4ull * dm_npages + 4096, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
	for (int c = 0; c < ncode; c++)
		for (u64 pb = code[c].va & ~0xfffull; pb < code[c].va + code[c].size; pb += 4096) {
			if (pb < dm_base || !at(pb, 4096))
				continue;
			u64 pg = (pb - dm_base) >> 12;
			if (pg < dm_npages && !dm_dense[pg])
				dm_dense[pg] = ++dm_ndense;
		}
	dm_bits = VirtualAlloc(NULL, (size_t)dm_ndense * 128 + 4096, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
	dm_calls = VirtualAlloc(NULL, (size_t)dm_ndense * 128 + 4096, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
	dm_ext = VirtualAlloc(NULL, (size_t)dm_ndense * 128 + 4096, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
	dm_done = VirtualAlloc(NULL, ((size_t)dm_ndense + 7) / 8 + 4096, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
	for (int c = 0; c < ncode; c++)
		a64_jit_scan_ex(code[c].p, code[c].va, code[c].size, dm_mark, dm_in_code);
	/* LC_FUNCTION_STARTS とエントリポイントも全て入口に登録 (間接分岐 / _dyld_start の欠けゼロ) */
	for (size_t i = 0; i < nfs; i++)
		dm_mark(fstarts[i], 3);
	if (entry_pc != ~0ull)
		dm_mark(entry_pc, 3);
	printf("a64dmap-bin: %s (ページ %u、関数先頭 %zu、entry %#llx)\n", path, dm_ndense, nfs, (unsigned long long)entry_pc);
	fflush(stdout);
	run();
	VirtualFree(dm_dense, 0, MEM_RELEASE);
	VirtualFree(dm_bits, 0, MEM_RELEASE);
	VirtualFree(dm_calls, 0, MEM_RELEASE);
	VirtualFree(dm_ext, 0, MEM_RELEASE);
	VirtualFree(dm_done, 0, MEM_RELEASE);
	dm_dense = NULL;
	dm_bits = dm_calls = dm_ext = dm_done = NULL;
	for (int k = 0; k < nmaps; k++)
		VirtualFree((void *)(uintptr_t)maps[k].p, 0, MEM_RELEASE);
	VirtualFree(f, 0, MEM_RELEASE);
	return 0;
}
/* 置き場の kind 3 のファイルの見出しから、images.idx を作り直す (ydkproc は、これにある物だけを開く) */
static int idx_cmp(const void *a, const void *b)
{
	return memcmp(a, b, 16);
}
static int do_index(void)
{
	char pat[1100], path[1400], tmp[1100], out[1100];
	snprintf(pat, sizeof pat, "%s\\img\\*.dmaot", dsc_out);
	WIN32_FIND_DATAA fd;
	HANDLE h = FindFirstFileA(pat, &fd);
	struct imgidx *v = NULL;
	u32 n = 0, cap = 0;
	u64 total = 0;
	if (h != INVALID_HANDLE_VALUE)
		do {
			struct dmhead d;
			snprintf(path, sizeof path, "%s\\img\\%s", dsc_out, fd.cFileName);
			FILE *f = fopen(path, "rb");
			const int ok = f && fread(&d, sizeof d, 1, f) == 1 && d.magic == DMAP_MAGIC && d.kind == 3 && d.stamp == jit_stamp() && d.feat == (u32)jit_feat;
			if (f)
				fclose(f);
			if (!ok)
				continue;
			if (n == cap)
				v = realloc(v, (cap = cap ? 2 * cap : 256) * sizeof *v);
			memcpy(v[n].uuid, d.uuid, 16);
			v[n].hash = d.entry_sig;
			v[n].npages = d.npages;
			v[n++].mb = (u32)((d.used + (1u << 20) - 1) >> 20);
			total += d.used;
		} while (FindNextFileA(h, &fd));
	if (h != INVALID_HANDLE_VALUE)
		FindClose(h);
	if (n)
		qsort(v, n, sizeof *v, idx_cmp);
	snprintf(tmp, sizeof tmp, "%s\\img\\images.idx.tmp", dsc_out);
	snprintf(out, sizeof out, "%s\\img\\images.idx", dsc_out);
	FILE *f = fopen(tmp, "wb");
	const struct {
		u64 magic;
		u32 n, pad;
	} hd = {IMGIDX_MAGIC, n, 0};
	int ok = f && fwrite(&hd, sizeof hd, 1, f) == 1 && fwrite(v, sizeof *v, n, f) == n;
	ok = f && !fclose(f) && ok;
	if (!ok || !MoveFileExA(tmp, out, MOVEFILE_REPLACE_EXISTING)) {
		fprintf(stderr, "書けない: %s (%lu)\n", out, GetLastError());
		return 1;
	}
	printf("%s: %u 個、%.1f MB\n", out, n, (double)total / (1 << 20));
	return 0;
}
struct dsc_img {
	u64 mh_va, text_va;
	const char *nm;
	u64 size; /* mh_va が 0 (イメージの外のコード) の時だけ */
};
static int cmp_img(const void *a, const void *b)
{
	const struct dsc_img *x = a, *y = b;
	return x->text_va < y->text_va ? -1 : x->text_va > y->text_va;
}
/*
 * イメージの外のコード (2026-12-22)。macOS 27 の共有キャッシュは、ほかのライブラリへのスタブ (__auth_stubs) と、セレクターごとの中継
 * (adrp x1; add x1; b _objc_msgSend) をイメージから外し、組の終わりや小さな組 (.02、.04 …) にまとめている。どのイメージの見出しにも載っていないので、
 * 「入れるイメージの分岐の先で、実行できて、どのイメージのものでもないページ」を集め、続いたページを 1 つのイメージとみなして変換する。
 * 外すイメージ (! の形) のページは集めない (hole_skip)。スタブと言い切れないので、フラグは要る側に倒す (nstubs = 0、nfs = 0)
 */
static u8 *hole, *hole_skip;
static int hole_in(u64 pc)
{
	if (pc < dm_base || (pc & 3))
		return 0;
	const u64 pg = (pc - dm_base) >> 12;
	if (pg >= dm_npages || dm_dense[pg] || (hole_skip[pg >> 3] >> (pg & 7) & 1))
		return 0;
	for (int k = 0; k < nmaps; k++)
		if (pc - maps[k].va < maps[k].size)
			return mapx[k];
	return 0;
}
static void hole_mark(u64 pc, int flags)
{
	(void)flags;
	if (hole_in(pc))
		hole[(pc - dm_base) >> 15] |= (u8)(1u << ((pc - dm_base) >> 12 & 7));
}
/* im のコードの範囲を code[] に */
static int img_code(const struct dsc_img *im)
{
	ncode = nstubs = 0;
	if (im->mh_va)
		return add_macho(at(im->mh_va, 4096), NULL, 0);
	nfs = 0;
	const u8 *p = at(im->text_va, im->size);
	if (p)
		code[ncode++] = (struct range){im->text_va, im->size, p};
	return ncode;
}static void do_dsc(const char *dir, char **pat, int npat)
{
	WIN32_FIND_DATAA fd;
	char path[1024];
	/* iOS シミュレーターのキャッシュは、いつも同じ番地に置かれる (maxSlide が 0): kind 4 で作る */
	const char *mainn = "dyld_shared_cache_arm64e";
	snprintf(path, sizeof path, "%s\\dyld_shared_cache_arm64e*", dir);
	HANDLE h = FindFirstFileA(path, &fd);
	if (h == INVALID_HANDLE_VALUE) {
		mainn = "dyld_sim_shared_cache_arm64";
		snprintf(path, sizeof path, "%s\\dyld_sim_shared_cache_arm64*", dir);
		h = FindFirstFileA(path, &fd);
	}
	const int sim = !strncmp(mainn, "dyld_sim", 8);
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
		if (!strcmp(fd.cFileName, mainn))
			mainf = p;
		u32 mo, mc;
		memcpy(&mo, p + 16, 4);
		memcpy(&mc, p + 20, 4);
		for (u32 k = 0; k < mc && nmaps < 256; k++) {
			u64 v[3];
			memcpy(v, p + mo + 32 * k, 24);
			mapx[nmaps] = p[mo + 32 * k + 28] >> 2 & 1; /* initProt の実行のビット */
			maps[nmaps++] = (struct range){v[0], v[1], p + v[2]};
			top = v[0] + v[1] > top ? v[0] + v[1] : top;
		}
	} while (FindNextFileA(h, &fd));
	FindClose(h);
	if (!mainf)
		return;
	u64 dsc_base = 0;
	u32 dsc_npages = 0;
	if (dsc_out) { /* 頭の番地は、本体のファイルの最初の割り当て (dyld の聞く共有キャッシュの頭が、ここに当たる) */
		u32 mo;
		memcpy(&mo, mainf + 16, 4);
		memcpy(&dsc_base, mainf + mo, 8);
		dsc_npages = (u32)((top - dsc_base + 0xfff) >> 12);
		int n = snprintf(dsc_path, sizeof dsc_path, "%s\\", dsc_out);
		for (int k = 0; k < 16; k++)
			n += snprintf(dsc_path + n, sizeof dsc_path - (size_t)n, "%02x", mainf[0x58 + k]);
		snprintf(dsc_path + n, sizeof dsc_path - (size_t)n, dmap_mode ? ".dmaot" : ".aot");
		snprintf(dsc_tmp, sizeof dsc_tmp, "%s.tmp", dsc_path);
		int ok = top > dsc_base && (top - dsc_base) >> 12 <= 0xffffffffull &&
			 (sim && !dmap_mode ? 0 : sim ? a64_dmap_create_fixed(dsc_tmp, mainf + 0x58, dsc_base, dsc_npages) : dmap_mode ? a64_dmap_create(dsc_tmp, mainf + 0x58, dsc_base, dsc_npages) : a64_dsc_create(dsc_tmp, mainf + 0x58, dsc_base, dsc_npages));
		if (!ok) {
			fprintf(stderr, "作れない: %s (%lu)\n", dsc_tmp, GetLastError());
			exit(1);
		}
	}
	u32 io, ic;
	memcpy(&io, mainf + 0x1c0, 4);
	memcpy(&ic, mainf + 0x1c4, 4);
	if (dmap_mode) {
		/*
		 * direct map: 対象イメージを __TEXT の VA 順に並べ、全体でコードページと入口を先に集める (TBFIX のコードページは除外)。
		 * これにより、ページ境界を共有するイメージやライブラリ間の直接分岐も安全に事前結合でき、分岐距離も ±2 GB 以内に収まる
		 */
		struct dsc_img *imgs = malloc((size_t)ic * sizeof *imgs);
		u32 nimg = 0, nskip = 0;
		u64 *skips = malloc((size_t)ic * sizeof *skips);
		for (u32 k = 0; k < ic; k++) {
			u64 a;
			u32 po;
			memcpy(&a, mainf + io + 32 * k, 8);
			memcpy(&po, mainf + io + 32 * k + 24, 4);
			const char *nm = (const char *)mainf + po;
			int hit = 0, skip = 0; /* 「!」で始まるものは外す (例 !/System/iOSSupport/) */
			for (int q = 0; q < npat; q++)
				if (pat[q][0] == '!')
					skip |= strstr(nm, pat[q] + 1) != NULL;
				else
					hit |= strstr(nm, pat[q]) != NULL;
			if (skip && nskip < ic)
				skips[nskip++] = a;
			const u8 *mh = hit && !skip ? at(a, 4096) : NULL;
			if (!mh)
				continue;
			ncode = nstubs = 0;
			if (add_macho(mh, NULL, 0) <= 0)
				continue;
			u64 lo_va = code[0].va;
			for (int c = 1; c < ncode; c++)
				if (code[c].va < lo_va)
					lo_va = code[c].va;
			imgs[nimg++] = (struct dsc_img){.mh_va = a, .text_va = lo_va, .nm = nm};
		}
		qsort(imgs, nimg, sizeof *imgs, cmp_img);
		dm_base = dsc_base;
		dm_npages = dsc_npages;
		dm_ndense = 0;
		dm_dense = VirtualAlloc(NULL, 4ull * dm_npages + 4096, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
		if (!dm_dense) {
			fprintf(stderr, "direct map の表を確保できない\n");
			exit(1);
		}
		/* TBFIX 対象のページ (コードページ 5 枚 + 定数) を除外し、通常 JIT 側へ逃がす */
		u32 ntbfix = 0;
		unsigned nfix;
		const struct tb_fix *fix = tb_table(mainf + 0x58, &nfix);
		for (unsigned i = 0; i < nfix; i++) {
			u64 va = fix[i].va;
			const u8 *p = at(va, 4ull * fix[i].n);
			if (p && !memcmp(p, fix[i].old, 4ull * fix[i].n) && va >= dm_base && ((va - dm_base) >> 12) < dm_npages) {
				u64 pg = (va - dm_base) >> 12;
				if (dm_dense[pg] != 0xffffffffu)
					dm_dense[pg] = 0xffffffffu, ntbfix++;
			}
		}
		/* 不具合の場所を絞る時: YDK_AOT_PAGES=<から>-<まで> で、下で数えた順のこの範囲のページだけを入れる (ほかは普段の変換になる) */
		u32 pglo = 0, pghi = 0xffffffffu, pgn = 0;
		const char *pge = getenv("YDK_AOT_PAGES");
		if (pge && strchr(pge, '-'))
			pglo = (u32)strtoul(pge, NULL, 0), pghi = (u32)strtoul(strchr(pge, '-') + 1, NULL, 0);
		/* Pass 0a: 対象コードページへ密な番号を振る */
		for (u32 k = 0; k < nimg; k++) {
			img_code(&imgs[k]);
			for (int c = 0; c < ncode; c++)
				for (u64 pb = code[c].va & ~0xfffull; pb < code[c].va + code[c].size; pb += 4096) {
					if (pb < dm_base || !at(pb, 4096))
						continue;
					u64 pg = (pb - dm_base) >> 12;
					if (pg < dm_npages && !dm_dense[pg]) {
						if (pgn >= pglo && pgn < pghi)
							dm_dense[pg] = ++dm_ndense;
						else
							dm_dense[pg] = 0xffffffffu;
						if (pge && pgn >= pglo && pgn < pghi && pghi - pglo <= 8)
							printf("a64dmap: ページ %u = %#llx\n", pgn, (unsigned long long)pb);
						pgn++;
					}
				}
		}
		/* イメージの外のコード: 分岐の先を集めて、続いたページごとにイメージとして足す */
		hole = VirtualAlloc(NULL, dm_npages / 8 + 4096, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
		hole_skip = VirtualAlloc(NULL, dm_npages / 8 + 4096, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
		if (!hole || !hole_skip || !skips) {
			fprintf(stderr, "イメージの外のコードの表を確保できない\n");
			exit(1);
		}
		for (u32 k = 0; k < nskip; k++) {
			ncode = nstubs = 0;
			const u8 *mh = at(skips[k], 4096);
			if (!mh || add_macho(mh, NULL, 0) <= 0)
				continue;
			for (int c = 0; c < ncode; c++)
				for (u64 pg = (code[c].va - dm_base) >> 12; pg <= (code[c].va + code[c].size - 1 - dm_base) >> 12 && pg < dm_npages; pg++)
					hole_skip[pg >> 3] |= (u8)(1u << (pg & 7));
		}
		free(skips);
		for (u32 k = 0; k < nimg; k++) {
			img_code(&imgs[k]);
			for (int c = 0; c < ncode; c++)
				a64_jit_scan_ex(code[c].p, code[c].va, code[c].size, hole_mark, hole_in);
		}
		u32 nhole = 0, nrun = 0;
		for (u64 pg = 0; pg < dm_npages && !pge; pg++) {
			if (!(hole[pg >> 3] >> (pg & 7) & 1))
				continue;
			u64 e = pg;
			while (e < dm_npages && (hole[e >> 3] >> (e & 7) & 1) && at(dm_base + (pg << 12), (e - pg + 1) << 12))
				dm_dense[e++] = ++dm_ndense;
			if (e == pg)
				continue;
			struct dsc_img *ni = realloc(imgs, ((size_t)nimg + 1) * sizeof *imgs);
			if (!ni) {
				fprintf(stderr, "イメージの表を確保できない\n");
				exit(1);
			}
			imgs = ni;
			imgs[nimg++] = (struct dsc_img){.mh_va = 0, .text_va = dm_base + (pg << 12), .nm = "(イメージの外)", .size = (e - pg) << 12};
			nhole += (u32)(e - pg), nrun++;
			pg = e - 1;
		}
		qsort(imgs, nimg, sizeof *imgs, cmp_img);
		printf("a64dmap: イメージの外のコード %u ページ (%u か所)\n", nhole, nrun);
		VirtualFree(hole, 0, MEM_RELEASE);
		VirtualFree(hole_skip, 0, MEM_RELEASE);
		dm_bits = VirtualAlloc(NULL, (size_t)dm_ndense * 128 + 4096, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
		dm_calls = VirtualAlloc(NULL, (size_t)dm_ndense * 128 + 4096, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
		dm_ext = VirtualAlloc(NULL, (size_t)dm_ndense * 128 + 4096, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
		dm_done = VirtualAlloc(NULL, ((size_t)dm_ndense + 7) / 8 + 4096, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
		if (!dm_bits || !dm_calls || !dm_ext || !dm_done) {
			fprintf(stderr, "direct map の入口表を確保できない\n");
			exit(1);
		}
		/* Pass 0b: 全体で入口と BL 先を集める */
		for (u32 k = 0; k < nimg; k++) {
			img_code(&imgs[k]);
			for (int c = 0; c < ncode; c++)
				a64_jit_scan_ex(code[c].p, code[c].va, code[c].size, dm_mark, dm_in_code);
		}
		printf("a64dmap: 対象イメージ %u、コードページ %u (TBFIX 除外 %u ページ)\n", nimg, dm_ndense, ntbfix);
		fflush(stdout);
		/* Pass 1: VA 順にライブラリを変換して書き出す */
		for (u32 k = 0; k < nimg; k++) {
			if (img_code(&imgs[k]) <= 0)
				continue;
			u64 p0 = total_pages;
			run();
			if (nimg <= 64 || (k & 63) == 0 || k + 1 == nimg) {
				printf("%s: ページ %llu (%u/%u)\n", imgs[k].nm, (unsigned long long)(total_pages - p0), k + 1, nimg);
				fflush(stdout);
			}
		}
		VirtualFree(dm_dense, 0, MEM_RELEASE);
		VirtualFree(dm_bits, 0, MEM_RELEASE);
		VirtualFree(dm_calls, 0, MEM_RELEASE);
		VirtualFree(dm_ext, 0, MEM_RELEASE);
		VirtualFree(dm_done, 0, MEM_RELEASE);
		dm_dense = NULL;
		dm_bits = dm_calls = dm_ext = dm_done = NULL;
		free(imgs);
		return;
	}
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
		ncode = nstubs = 0;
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
		else if (argc > 1 && !strcmp(argv[1], "--noflag"))
			noflag = 1; /* 呼び出しと戻りの所のフラグを調べない (前の形。比べる時) */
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
	const int is_img = argc >= 3 && !strcmp(argv[2], "build-img-dmap"), is_index = root && argc == 3 && !strcmp(argv[2], "index");
	const int is_bin_dmap = is_img || (argc >= 3 && !strcmp(argv[2], "build-bin-dmap"));
	const int is_build = argc >= 3 && (!strcmp(argv[2], "build-dsc") || !strcmp(argv[2], "build-dmap") || is_bin_dmap);
	if (!where && !is_index && (argc < 4 || (root && !is_build))) {
		fprintf(stderr, "使い方: a64aot [--bench] <AOT のファイル> macho <ファイル>... | dsc <ディレクトリ> <パスの一部>...\n"
				"        a64aot <置き場のディレクトリ> build-dsc|build-dmap <共有キャッシュのディレクトリ> <パスの一部>...\n"
				"        a64aot [--root <根>] build-bin-dmap|build-img-dmap <Mach-O>\n"
				"        a64aot --root <根> index\n"
				"        a64aot --root <根> build-dsc|build-dmap <共有キャッシュのディレクトリ> <パスの一部>... | where\n");
		return 2;
	}
	if (is_build || where || is_index) {
		dsc_out = argv[1];
		dmap_mode = !strcmp(argv[2], "build-dmap") || is_bin_dmap;
	}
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
	if (is_index)
		return do_index();
	if (is_bin_dmap) {
		if (do_bin_dmap(argv[3], is_img))
			return 0;
	}
	else if (!strcmp(argv[2], "macho"))
		for (int k = 3; k < argc; k++)
			do_macho(argv[k]);
	else if (!strcmp(argv[2], "dsc") || dsc_out)
		do_dsc(argv[3], argv + 4, argc - 4);
	if (dsc_out && !(dmap_mode ? a64_dmap_finish() : a64_dsc_finish())) {
		fprintf(stderr, "書けない: %s (%lu)\n", dsc_tmp, GetLastError());
		DeleteFileA(dsc_tmp);
		return 1;
	}
	/* 前のファイルを ydkproc が写していれば替えられない (その時は、作ったものを消す) */
	if (dsc_out && !MoveFileExA(dsc_tmp, dsc_path, MOVEFILE_REPLACE_EXISTING)) {
		const DWORD e = GetLastError();
		DeleteFileA(dsc_tmp);
		if (is_img && a64_dmap_same(dsc_path, img_uuid, img_hash)) {
			printf("もうある: %s (並んで作られた)\n", dsc_path);
			return 0;
		}
		fprintf(stderr, "名前を替えられない: %s → %s (%lu。使っている ydkproc があるかもしれない)\n", dsc_tmp, dsc_path, e);
		return 1;
	}
	if (dsc_out)
		printf("%s\n", dsc_path);
	printf("合計: ページ %llu、ブロック %llu、変換 %.0f ms、書いたページ %llu\n", (unsigned long long)total_pages, (unsigned long long)total_blocks, (double)a64_jstat.trans_tsc / 3.9e6,
	       (unsigned long long)a64_jstat.aot_saved);
	if (stat)
		st_print();
	if (fl_stat[0])
		printf("フラグ: BL %llu、うち呼ぶ所で要る %llu、戻った後で読む %llu、要る RET %llu、繰り返し 計 %llu、関数の範囲が分からず RET を全部 %llu、繰り返しを打ち切って全部 %llu\n",
		       (unsigned long long)fl_stat[0], (unsigned long long)fl_stat[1], (unsigned long long)fl_stat[2], (unsigned long long)fl_stat[3],
		       (unsigned long long)fl_stat[4], (unsigned long long)fl_stat[5], (unsigned long long)fl_stat[6]);
	if (bench && bench_pages)
		printf("読み込み: 1 ページ %.2f µs (あった %llu、無かった %llu)\n", (double)bench_tsc / 3900 / (double)bench_pages, (unsigned long long)a64_jstat.aot_pages, (unsigned long long)a64_jstat.aot_miss);
	return 0;
}
