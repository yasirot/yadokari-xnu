/*
 * SPDX-License-Identifier: MIT
 *
 * yadokari-xnu: osfmk/mach/i386/vm_param.h のカーネルの範囲の定数を、窓 (ydk_xnu/window.h) の値で定義する。
 * patches/xnu/0003 が YDK_XNU_USER のときに読む。元の定数と同じ間隔と形を保つ。
 */
#ifndef YDK_XNU_VM_WINDOW_H
#define YDK_XNU_VM_WINDOW_H

#include <ydk_xnu/window.h>

#define VM_MIN_KERNEL_ADDRESS           ((vm_offset_t) YDK_KERNEL_MIN)
#define VM_MIN_KERNEL_AND_KEXT_ADDRESS  (VM_MIN_KERNEL_ADDRESS - YDK_KEXT_SPAN)
/* 元は 0xFFFFFFFFFFFFEFFF (先頭から 512GB - 0x1001) */
#define VM_MAX_KERNEL_ADDRESS           ((vm_offset_t) (YDK_KERNEL_MIN + YDK_KERNEL_SPAN - 0x1001ULL))
#define VM_MAX_KERNEL_ADDRESS_EFI32     ((vm_offset_t) (YDK_KERNEL_MIN + 0xFFFFEFFFULL))
/* カーネルを置く範囲 (元は VM_MIN_KERNEL_ADDRESS から 512MB) */
#define VM_MIN_KERNEL_LOADED_ADDRESS    ((vm_offset_t) YDK_KERNEL_MIN)
#define VM_MAX_KERNEL_LOADED_ADDRESS    ((vm_offset_t) (YDK_KERNEL_MIN + 0x1FFFFFFFULL))

#endif
