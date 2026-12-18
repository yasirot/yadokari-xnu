/*
 * SPDX-License-Identifier: MIT
 *
 * yadokari-xnu の arch 層: arm64 の kext を動かすインタプリタ (src/a64/interp.c をカーネルの中に取り込む)。
 * 使うのは a64k_ydk.c だけ。arm64 の kext を読み込んだ時 (ydk_a64=1 の時だけ受け付ける) にしか動かない。
 *
 * 浮動小数点と NEON のデータ処理 (src/a64/simd.c) は取り込まない: カーネルは -msoft-float で、スレッドの切り替えは XMM を
 * 保存しない (sha256_ni_ydk.c と同じ事情)。ホスト (ydkd-xnu) が同じ simd.c で動かす (host ops の a64_simd)
 */
#define A64_KERNEL 1
#include "../a64/interp.c"

#include <ydk_xnu/host.h>
extern const struct ydk_host_ops *ydk_host;

/* 浮動小数点と NEON のデータ処理: ホストに頼む (host ops 版 48。カーネルは -msoft-float で、XMM を切り替えで保存しない) */
enum a64_stop
a64_simd(struct a64_cpu *cpu, uint32_t i)
{
	if (ydk_host->a64_simd == NULL)
		return A64_UNDEF;
	return (enum a64_stop)ydk_host->a64_simd(cpu, i);
}
