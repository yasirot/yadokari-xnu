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
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <i386/cpu_number.h>
#include <i386/machine_routines.h>
#include <ydk_xnu/host.h>
#include <ydk_xnu/window.h>

extern const struct ydk_host_ops *ydk_host;
extern bool ydk_in_intr(int cpu);
extern int get_preemption_level(void);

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

/*
 * 非同期ディスク I/O (起動の引数 ydk_disk_async=1/2。host ops 版 37):
 * - 1: 読み書き両方ともホストのワーカーへ投げ、XNU スレッドは thread_block で vCPU を解放して待つ
 * - 2: 書き込みのみ非同期 (速いキャッシュヒットの読みは同期のまま、重い書き込みだけ vCPU を外す)
 */
#define DISK_ASYNC_SLOTS 64
struct disk_async_slot {
	volatile uint8_t inuse;
	volatile uint8_t done;
	int32_t ret;
};
static struct disk_async_slot disk_slots[DISK_ASYNC_SLOTS];
static volatile int32_t disk_intr_seen;
static int ydk_disk_async = -1;
static uint64_t disk_async_n, disk_async_fb;

int ydk_disk_pending(void);
int
ydk_disk_pending(void)
{
	return ydk_host->version >= 37 && ydk_host->disk_mailbox != NULL && *ydk_host->disk_mailbox != disk_intr_seen;
}

void ydk_disk_intr(void);
void
ydk_disk_intr(void)
{
	if (ydk_host->version < 37 || !ydk_host->disk_mailbox || !ydk_host->disk_io_poll) {
		return;
	}
	disk_intr_seen = *ydk_host->disk_mailbox;
	uint32_t tag = 0;
	int32_t ret = 0;
	while (ydk_host->disk_io_poll(&tag, &ret)) {
		if (tag < DISK_ASYNC_SLOTS) {
			disk_slots[tag].ret = ret;
			__atomic_store_n(&disk_slots[tag].done, 1, __ATOMIC_RELEASE);
			thread_wakeup((event_t)&disk_slots[tag]);
		}
	}
}

static int
disk_async_mode(void)
{
	if (ydk_disk_async < 0) {
		int v = 0;
		(void)PE_parse_boot_argn("ydk_disk_async", &v, sizeof(v));
		ydk_disk_async = v;
	}
	return ydk_disk_async;
}

void ydk_diskwho_print(void);
void
ydk_diskwho_print(void)
{
	if (ydk_disk_async > 0) {
		kprintf("ydk_disk: 非同期 I/O (ydk_disk_async=%d): 非同期 %llu 回、同期フォールバック %llu 回\n",
		    ydk_disk_async, (unsigned long long)disk_async_n, (unsigned long long)disk_async_fb);
	}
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
	int am = disk_async_mode();
	if (am > 0 && (am == 1 || write) && ydk_host->version >= 37 && ydk_host->disk_io_submit &&
	    ml_get_interrupts_enabled() && !ydk_in_intr(cpu_number()) && get_preemption_level() == 0) {
		int slot = -1;
		for (int i = 0; i < DISK_ASYNC_SLOTS; i++) {
			uint8_t zero = 0;
			if (__atomic_compare_exchange_n(&disk_slots[i].inuse, &zero, 1, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
				slot = i;
				break;
			}
		}
		if (slot >= 0) {
			__atomic_store_n(&disk_slots[slot].done, 0, __ATOMIC_RELEASE);
			struct ydk_disk_req req = {
				.tag = (uint32_t)slot,
				.idx = idx,
				.write = write ? 1u : 0u,
				.pad = 0,
				.off = off,
				.buf = hbuf,
				.len = len,
			};
			int32_t sr = ydk_host->disk_io_submit(&req);
			if (sr == 0) {
				__atomic_fetch_add(&disk_async_n, 1, __ATOMIC_RELAXED);
				while (!__atomic_load_n(&disk_slots[slot].done, __ATOMIC_ACQUIRE)) {
					assert_wait((event_t)&disk_slots[slot], THREAD_UNINT);
					if (__atomic_load_n(&disk_slots[slot].done, __ATOMIC_ACQUIRE)) {
						clear_wait(current_thread(), THREAD_AWAKENED);
						break;
					}
					thread_block(THREAD_CONTINUE_NULL);
				}
				int32_t r = disk_slots[slot].ret;
				__atomic_store_n(&disk_slots[slot].inuse, 0, __ATOMIC_RELEASE);
				return r;
			}
			__atomic_store_n(&disk_slots[slot].inuse, 0, __ATOMIC_RELEASE);
			if (sr != -2) {
				return sr;
			}
		}
		__atomic_fetch_add(&disk_async_fb, 1, __ATOMIC_RELAXED);
	}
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
