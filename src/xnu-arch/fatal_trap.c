/*
 * SPDX-License-Identifier: MIT
 *
 * yadokari-xnu の arch 層: XNU の「致命的なトラップ」の文を panic の道に流す。
 *
 * XNU の assert、リストの安全な外し方の確かめ、文字列の操作の確かめは、panic() を呼ばずに
 * ud1l <コード>(%eax), %eax (67 0F B9 80 <コード 32 ビット>) を実行し (osfmk/i386/trap.h の
 * ml_recoverable_trap)、x86 のトラップの処理 (osfmk/i386/trap.c の xnu_hard_trap_handle_breakpoint) がコードと rax / r10 / r11 から文を作って panic する。
 * ユーザーモードでは Windows の「不正な命令」の例外になるので、ydkd-xnu の VEH が ud1 を見分けて、この入口を
 * 同じスレッドで呼ぶ。文は XNU 本物の panic_assert_format で作り、panic() に渡す (machine_routines.c の
 * ml_panic_trap_to_debugger がホストに出して止める)。戻らない。
 */
#include <stdint.h>
#include <kern/assert.h>
#include <kern/debug.h>
#include <kern/trap_telemetry.h>
#include <ydk_xnu/host.h>

__attribute__((visibility("default"), used, noreturn))
void
ydk_xnu_fatal_trap(uint32_t code, uint64_t rip, uint64_t rax, uint64_t r10, uint64_t r11)
{
	static char buf[256];

	switch (code) {
	case XNU_HARD_TRAP_ASSERT_FAILURE:
		panic_assert_format(buf, sizeof(buf), (struct mach_assert_hdr *)rax, (long)r10, (long)r11);
		panic("%s (rip %#llx)", buf, rip);
	case XNU_HARD_TRAP_SAFE_UNLINK:
		panic("corrupt list around element %p (rip %#llx)", (void *)rax, rip);
	case XNU_HARD_TRAP_STRING_CHK:
		panic("string operation caused an overflow (rip %#llx)", rip);
	default:
		panic("fatal trap %#x (rip %#llx rax %#llx)", code, rip, rax);
	}
}
