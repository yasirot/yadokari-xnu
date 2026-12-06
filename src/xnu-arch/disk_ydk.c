/*
 * SPDX-License-Identifier: MIT
 *
 * yadokari-xnu の arch 層: ディスク (ydkd-xnu の --disk=ファイル。host ops 版 15 の disks / disk_io、版 23 の disk_unmap)。
 * yadokari-xnu のディスクの kext (src/kexts/ydkdisk、IOBlockStorageDevice) がこれを呼ぶ。kext からはカーネルの
 * 記号として見えるように、KPI の symbol set (com.apple.kpi.libkern。tools/wsl/mkkexts.py) に載せる
 */
#include <stddef.h>
#include <stdint.h>
#include <ydk_xnu/host.h>
#include <ydk_xnu/window.h>

extern const struct ydk_host_ops *ydk_host;

uint32_t ydk_disk_count(void);
uint64_t ydk_disk_size(uint32_t idx);
int ydk_disk_readonly(uint32_t idx);
int ydk_disk_io(uint32_t idx, int write, uint64_t off, void *buf, uint64_t len);
int ydk_disk_can_unmap(uint32_t idx);
int ydk_disk_unmap(uint32_t idx, uint64_t off, uint64_t len);

uint32_t
ydk_disk_count(void)
{
	return ydk_host->ndisks;
}

uint64_t
ydk_disk_size(uint32_t idx)
{
	return idx < ydk_host->ndisks ? ydk_host->disks[idx].size : 0;
}

int
ydk_disk_readonly(uint32_t idx)
{
	return idx < ydk_host->ndisks ? (int)ydk_host->disks[idx].readonly : 1;
}

/* buf はカーネルの番地 (窓の形のポインタ)。ホストにはホストの番地で渡す。0 か -1 */
int
ydk_disk_io(uint32_t idx, int write, uint64_t off, void *buf, uint64_t len)
{
	return ydk_host->disk_io(idx, write ? 1u : 0u, off, ydk_host_addr((unsigned long long)(uintptr_t)buf), len);
}

/* 版 23: 使わなくなった所を返せるか (書けて、ホストのファイルが疎) */
int
ydk_disk_can_unmap(uint32_t idx)
{
	return idx < ydk_host->ndisks && !ydk_host->disks[idx].readonly && (ydk_host->disks[idx].flags & YDK_HDISK_UNMAP) &&
	       ydk_host->disk_unmap != NULL;
}

/* 版 23: off から len バイトを返す (ホストのファイルの穴にする)。0 か -1 */
int
ydk_disk_unmap(uint32_t idx, uint64_t off, uint64_t len)
{
	if (!ydk_disk_can_unmap(idx)) {
		return -1;
	}
	return ydk_host->disk_unmap(idx, off, len);
}
