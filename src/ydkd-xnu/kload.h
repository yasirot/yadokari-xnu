/*
 * SPDX-License-Identifier: MIT
 *
 * XNU (Mach-O の x86_64 の dylib) を ydkd-xnu のプロセスの中に読み込む (internal/design/x1-plan.md の出力の形 (エ))。
 *
 * - セグメントを 1 つの予約の中に置き、保護を付ける (番地は OS が選ぶ。dylib は 0 からリンクしてあるので、置いた番地が
 *   そのままずれの量になる)
 * - rebase の表で、置いた番地に合わせてポインタを直す
 * - bind の表 (遅延結合の表も含む) の記号を resolve で引いて、読み込むときに全部結び付ける。dyld は使わない
 *   (遅延結合の口の dyld_stub_binder は、呼ばれたら止まる関数に結ぶ)
 * - 読むのは LC_DYLD_INFO_ONLY (古典的な rebase と bind)。chained fixups は扱わない (ld64.lld に -no_fixup_chains)
 *
 * XNU のコードは Darwin の呼び出し規約 (SysV) なので、XNU が呼ぶホストの関数には __attribute__((sysv_abi)) を付け、
 * ホストから XNU の関数を呼ぶときも sysv_abi の関数ポインタにする。
 */
#pragma once
#include <stddef.h>
#include <stdint.h>

struct kload_image {
	uint8_t *base;     /* 置いた先頭 (= ずれの量。dylib は 0 からリンクしてある) */
	size_t size;       /* 予約した大きさ */
	uint8_t *file;     /* 読み込んだファイル (記号の表を引くのに使う) */
	size_t file_size;
	uint32_t symoff, nsyms, stroff, strsize;
	size_t rebases, binds; /* 直したポインタの数、結び付けた記号の数 */
};

/* 記号 (Mach-O の名前。C の関数なら先頭に _ が付く) の番地を返す。無ければ NULL */
typedef void *(*kload_resolve_fn)(const char *name, void *ctx);

/* 読み込む。失敗したら err に理由を書いて -1 (見つからない記号は、名前を最大 8 個並べる) */
int kload_open(const char *path, kload_resolve_fn resolve, void *ctx, struct kload_image *img, char *err, size_t errlen);
/* base (64KB 境界) に置く。そこを予約できなければ失敗する。base が NULL なら kload_open と同じ */
int kload_open_at(const char *path, void *base, kload_resolve_fn resolve, void *ctx, struct kload_image *img, char *err,
		  size_t errlen);

/* 読み込んだ dylib が外に見せる記号 (外部の定義) の番地。無ければ NULL */
void *kload_sym(const struct kload_image *img, const char *name);
/* 置いた image の中の Mach-O のヘッダの、セグメントとセクションの番地 (vmaddr、addr) に置いた番地を足す。XNU のように
 * 自分のヘッダから自分の範囲を読むもののため (本物のカーネルはリンクした番地に置かれるので、ヘッダの番地がそのまま
 * 正しい)。kload_segment などはファイルの写しを読むので影響を受けない */
int kload_slide_header(struct kload_image *img);
/* セグメント (名前は __TEXT など) の置いた番地と大きさ。無ければ -1 */
int kload_segment(const struct kload_image *img, const char *name, uint8_t **addr, size_t *size);
/* 外に見えない記号 (static の関数など) も含めて引く。同じ名前が複数あれば最初のもの */
void *kload_sym_any(const struct kload_image *img, const char *name);

/* addr を含むと思われる記号 (外に見えないものも含めて、addr 以下でいちばん近いもの) の名前と、そこからのずれ。
 * 読み込んだ範囲の外なら NULL */
const char *kload_addr2sym(const struct kload_image *img, const void *addr, uint64_t *off);

void kload_close(struct kload_image *img);
