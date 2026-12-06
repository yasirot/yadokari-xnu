/*
 * SPDX-License-Identifier: MIT
 *
 * yadokari-xnu の arch 層: SMC のポート (ydkd-xnu の --smc-keys=ファイル。host ops 版 25 の smc_present / smc_io)。
 *
 * yadokari-xnu の SMC の kext (src/kexts/ydksmc) が、ACPI の SMC の装置 (APP0001) の I/O ポートの読み書きをここに
 * 渡す。本物の AppleSMC.kext はその装置の上に載り、ポートの手順で鍵を読み書きする。SMC の石 (手順と鍵の表) はホスト
 * (src/ydkd-xnu/hostsmc.c) にあり、ここは取り次ぐだけ。kext からはカーネルの記号として見えるように、KPI の
 * symbol set (com.apple.kpi.libkern。tools/wsl/mkkexts.py) に載せる
 */
#include <stddef.h>
#include <stdint.h>
#include <ydk_xnu/host.h>

extern const struct ydk_host_ops *ydk_host;

int ydk_smc_present(void);
uint32_t ydk_smc_io(uint32_t port, int write, uint32_t value);

int
ydk_smc_present(void)
{
	return ydk_host->version >= 25 && ydk_host->smc_present && ydk_host->smc_io != NULL;
}

/* port は基からのずれ (0〜YDK_SMC_NPORTS-1)。読みは値 (8 ビット)、書きは 0。SMC が無ければ読みは 0xff */
uint32_t
ydk_smc_io(uint32_t port, int write, uint32_t value)
{
	if (!ydk_smc_present() || port >= YDK_SMC_NPORTS) {
		return write ? 0 : 0xff;
	}
	return ydk_host->smc_io(port, write ? 1u : 0u, value);
}
