/*
 * SPDX-License-Identifier: MIT
 *
 * Darwin の OS の層 (personality)。Mach-O のローダー、x86_64 の Darwin の syscall の ABI、起動。
 * 値は XNU のソース (xnu-12377.121.6) で確かめたもの。出どころは internal/research/darwin-x86_64-abi.md。
 */
#pragma once
#include "../core/core.h"

/* syscall のクラス (eax の上位 8 ビット。osfmk/mach/i386/syscall_sw.h) */
#define DARWIN_CLASS_SHIFT 24
#define DARWIN_CLASS_MACH 1
#define DARWIN_CLASS_UNIX 2
#define DARWIN_CLASS_MDEP 3
#define DARWIN_CLASS_DIAG 4
#define DARWIN_NR(cls, n) (((u64)(cls) << DARWIN_CLASS_SHIFT) | (n))

/* errno (bsd/sys/errno.h) */
#define DARWIN_EIO 5
#define DARWIN_EBADF 9
#define DARWIN_EFAULT 14
#define DARWIN_ENOSYS 78

/* kern_return_t (osfmk/mach/kern_return.h) */
#define DARWIN_KERN_INVALID_ARGUMENT 4

/* シグナル (bsd/sys/signal.h) */
#define DARWIN_SIGILL 4
#define DARWIN_SIGTRAP 5
#define DARWIN_SIGFPE 8
#define DARWIN_SIGBUS 10
#define DARWIN_SIGSEGV 11
#define DARWIN_SIGSYS 12

/* x86_THREAD_STATE64 の並び (osfmk/mach/i386/_structs.h:715-737) */
enum {
	TS_RAX, TS_RBX, TS_RCX, TS_RDX, TS_RDI, TS_RSI, TS_RBP, TS_RSP,
	TS_R8, TS_R9, TS_R10, TS_R11, TS_R12, TS_R13, TS_R14, TS_R15,
	TS_RIP, TS_RFLAGS, TS_CS, TS_FS, TS_GS, TS_COUNT
};
#define DARWIN_x86_THREAD_STATE64 4
#define DARWIN_x86_THREAD_STATE64_COUNT 42 /* 32 ビット単位 */

/* --- Mach-O のローダー (macho.c) ----------------------------------------------------------- */
#define MACHO_ALLOW_LC_MAIN 1 /* LC_MAIN を dyld なしで受ける (偽のカーネルの間だけ。internal/research/ld64-lld-static.md) */

struct macho_image {
	u64 entry;
	u64 regs[TS_COUNT]; /* LC_UNIXTHREAD のレジスタ (LC_MAIN なら 0) */
	int lc_main;        /* LC_MAIN で始める */
	u64 lo, hi;         /* 置いた範囲 (__PAGEZERO を除く) */
	size_t syscalls;    /* 書き換えた syscall 命令の数 */
};
/* 読み込んで置き、syscall 命令を書き換える。失敗したら err に理由を書き、ファイルが無ければ -2、形が違えば -1 */
int macho_load(const char *path, unsigned flags, struct macho_image *img, char *err, size_t errlen);

/* --- ABI と例外 (abi.c) -------------------------------------------------------------------- */
extern const struct core_os_ops darwin_os_ops;
extern const struct ydk_kernel *darwin_kernel;
extern DWORD darwin_guest_tid; /* ゲストのスレッド (X0 は 1 本だけ) */
/* シグナル sig で終わる (偽のカーネルの間の扱い。XNU ではカーネルがシグナルを配る) */
__attribute__((noreturn)) void darwin_die(int sig, const char *why, u64 rip, u64 addr);

/* --- カーネルの層 -------------------------------------------------------------------------- */
extern const struct ydk_kernel darwin_fake_kernel; /* fakek.c */
extern const struct ydk_kernel darwin_xnu_kernel;  /* fakek.c の末尾。X1 までは使えない */

/* --- 起動 (start.c) ------------------------------------------------------------------------ */
/* ゲストのスレッドを作って始め、終わるのを待つ。戻るのは失敗したときだけ */
int darwin_start(struct macho_image *img, int argc, char **argv, const char *exec_path);
