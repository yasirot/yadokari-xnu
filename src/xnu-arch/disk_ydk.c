/*
 * SPDX-License-Identifier: MIT
 *
 * yadokari-xnu の arch 層: ディスク (ydkd-xnu の --disk=ファイル。host ops 版 15 の disks / disk_io、版 23 の disk_unmap)。
 * yadokari-xnu のディスクの kext (src/kexts/ydkdisk、IOBlockStorageDevice) がこれを呼ぶ。kext からはカーネルの
 * 記号として見えるように、KPI の symbol set (com.apple.kpi.libkern。tools/wsl/mkkexts.py) に載せる
 */
#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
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

/*
 * 調べるため (起動の引数 ydk_diskwho=1。12-08、todo の coldlaunch): 読みを、その時に走っていた process の名前ごとに数える
 * (回数とバイト)。1 回の起動でゲストが読む量が 12-04 の 1.6 GB から 24 GB に増えていて、誰が読んでいるかを分ける。
 * 先読み (cluster の非同期の読み) などはカーネルのスレッドから来るので kernel_task に入る。システム終了の時に ydk_diskwho_print。
 * 注意: 名前は当てにならない (12-08 に usbmuxd が 1 GB と出たが、ゲストの lsof と fs_usage では読んでいなかった)。合計の回数と
 * バイトは使える。どのファイルかはゲストの fs_usage -f diskio で見る
 */
extern void proc_selfname(char *buf, int size);
extern int PE_parse_boot_argn(const char *arg_string, void *arg_ptr, int max_arg);
extern void kprintf(const char *fmt, ...);
#define DW_N 96
static struct {
	char name[32];
	uint64_t n, bytes;
} dw[DW_N];
static volatile int dw_lock, dw_on = -1;

static void
dw_count(uint64_t len)
{
	if (dw_on < 0) {
		int v = 0;
		(void)PE_parse_boot_argn("ydk_diskwho", &v, sizeof(v));
		dw_on = v;
	}
	if (dw_on <= 0) {
		return;
	}
	char name[32] = {0};
	proc_selfname(name, sizeof(name));
	while (__atomic_exchange_n(&dw_lock, 1, __ATOMIC_ACQUIRE)) {
		__builtin_ia32_pause();
	}
	int i;
	for (i = 0; i < DW_N - 1 && dw[i].name[0]; i++) {
		if (__builtin_strcmp(dw[i].name, name) == 0) {
			break;
		}
	}
	if (!dw[i].name[0]) {
		__builtin_memcpy(dw[i].name, name, sizeof(name));
	}
	dw[i].n++;
	dw[i].bytes += len;
	__atomic_store_n(&dw_lock, 0, __ATOMIC_RELEASE);
}

void ydk_diskwho_print(void);
void
ydk_diskwho_print(void)
{
	if (dw_on <= 0) {
		return;
	}
	uint64_t done[DW_N] = {0};
	for (int k = 0; k < 25; k++) {
		int best = -1;
		for (int i = 0; i < DW_N && dw[i].name[0]; i++) {
			if (!done[i] && (best < 0 || dw[i].bytes > dw[best].bytes)) {
				best = i;
			}
		}
		if (best < 0) {
			break;
		}
		done[best] = 1;
		kprintf("ydk_diskwho: %-24s 読み %llu 回、%llu MB\n", dw[best].name, (unsigned long long)dw[best].n,
		    (unsigned long long)(dw[best].bytes >> 20));
	}
}

/* buf はカーネルの番地 (窓の形のポインタ)。ホストにはホストの番地で渡す。0 か -1 */
int
ydk_disk_io(uint32_t idx, int write, uint64_t off, void *buf, uint64_t len)
{
	if (!write) {
		dw_count(len);
	}
	uint64_t hbuf = ydk_host_addr((unsigned long long)(uintptr_t)buf);
	return ydk_host->disk_io(idx, write ? 1u : 0u, off, hbuf, len);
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
