/*
 * SPDX-License-Identifier: MIT
 *
 * arm64 のコードを x86_64 に変換して走らせる (JIT) と、変換したものをファイルに取っておく (AOT)。internal/design/arm64.md の段 5。
 * 動作の基準はインタプリタ (a64.h)。変換しない命令は、1 つずつインタプリタに渡す。
 */
#pragma once
#include "a64.h"

#define A64_JC_N 4096 /* 間接分岐の表の大きさ (スレッドごと。2 の冪) */

/* 変換したコードで走るスレッドの状態。rbp がいつもここを指す */
struct a64_jthr {
	/*
	 * 頭の 32 バイトと cpu.x の x0〜x27 が、変換したコードから 1 バイトのずれ (rbp - 128〜127) で届く。変換したコードがよく触るものを頭に置く:
	 * jf (フラグをしまう、戻す)、stop (後ろへ飛ぶ分岐と間接分岐の切れ目)、基点。x28 から先は 4 バイトのずれ (x29、x30、SP は常駐なので、メモリはめったに触らない)。
	 * cpu は 16 の倍数の位置に要る (中の v)
	 */
	uint32_t jf;        /* 変換したコードの中の NZCV: lahf の AH << 8 | seto の AL。CF は C の逆 (x86 の引き算の形) */
	uint32_t status;    /* 変換したコードを抜ける訳 (enum a64_stop) */
	const volatile int32_t *stop; /* 0 でなければ、切れ目で A64_LIMIT を返す */
	uint64_t bbase[2];  /* 基点と、基点 + 4 GB (a64_jit_bbase) */
	struct a64_cpu cpu; /* 変換したコードの外では、いつもこれが正しい状態 */
	int in_jit;         /* 1: 変換したコードか、そこから呼んだ関数の中 */
	uint32_t mxcsr, host_mxcsr, pad;
	uint64_t host_rsp, ras_base, ras_touched; /* ras_touched: ホストのスタックを、ここまで触ってある (a64_jit_run) */
	uint64_t save[2];
	uint64_t bbase2;     /* 基点 + 8 GB (direct map の EFLAGS 非破壊 movpc 用) */
	uint64_t bbase_bin;  /* 単体バイナリ (dyld 等) direct map の実行時基点 */
	uint64_t stubs[12];  /* 共通の部分の番地 (direct map の island が jmp [rbp + ...] で呼ぶ) */
	struct a64_jthr *next; /* 全部のスレッドの一覧 */
	int listed;
	uint8_t page[4096 + 64]; /* 変換する前に、ゲストのページをここに写す (錠を持ってゲストのメモリを触らない) */
	struct {
		uint64_t pc, host;
	} jc[A64_JC_N];
	const volatile int32_t *stop0; /* a64_jit_thread の渡した stop。区画を空ける時に、stop を差し替えることがある */
	uint64_t act;                  /* 0: a64_jit_run の外。ほかは、入った時の jit_epoch (jit.c の「区画」) */
	int jc_decom;                  /* 1: jc のうち 4 KB 境界に収まる 60 KB ([0x2000, 0x11000)) を MEM_DECOMMIT 中 */
#ifdef A64_FLAGCHECK
	uint64_t poison_pc; /* 確かめの版: 最後に poison を読んだゲストの pc */
#endif
};

/*
 * 置き場をいくつの区画に分けるか (jit.c の「区画」)。a64_jit_init の前に書く。1 (既定。先に変換する道具と試験) なら使い回さない。走らせる時は 256 まで
 */
extern int a64_jit_segs;
/* 変換したコードの置き場を取る。hint は置きたい番地 (0 なら任せる)。取れなければ 0 (インタプリタだけで動く) */
int a64_jit_init(uint64_t hint, size_t size);
/* スレッドの始まり。j は 0 で埋まっていること (cpu だけは先に書いてよい) */
void a64_jit_thread(struct a64_jthr *j, const volatile int32_t *stop);
/* スレッドの終わり: 一覧から外す (状態を解放する前) */
void a64_jit_thread_del(struct a64_jthr *j);
/*
 * 止まるまで走る。a64_run と同じ約束 (A64_LIMIT は止める頼みか、ときどきの切れ目)。ホストのスタックを、呼んだ所から最大で 100 KB ほど下まで使う
 * (戻り番地を積む 32 KB を 64 KB の境目のすぐ下に置くため)
 */
enum a64_stop a64_jit_run(struct a64_jthr *j);
/* 走っているかもしれないコードの中身が書き換わった (デバッガーのブレークポイント、IC IVAU)。先に変換した物の中の直の分岐からも、古いコードへ入らせない */
void a64_jit_inval_code(uint64_t va, uint64_t len);
/*
 * 例外の CONTEXT から j->cpu をそろえる (フォルトを起こした命令の前の状態)。変換したコードの外の例外でもよい。CONTEXT は変えないので、
 * 同じ所から続けられる。1: 変換したコードの中だった
 */
int a64_jit_fault(struct a64_jthr *j, const void *context);
/*
 * 特権命令の例外 (か #GP) の時に呼ぶ: 変換したコードが、めったに無い道を特権命令で知らせた所なら、続けられる所へ CONTEXT を向けて 1 を返す
 * (飛ぶ先を命令ごとに持たないため)。BL / BLR が戻り番地を積みすぎた所 (積んだものを捨てて、その命令からやり直す)、捨てたコードへ ret で戻った所 (続きを探す)、
 * BRK / UDF の代わりに置いた 1 バイト (その 1 命令をインタプリタに渡す)
 */
int a64_jit_priv(struct a64_jthr *j, void *context);
/* #GP の時に、a64_jit_fault の前に呼ぶ: 上の 8 ビットに印の付いた番地なら、その命令を済ませる所へ CONTEXT を向けて 1 を返す */
int a64_jit_tbi(struct a64_jthr *j, void *context);
/* 変換したコードを途中で捨てた後 (シグナル) に、a64_jit_run の前に呼ぶ */
void a64_jit_abandon(struct a64_jthr *j);
/* [va, va + len) のコードが変わった */
void a64_jit_inval(uint64_t va, uint64_t len);
/* 置き場の頭 (調べる時に使う) */
uint64_t a64_jit_base(void);
/* 全部捨てる (試験用。ほかのスレッドが走っていないこと) */
void a64_jit_reset(void);
/*
 * 基点: どのスレッドの状態にも base と base + 4 GB を置く (a64_jthr.bbase)。emit が 1 なら、変換の時に、base から 8 GB の内のゲストの番地 (BL の戻り番地、ADRP、
 * インタプリタへ渡す pc) を「mov r32, 差; add r, [基点]」で作る (9 バイトから。10 バイトの movabs と違って、置く番地で直す所が要らない)。そのコードは、
 * ページが基点から同じ所にある時だけ使える: 共有キャッシュの分のファイル (a64_dsc_create が emit 1 で、a64_dsc_attach が emit 0 で呼ぶ。基点はキャッシュの頭)
 * と試験だけ。a64.aot (鍵は中身。どの番地のページにも使う) には書けないので、emit が 1 の間 a64_aot_save は何もしない。
 * 基点で作ったコードが残っている間に、違う base にしてはいけない (a64_dsc_attach は、違う番地のキャッシュを断る)
 */
void a64_jit_bbase(uint64_t base, int emit);
void a64_jit_bbase_bin(uint64_t base);

/*
 * 使い回し: 今あるもの (前もって入れた変換だけのはず) を、戻る所として覚える
 */
void a64_jit_mark(void);
/*
 * 戻る所より後に足したものを全部消す (ほかのスレッドが走っていないこと)。スレッドの一覧も空にする。keep が 0 か、戻る所より前のものが変わって
 * いたら、変換を 1 つも残さない。1: 前のものを残した、0: 全部捨てた、-1: 消せない
 */
int a64_jit_rewind(int keep);
/* 休止時の縮小: 全スレッドが JIT の外で止まっている間に、変換したコード・帳簿・作業領域を Windows に返す (スレッド一覧は残す) */
void a64_jit_trim(void);
/* MEM_DECOMMIT 中の jc 60 KB を再コミットする (リサイクル時の memset 前にも呼ぶ) */
void a64_jc_ensure(struct a64_jthr *j);
/* 高速 svc フックを登録する (S_svc から S_enter/leave_ を通らず直接往復。返り値 1:即再開 2:A64_LIMITで抜ける 0:従来A64_SVCへ) */
void a64_jit_set_svc_fast(int (*fn)(struct a64_jthr *));

/* --- AOT (aot.c) --- */
/* 置き場のファイルを開く (無ければ作る)。ページの中身が同じなら、どのプロセスの、どの番地でも使い回す。1: 使える */
int a64_aot_open(const char *path, uint64_t limit);
/* 新しく変換したものを、max バイトほどまで書き足す (ほかが書いていれば何もしない)。書いたページの数 */
int a64_aot_save(uint64_t max);
/*
 * よく使う共有キャッシュのページの変換を、ゲストのスレッドが来る前に入れておく (作り置きの ydkproc で)。どのページがよく使われるかは、終わるプロセスが
 * 同じファイルに数えておく (a64_aot_count)。入れたページの数
 */
int a64_aot_preload(void);
void a64_aot_warm(void); /* 新しく作った ydkproc で: 先に入れるか、数える係にする */
/*
 * 次のゲストのプロセスに渡せる形に戻す: 前のプロセスの変換を全部消し、一覧に増えたページを足し、戻る所を覚え直す。0: 渡せない (捨てる)
 */
int a64_aot_recycle(void);
/* 休止時の縮小: jc2 や遅延マップ済みビューを外してページテーブルとコミットを返す (次に触れば再マップされる) */
void a64_aot_trim(void);
/* このプロセスの共有キャッシュの場所 (dyld の聞いた番地)。数えるのと、共有キャッシュの分のファイルを開くのに使う */
void a64_aot_region(uint64_t va);
/*
 * 共有キャッシュの分のファイル (<dir>\<UUID>.aot。先に変換する道具が作る。鍵は UUID とページの番号で、a64.aot より小さい)。
 * a64_dsc_dir: 置き場を決める (開くのは、共有キャッシュの場所が分かった時)。a64_dsc_attach: path を、頭が va の共有キャッシュ (uuid) の分として開く (試験)。
 * 作る側 (道具と試験): a64_dsc_create、変換してから a64_dsc_save (何度でも)、終わりに a64_dsc_finish。
 * a64_dsc_vdir: 置き場の根 (ふつうは build\aot。ydkd-xnu が YDK_A64_AOTROOT で渡す) の下の、この変換器の分のフォルダ <根>\v<stamp>-<feat>\dsc を out に。
 * 変換器を作り直すとフォルダが替わるので、前のファイルを同じ名前で上書きしない (ydkproc が写していても作れる)。a64_jit_init の後で
 */
int a64_dsc_vdir(const char *root, char *out, size_t n);
/*
 * 先に変換する道具だけ (aottool.c): 呼び出しと戻りの所で、ゲストのフラグが要るか。変換器がフラグの要る所を調べる時 (jit.c の live_at と、
 * ブロックの後ろからの見積もり) に、pc の命令 i が BL、BLR、BR、RET なら聞く。0: 要らない、1: 要る、-1: 分からない (要るとみなす)。
 * NULL (実行中の変換) なら、どれも要るとみなす (コンパイラの括り出した関数は、フラグを受け取ったり返したりする)
 */
extern int (*a64_jit_flagq)(uint64_t pc, uint32_t i);
void a64_dsc_dir(const char *dir);
int a64_dsc_attach(const char *path, uint64_t va, const uint8_t *uuid);
int a64_dsc_create(const char *path, const uint8_t *uuid, uint64_t base, uint32_t npages);
int a64_dsc_save(void);
int a64_dsc_finish(void);
/*
 * direct map 用の共有キャッシュのファイル (<dir>\<UUID>.dmaot。モード YDK_A64_DMAP=1):
 * ページをコピーもリロケーションもせず PAGE_EXECUTE_READ で直に写して走らせる。
 * 作る側 (aottool build-dmap / 試験): a64_dmap_create → 変換して a64_dmap_save → 最後に a64_dmap_finish (Pass 2 で直接分岐を結ぶ)。
 * 使う側: a64_dmap_mode(1) で有効化し、a64_dsc_dir / a64_dmap_attach で開く
 */
void a64_dmap_mode(int on);
int a64_dmap_attach(const char *path, uint64_t va, const uint8_t *uuid);
int a64_dmap_bin_attach(const char *path, uint64_t va, const uint8_t *uuid);
void a64_dmap_bin_probe(uint64_t pc);
int a64_dmap_bin_active(void);
int a64_dmap_create(const char *path, const uint8_t *uuid, uint64_t base, uint32_t npages);
int a64_dmap_create_bin(const char *path, const uint8_t *uuid, uint64_t base, uint32_t npages, uint64_t entry_off, uint64_t entry_sig);
/* path が、今の変換器で作った、同じ UUID と見出しの kind 3 のファイルなら 1 */
int a64_dmap_same(const char *path, const uint8_t *uuid, uint64_t hash);
int a64_dmap_create_fixed(const char *path, const uint8_t *uuid, uint64_t base, uint32_t npages);
int a64_dmap_create_img(const char *path, const uint8_t *uuid, uint64_t base, uint32_t npages, uint64_t hdr_len, uint64_t hash);
int a64_dmap_save(void);
int a64_dmap_finish(void);
/* ふつうのプログラムの direct map (aot.c の kind 3): __TEXT が置かれた時、fork で子に渡す時、次のプロセスへ移る時 */
struct a64_imgref {
	uint64_t va;
	uint8_t uuid[16];
};
#define A64_IMGREF_MAX 48
int a64_img_note(uint64_t va);
uint32_t a64_img_export(struct a64_imgref *out, uint32_t n);
void a64_img_import(const struct a64_imgref *in, uint32_t n);
void a64_img_reset(void);
/* iOS シミュレーターの共有キャッシュ (aot.c の kind 4) */
int a64_sim_note(uint64_t va, uint64_t text, const uint8_t *uuid);
int a64_sim_export(uint64_t *va, uint64_t *text, uint8_t *uuid);
void a64_dmap_jc_save(const struct a64_jthr *j);
void a64_dmap_jc_restore(struct a64_jthr *j);
void a64_hot_check(void);
void a64_aot_count(void);

/* 数えたもの。wall は rdtsc の数 */
struct a64_jstat {
	uint64_t blocks, insns, code, trans_tsc, resolves, links, steps, invals, full, tbi;
	uint64_t aot_pages, aot_blocks, aot_miss, aot_saved, aot_tsc, hot_pages;
	uint64_t rasfull;   /* BL / BLR が戻り番地を積みすぎて、積んだものを捨てた回数 (a64_jit_priv) */
	uint64_t dead_ret;  /* 捨てたコードへ ret で戻った回数 (同じく) */
	uint64_t traps;     /* BRK / UDF を通った回数 (同じく) */
	uint64_t dsc_pages; /* aot_pages のうち、共有キャッシュの分のファイルから */
	uint64_t dsc_added; /* そのページに、実行中に足したブロック (先に変換した時の入口に無かった所。a64.aot に書かないので、毎回変換する) */
	uint64_t dmap_hits; /* direct map のファイルから直に引いた回数 (コピー無し) */
};
extern struct a64_jstat a64_jstat;
/* 1 なら、インタプリタに渡した命令を種類ごとに数える (a64_jit_print で出す) */
extern int a64_jit_count;
void a64_jit_print(void *file);
/*
 * 見本取り (a64run.c の YDK_A64_PROF) のため: ホストの番地 rip が何か。1: 変換したブロックの中 (w に、ブロックとその命令)、2: 共通の部分 (w->stub に名前)、0: ほか。
 * a64_jit_imap: ブロック (頭が bhost) の命令ごとのコードの位置を off[0..n] に (off[n] は終わり)。命令の数。無ければ 0
 */
struct a64_where {
	uint64_t pc, bpc;      /* 命令のゲストの番地、ブロックの頭 */
	const uint8_t *bhost;  /* ブロックのコードの頭 */
	uint32_t bsize, n, off; /* ブロックのコードの大きさ、命令の数、rip のブロックの中の位置 */
	int dsc;               /* 共有キャッシュの分のファイルの範囲のブロック */
	const char *stub;
};
int a64_jit_where(const void *rip, struct a64_where *w);
uint32_t a64_jit_imap(const uint8_t *bhost, uint32_t *off, uint32_t max);
/*
 * 不具合の場所を絞る時: ページの中の位置を混ぜた番号 (0〜65535) がこの範囲の外の命令は、分岐のほかは全部インタプリタに渡す
 * (環境変数 YDK_A64_BISECT=<から>-<まで>、a64run.c)
 */
extern uint32_t a64_jit_lo, a64_jit_hi;
/*
 * 先に変換する道具 (aottool.c) と試験だけが入れる: pc が入口なら 0 でない値を返す。入っている間、変換器はページの入口から終わりまでを 1 つの
 * ブロックにまとめ、中の入口へ前向きに飛ぶ分岐を作る時に結ぶ (jit_int.h の JIT_MAXP)。走らせる時は NULL。
 * 返す値のビット 1 (値 2) は「呼ばれる入口」: a64_jit_scan が call を 1 にして印を付けた所 (BL の先)。これを返すと、変換器は、そこへの BL の前で
 * 戻り番地の積みすぎを見ず、その入口の頭で見る (jit.c の ras_check)。BL の先のページが必ず同じ印で変換される時だけ返してよい: 共有キャッシュの分の
 * ファイル (a64_dsc_create。読む側は a64_dsc_attach が範囲を覚える) と試験。中身が鍵の a64.aot に書く時は返さない
 */
extern int (*a64_jit_cut)(uint64_t pc);
extern int a64_jit_cut_ext;
/*
 * direct map を作る時だけ (aottool build-dmap / 試験): pc が direct map のファイルの中で結べる入口なら 1、そうでなければ 0 (TBFIX の 5 ページや範囲外)。
 * NULL でなければ direct map 用のコード生成 (REL_PC 無し、未結合の分岐は S_miss / S_callmiss、結合予定の分岐は末尾の stub 無し) を行う
 */
extern int (*a64_jit_canlink)(uint64_t pc);
/* 試験だけが入れる: まとめる命令の数の上限 (0 は上限のまま)。小さくして、数の限りで切る道と、切った続きのブロックを通す */
extern unsigned a64_jit_pmax;
/*
 * a64_jit_cut に答えるための入口の印を付ける: code (番地 va から size バイトの命令) を見て、入口 (終わりの命令の次、直接の分岐の先、PACIBSP と BTI c、前のページから続いて来るページの頭)
 * ごとに mark を呼ぶ。分岐の先は in_code が 0 でない所だけ。call は、BL の先の時に 1 (a64_jit_cut のビット 1 に使う)
 */
void a64_jit_scan(const uint8_t *code, uint64_t va, uint64_t size, void (*mark)(uint64_t pc, int call), int (*in_code)(uint64_t pc));
/* 拡張版: flags ビット 0 = BL (呼ばれる入口)、ビット 1 = ページ外・関数先頭・終端直後からの入口 (ループ内部分岐と区別するため) */
void a64_jit_scan_ex(const uint8_t *code, uint64_t va, uint64_t size, void (*mark)(uint64_t pc, int flags), int (*in_code)(uint64_t pc));
