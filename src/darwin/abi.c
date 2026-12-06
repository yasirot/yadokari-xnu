/*
 * SPDX-License-Identifier: MIT
 *
 * x86_64 の Darwin の syscall の ABI と、ゲストの例外。
 *
 * 入口 (書き換えた syscall 命令の int3 から): eax の上位 8 ビットがクラス、下位 24 ビットが番号、引数は
 * rdi, rsi, rdx, r10, r8, r9 (7 個目からは rsp+8 から。カーネルが読む)。
 *
 * 戻り (XNU の bsd/dev/i386/systemcalls.c:405-440、osfmk/i386/bsd_i386.c に合わせる):
 * - BSD (クラス 2) と機種依存 (クラス 3): 成功なら CF を落として rax に戻り値、戻り値の型によっては rdx に 2 つ目。
 *   エラーなら CF を立てて rax に errno (rdx は変えない)
 * - Mach のトラップ (クラス 1) と、機種依存のうち kern_return_t を返すもの: rax だけ。フラグは変えない
 * - 表に無い Mach のトラップ、無効な診断、どのクラスでもない番号: XNU は例外 (EXC_SYSCALL) にし、BSD の側で
 *   SIGSYS になる。カーネルの層は YDK_RET_SIGNAL で知らせる。偽のカーネルではそのシグナルで終わる
 * syscall 命令と同じく、rcx は次の命令の番地、r11 は rflags になる。
 */
#include <stdio.h>
#include "darwin.h"

const struct ydk_kernel *darwin_kernel;
DWORD darwin_guest_tid;

#define EFL_CF 1u

static void darwin_syscall(CONTEXT *c, u64 site)
{
	u64 rax = c->Rax;
	u32 cls = (u32)(rax >> DARWIN_CLASS_SHIFT) & 0xff;
	c->Rip = site + 2;
	if (cls < DARWIN_CLASS_MACH || cls > DARWIN_CLASS_DIAG)
		darwin_die(DARWIN_SIGSYS, "どのクラスでもない syscall", site, rax);

	struct ydk_sysreq r = {
		.abi = YDK_ABI_DARWIN_X86_64,
		.nr = (i64)rax,
		.args = {(i64)c->Rdi, (i64)c->Rsi, (i64)c->Rdx, (i64)c->R10, (i64)c->R8, (i64)c->R9},
		.sp = c->Rsp,
	};
	darwin_kernel->syscall(&r);
	core_vlog(2, "syscall %#llx (%#llx, %#llx, %#llx) = %lld err %d ret2 %lld", (unsigned long long)rax,
		  (unsigned long long)c->Rdi, (unsigned long long)c->Rsi, (unsigned long long)c->Rdx, (long long)r.ret,
		  r.err, (long long)r.ret2);

	if (r.flags & YDK_RET_SIGNAL)
		darwin_die((int)r.ret, "カーネルがシグナルを送った", site, rax);
	if (r.flags & YDK_RET_NOERR) {
		c->Rax = (u64)r.ret;
	} else if (r.err) {
		c->Rax = (u64)(u32)r.err;
		c->EFlags |= EFL_CF;
	} else {
		c->Rax = (u64)r.ret;
		if (r.flags & YDK_RET_RET2)
			c->Rdx = (u64)r.ret2;
		c->EFlags &= ~EFL_CF;
	}
	c->Rcx = c->Rip;
	c->R11 = c->EFlags;
}

void darwin_die(int sig, const char *why, u64 rip, u64 addr)
{
	core_log("シグナル %d で終わる: %s (rip %#llx、番地 %#llx)", sig, why, (unsigned long long)rip,
		 (unsigned long long)addr);
	ExitProcess(128 + sig);
}

static int darwin_exception(EXCEPTION_RECORD *er, CONTEXT *c)
{
	/* ゲストのスレッドの、ゲストのコードの中の例外だけ。Windows の DLL が SEH で処理する例外 (ゲストのスレッドで
	 * ydkxrun の処理が呼んだもの) は横取りしない */
	if (GetCurrentThreadId() != darwin_guest_tid || !core_in_region(c->Rip))
		return 0;
	char why[96];
	u64 addr = er->NumberParameters >= 2 ? er->ExceptionInformation[1] : 0;
	int sig;
	switch (er->ExceptionCode) {
	case EXCEPTION_ACCESS_VIOLATION:
	case EXCEPTION_IN_PAGE_ERROR:
	case EXCEPTION_STACK_OVERFLOW:
		sig = DARWIN_SIGSEGV;
		break;
	case EXCEPTION_DATATYPE_MISALIGNMENT:
		sig = DARWIN_SIGBUS;
		break;
	case EXCEPTION_ILLEGAL_INSTRUCTION:
	case EXCEPTION_PRIV_INSTRUCTION:
		sig = DARWIN_SIGILL;
		break;
	case EXCEPTION_BREAKPOINT:
	case EXCEPTION_SINGLE_STEP:
		sig = DARWIN_SIGTRAP;
		break;
	case EXCEPTION_INT_DIVIDE_BY_ZERO:
	case EXCEPTION_INT_OVERFLOW:
	case EXCEPTION_FLT_DIVIDE_BY_ZERO:
	case EXCEPTION_FLT_INVALID_OPERATION:
	case EXCEPTION_FLT_OVERFLOW:
	case EXCEPTION_FLT_UNDERFLOW:
	case EXCEPTION_FLT_INEXACT_RESULT:
		sig = DARWIN_SIGFPE;
		break;
	default:
		return 0;
	}
	snprintf(why, sizeof why, "例外 %#lx", (unsigned long)er->ExceptionCode);
	darwin_die(sig, why, c->Rip, addr);
}

const struct core_os_ops darwin_os_ops = {
	.syscall = darwin_syscall,
	.exception = darwin_exception,
};
