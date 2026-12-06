/*
 * SPDX-License-Identifier: MIT
 *
 * yadokari-xnu の arch 層: ネットワーク (ydkd-xnu の --net。host ops 版 21 の net_*。internal/design/network.md)。
 *
 * yadokari-xnu の Ethernet の kext (src/kexts/ydkethernet、IOEthernetController の子クラス) が呼ぶ。入力 (input_ydk.c)
 * と同じ形: ホストはゲストへのフレームを溜めるたびに net_mailbox の数を増やして CPU 0 を起こし、arch 層は割り込みを
 * 許すたびに (idle_ydk.c の ydk_timer_check) 数を見て、変わっていれば kext の受け取りのスレッドを起こす。
 * kext からはカーネルの記号として見えるように、KPI の symbol set (com.apple.kpi.libkern。tools/wsl/mkkexts.py) に載せる
 */
#include <stdint.h>
#include <string.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <ydk_xnu/host.h>
#include <ydk_xnu/window.h>

extern const struct ydk_host_ops *ydk_host;

int ydk_net_present(void);
void ydk_net_mac(uint8_t mac[6]);
int ydk_net_send(const void *frame, uint32_t len);
int ydk_net_recv(void *buf, uint32_t size);
void ydk_net_wait(void);
int ydk_net_pending(void);
void ydk_net_intr(void);

static int ydk_net_event_chan;
static int32_t intr_seen;
static volatile int32_t consumer_seen;

int
ydk_net_present(void)
{
	return ydk_host->version >= 21 && ydk_host->net_present && ydk_host->net_mailbox && ydk_host->net_send &&
	       ydk_host->net_recv;
}

void
ydk_net_mac(uint8_t mac[6])
{
	memcpy(mac, ydk_host->net_mac, 6);
}

/* フレームを 1 つホストへ (写して戻る)。0 か -1 (輪が一杯、大きすぎる) */
int
ydk_net_send(const void *frame, uint32_t len)
{
	if (!ydk_net_present()) {
		return -1;
	}
	return ydk_host->net_send(ydk_host_addr((unsigned long long)(uintptr_t)frame), len);
}

/* 届いたフレームを 1 つ buf に写す。長さ (無ければ 0、buf に入らなければ捨てて -1)。待たない */
int
ydk_net_recv(void *buf, uint32_t size)
{
	if (!ydk_net_present()) {
		return 0;
	}
	/* 先に数を読む: 読んだ後に届いたものは数が変わるので、ydk_net_wait が眠らない */
	int32_t seq = *ydk_host->net_mailbox;
	int32_t n = ydk_host->net_recv(ydk_host_addr((unsigned long long)(uintptr_t)buf), size);
	if (n == 0) {
		consumer_seen = seq;
	}
	return n;
}

/* 次のフレームが届くまで待つ (ydk_net_recv が 0 を返した後に呼ぶ)。スレッドの文脈から */
void
ydk_net_wait(void)
{
	if (!ydk_net_present()) {
		return;
	}
	assert_wait((event_t)&ydk_net_event_chan, THREAD_UNINT);
	if (*ydk_host->net_mailbox != consumer_seen) {
		clear_wait(current_thread(), THREAD_AWAKENED);
		return;
	}
	thread_block(THREAD_CONTINUE_NULL);
}

/* idle_ydk.c から: 届いたフレームがあるか (割り込みとして配るか) */
int
ydk_net_pending(void)
{
	return ydk_host->version >= 21 && ydk_host->net_mailbox != NULL && *ydk_host->net_mailbox != intr_seen;
}

/* idle_ydk.c から (割り込みの文脈): 待っている受け取りのスレッドを起こす */
void
ydk_net_intr(void)
{
	intr_seen = *ydk_host->net_mailbox;
	thread_wakeup((event_t)&ydk_net_event_chan);
}
