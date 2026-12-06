/*
 * SPDX-License-Identifier: MIT
 *
 * 共通の層 (core)。Windows の上でゲストのプロセスを動かす部品のうち、ゲストの OS (Darwin、Linux、NetBSD) にも
 * カーネル (XNU、LKL、rump) にも依らないもの。後で ydk-core に切り出す (internal/design/common-base.md の 3 章と 9 章)。
 * ここには Darwin の名前や定数を入れない。
 */
#pragma once
#include <windows.h>
#include <stddef.h>
#include <stdint.h>

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
typedef int32_t i32;
typedef int64_t i64;

/* --- ログ (log.c) --------------------------------------------------------------------------- */
extern int core_verbose;
void core_log(const char *fmt, ...) __attribute__((format(gnu_printf, 1, 2)));
#define core_vlog(lvl, ...)                      \
	do {                                     \
		if (core_verbose >= (lvl))       \
			core_log(__VA_ARGS__);   \
	} while (0)

/* --- ゲストのメモリの読み書き (ucopy.c) ------------------------------------------------------- */
/* 読み書きで例外になったら -14 (EFAULT。Darwin、Linux、NetBSD で同じ値) を返す */
i64 uc_copy(void *dst, const void *src, u64 n);
/* 長さ (max なら NUL が無い) か -14 */
i64 uc_strnlen(const char *s, u64 max);
/* 例外が uc_* の中なら戻り先を替えて 1 */
int uc_fixup(CONTEXT *c);

/* --- コード領域と書き換え (rewrite.c) --------------------------------------------------------- */
/*
 * ゲストのコードの syscall 命令 (0F 05) を int3; nop (CC 90) に書き換え、書き換えた番地をコード領域ごとに覚える。
 * VEH は int3 の番地がここにあれば syscall として扱う。
 *
 * p は書き込める写し、va はゲストが実行する番地 (同じでもよい)。B の形 (カーネルが pmap で置く。設計書 4.2) では、
 * p が ydkd 側の physmap、va が ydkproc の番地になる。[p, p+n) を先頭から線形スイープするので、命令の境の分かる
 * 範囲 (Mach-O なら命令のセクション、ELF なら実行できるセクション) を渡す。
 * arm64 の変換器 (X4) も同じ表を使う (処理済みの範囲を覚える、munmap で捨てる。設計書 9 章)。
 */
struct core_rw_stats {
	size_t syscalls;    /* 書き換えた syscall 命令 */
	size_t skipped;     /* syscall だが書き換えなかったもの (プレフィックス付きなど) */
	size_t undecodable; /* デコードできなかったバイト */
};
int core_region_add(u64 lo, u64 hi);
int core_rewrite(u8 *p, size_t n, u64 va, struct core_rw_stats *st);
int core_is_syscall_site(u64 va);
/* va がどこかのコード領域の中か (ゲストのコードで起きた例外かを見分ける) */
int core_in_region(u64 va);

/* --- 番地の予約 (reserve.c) ------------------------------------------------------------------ */
/*
 * ゲストが決まった番地を使う範囲 (Mach-O の 0x100000000 から) を、プロセスの早いうちに予約しておく。Windows が
 * 先にそこへ何か (ヒープ、DLL) を置くと、読み込めなくなるため。
 * core_window_contains は、[lo, hi) が予約した窓の中なら 1 (中はそのまま VirtualAlloc の MEM_COMMIT で使える)。
 */
int core_window_reserve(u64 lo, u64 size);
int core_window_contains(u64 lo, u64 hi);
/* [lo, hi) に重なる領域を捨てる (munmap)。今は X0 で使わない */
void core_region_remove(u64 lo, u64 hi);

/* --- 例外 (trap.c) ------------------------------------------------------------------------- */
/* OS の層が渡す処理 */
struct core_os_ops {
	/* 書き換えた syscall に来た。site は int3 の番地。c を書き換えて戻る (Rip は OS の層が進める) */
	void (*syscall)(CONTEXT *c, u64 site);
	/* ゲストのコードの、syscall でも uc_* でもない例外。処理したら 1 (c で続ける)、しなければ 0 */
	int (*exception)(EXCEPTION_RECORD *er, CONTEXT *c);
};
void core_trap_init(const struct core_os_ops *ops);

/* --- カーネルの層の口 (kernel.h の中身をここに置く) ------------------------------------------- */
/*
 * OS の層が CONTEXT から取り出した要求。カーネルの層 (今は偽のカーネル。後で ydkd-xnu への往復路) が処理する。
 * 番号と引数は OS の ABI のまま (Darwin ならクラス付きの番号)。エラーの返し方は OS の層が決めるので、ここでは
 * ret、ret2、err をそのまま運ぶ (設計書 4.1)。
 */
#define YDK_ABI_DARWIN_X86_64 1
#define YDK_ABI_DARWIN_ARM64 2

#define YDK_RET_RET2 1   /* ret2 を 2 つ目の戻り値のレジスタに入れる */
#define YDK_RET_NOERR 2  /* err を使わない (Mach のトラップ。戻り値だけで返し、フラグを変えない) */
#define YDK_RET_SIGNAL 4 /* 戻らずに、このスレッドにシグナル ret を送る (XNU の EXC_SYSCALL など) */

struct ydk_sysreq {
	u32 abi;
	u32 flags;     /* YDK_RET_* (カーネルが書く) */
	i64 nr;        /* 番号 (ABI のまま) */
	i64 args[8];   /* x86_64 は 6 個。7 個目からはカーネルがゲストのスタックから読む */
	u64 sp;        /* ゲストのスタック (7 個目からの引数のため) */
	i64 ret, ret2; /* 戻り値 */
	i32 err;       /* 0 か errno (OS の値) */
};

struct ydk_kernel {
	const char *name;
	/* 0 か、使えなければ負 (msg に理由) */
	int (*init)(char *msg, size_t msglen);
	void (*syscall)(struct ydk_sysreq *r);
};
