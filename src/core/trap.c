/*
 * SPDX-License-Identifier: MIT
 *
 * 例外 (VEH) の振り分け。
 *
 * - int3 が書き換えた syscall 命令 (rewrite.c の表にある番地) なら、OS の層の syscall に渡す
 * - アクセス違反が uc_* (ucopy.c) の中なら、-EFAULT を返すように戻り先を替える
 * - それ以外は OS の層の exception に渡す (Darwin なら、偽のカーネルではシグナルの番号で終わる。XNU では Mach の
 *   例外にする)。OS の層が処理しなければ Windows の次の処理 (SEH) に任せる
 *
 * 例外の記録は、例外を起こしたスレッドのスタック (ゲストのスタック) に Windows が積む。x86_64 の SysV と Darwin には
 * rsp の下 128 バイトの red zone があり、そこを壊す。libsyscall の syscall は葉の関数の中にあって red zone を使わない
 * ので、今は問題にならない。速い経路 (処理用のスタックに移ってから処理する) を入れれば避けられる (yadokari の fast.c)。
 */
#include "core.h"

static const struct core_os_ops *os;

static LONG CALLBACK veh(EXCEPTION_POINTERS *ep)
{
	EXCEPTION_RECORD *er = ep->ExceptionRecord;
	CONTEXT *c = ep->ContextRecord;
	u64 ip = (u64)er->ExceptionAddress;

	if (er->ExceptionCode == EXCEPTION_BREAKPOINT && core_is_syscall_site(ip)) {
		os->syscall(c, ip);
		return EXCEPTION_CONTINUE_EXECUTION;
	}
	if (er->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && uc_fixup(c))
		return EXCEPTION_CONTINUE_EXECUTION;
	if (os->exception && os->exception(er, c))
		return EXCEPTION_CONTINUE_EXECUTION;
	return EXCEPTION_CONTINUE_SEARCH;
}

void core_trap_init(const struct core_os_ops *ops)
{
	os = ops;
	AddVectoredExceptionHandler(1, veh);
}
