/*
 * SPDX-License-Identifier: MIT
 *
 * yadokari-xnu の arch 層: 今の CPU のデータ (cpu_data_t) の場所。
 *
 * XNU の x86 は CPU ごとのデータを %gs で指す (osfmk/i386/cpu_data.h の CPU_DATA() が
 * ((cpu_data_t __seg_gs *)0) で、CPU_DATA()->x がすべて %gs:x の読み書きになる)。Windows のユーザーモードでは
 * %gs はスレッドの TEB を指し、変えられないので、今の CPU のデータのポインタは Windows のスレッドローカル領域
 * (TEB の TlsSlots) に置く。XNU のカーネルのコードを動かすホストのスレッドが CPU を受け持つときに、ydkd-xnu が
 * そのスロットに cpu_data_t * を書く。
 *
 * patches/xnu/0002 が、YDK_XNU_USER を定義したビルドでこのヘッダを読み、元の CPU_DATA() の代わりにする。
 * ビルドは tools/wsl/xnu-make.sh が ARCH_FLAGS_X86_64 に -DYDK_XNU_USER=1 と -I (このディレクトリ) を足して行う。
 */
#ifndef YDK_XNU_CPU_DATA_H
#define YDK_XNU_CPU_DATA_H

#include <stdint.h>

/*
 * TlsAlloc で取ったスロットの番号。ydkd-xnu が XNU を始める前に書く。TEB の TlsSlots (64 個) に収まる番号
 * (0〜63) でなければならない (64 からは TlsExpansionSlots で、置き場所が違う)。
 */
extern uint32_t ydk_cpu_tls_index;

/* x64 の Windows の TEB の中の TlsSlots の位置 */
#define YDK_TEB_TLS_SLOTS 0x1480

/*
 * %gs (TEB) からスロットの値 (cpu_data_t *) を読む。CPU_DATA() は普通のポインタになるので、
 * CPU_DATA()->x は今の CPU のデータを指す。ポインタの型のまま読む (案 A: 整数で読むとキャストで本物の形に変わる)。
 */
#define CPU_DATA() \
	(*(cpu_data_t *const __attribute__((address_space(256))) *) \
	    (uintptr_t)(YDK_TEB_TLS_SLOTS + 8 * (uintptr_t)ydk_cpu_tls_index))

#endif
