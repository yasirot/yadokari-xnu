/*
 * SPDX-License-Identifier: MIT
 *
 * yadokari-xnu の arch 層: GPU (ydkd-xnu の --gpu。host ops 版 29 の gpu_*。Metal の段 1、internal/design/metal-stage1.md)。
 *
 * yadokari-xnu の PCI の kext (src/kexts/ydkpci。偽の PCI の bridge と、reims-graphics の装置の nub) が呼ぶ。
 * - 設定空間の読み書きと BAR の物理番地はホストが持つ (hostgpu.c)
 * - 割り込み: ホストは装置が割り込みを上げるたびに gpu_mailbox を増やして CPU 0 を起こす。arch 層は割り込みを許すたびに
 *   (idle_ydk.c の ydk_timer_check) 数を見て、変わっていれば kext が登録した handler を割り込みの文脈で呼ぶ (本物の
 *   MSI-X の割り込みと同じく、reims の IOFilterInterruptEventSource の filter が割り込みの文脈で走る)
 * - Metal の門: 起動の引数 ydk_gpu=1 が無ければ、ホストに装置があっても無いとする (今と同じ起動)
 * kext からはカーネルの記号として見えるように、KPI の symbol set (com.apple.kpi.libkern。tools/wsl/mkkexts.py) に載せる
 */
#include <stdint.h>
#include <pexpert/pexpert.h>
#include <ydk_xnu/host.h>

extern const struct ydk_host_ops *ydk_host;

int ydk_gpu_present(void);
void ydk_gpu_bars(uint64_t out[4]);
uint32_t ydk_gpu_cfg_read(uint32_t off, uint32_t width);
void ydk_gpu_cfg_write(uint32_t off, uint32_t width, uint32_t value);
void ydk_gpu_set_handler(void (*fn)(void *arg), void *arg);
int ydk_gpu_pending(void);
void ydk_gpu_intr(void);

static int gate = -1; /* 起動の引数 ydk_gpu (-1 = まだ読んでいない) */
static int32_t intr_seen;
static void (*volatile handler)(void *);
static void *volatile handler_arg;

int
ydk_gpu_present(void)
{
	if (ydk_host->version < 29 || !ydk_host->gpu_present || !ydk_host->gpu_mailbox || !ydk_host->gpu_cfg) {
		return 0;
	}
	if (gate < 0) {
		int v = 0;
		gate = PE_parse_boot_argn("ydk_gpu", &v, sizeof(v)) && v != 0;
	}
	return gate;
}

void
ydk_gpu_bars(uint64_t out[4])
{
	for (int i = 0; i < 4; i++) {
		out[i] = ydk_gpu_present() ? ydk_host->gpu_bars[i] : 0;
	}
}

uint32_t
ydk_gpu_cfg_read(uint32_t off, uint32_t width)
{
	return ydk_gpu_present() ? ydk_host->gpu_cfg(0, off, width, 0) : 0xffffffffu;
}

void
ydk_gpu_cfg_write(uint32_t off, uint32_t width, uint32_t value)
{
	if (ydk_gpu_present()) {
		(void)ydk_host->gpu_cfg(1, off, width, value);
	}
}

/* 割り込みの handler を登録する (fn が NULL なら外す)。登録の前に上がった分は捨てる */
void
ydk_gpu_set_handler(void (*fn)(void *arg), void *arg)
{
	handler = NULL;
	handler_arg = arg;
	if (fn != NULL && ydk_gpu_present()) {
		intr_seen = *ydk_host->gpu_mailbox;
	}
	handler = fn;
}

/* idle_ydk.c から: 上がった割り込みがあるか */
int
ydk_gpu_pending(void)
{
	return ydk_host->version >= 29 && ydk_host->gpu_mailbox != NULL && handler != NULL &&
	       *ydk_host->gpu_mailbox != intr_seen;
}

/* idle_ydk.c から (割り込みの文脈): 登録された handler を 1 回呼ぶ (その間に上がった分は次に配る) */
void
ydk_gpu_intr(void)
{
	/* 2 つの CPU が同時に見つけることがある: 数を進めた方だけが配る */
	const int32_t now = *ydk_host->gpu_mailbox;
	if (__atomic_exchange_n(&intr_seen, now, __ATOMIC_ACQ_REL) == now) {
		return;
	}
	void (*fn)(void *) = handler;
	if (fn != NULL) {
		fn(handler_arg);
	}
}
