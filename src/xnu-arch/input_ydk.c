/*
 * SPDX-License-Identifier: MIT
 *
 * yadokari-xnu の arch 層: 入力 (ydkd-xnu の --fb のウィンドウのキーボードとマウス。host ops 版 19 の input_*)。
 *
 * 本物の Mac では、USB のキーボードとマウスの報告 (HID の report) が割り込みで届き、IOHIDFamily の IOHIDDevice の
 * handleReport に渡る。ここでは:
 * - ホストはウィンドウの入力を USB HID の usage と絶対の位置にして溜め、input_mailbox の数を増やして CPU 0 を起こす
 * - arch 層は割り込みを許すたびに (idle_ydk.c の ydk_timer_check) 数を見て、変わっていたら、割り込みとして待っている
 *   スレッドを起こす (ydk_input_intr)
 * - yadokari-xnu の入力の kext (src/kexts/ydkhid、IOHIDDevice の子クラス) のスレッドが ydk_input_next で受け取り、
 *   HID の report にして handleReport に渡す。無ければ ydk_input_wait で待つ
 * kext からはカーネルの記号として見えるように、KPI の symbol set (com.apple.kpi.libkern。tools/wsl/mkkexts.py) に載せる
 */
#include <stdint.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <ydk_xnu/host.h>

extern const struct ydk_host_ops *ydk_host;

int ydk_input_present(void);
int ydk_input_next(struct ydk_input_event *ev);
void ydk_input_wait(void);
int ydk_input_pending(void);
void ydk_input_intr(void);

/* 起こす印 (assert_wait の event) */
static int ydk_input_event_chan;
/* 割り込みの側が最後に見た数 */
static int32_t intr_seen;
/* 受け取る側が、最後に「空だった」と見た時の数 (ydk_input_next が受け取る前に読んだもの) */
static volatile int32_t consumer_seen;

int
ydk_input_present(void)
{
	return ydk_host->version >= 19 && ydk_host->input_present && ydk_host->input_mailbox && ydk_host->input_poll;
}

/* 溜まった入力を 1 つ受け取る。あれば 1、無ければ 0 (待たない) */
int
ydk_input_next(struct ydk_input_event *ev)
{
	if (!ydk_input_present()) {
		return 0;
	}
	/* 先に数を読む: 読んだ後に届いたものは数が変わるので、ydk_input_wait が眠らない */
	int32_t seq = *ydk_host->input_mailbox;
	if (ydk_host->input_poll(ev)) {
		return 1;
	}
	consumer_seen = seq;
	return 0;
}

/* 次の入力が届くまで待つ (ydk_input_next が 0 を返した後に呼ぶ)。スレッドの文脈から */
void
ydk_input_wait(void)
{
	if (!ydk_input_present()) {
		return;
	}
	assert_wait((event_t)&ydk_input_event_chan, THREAD_UNINT);
	if (*ydk_host->input_mailbox != consumer_seen) {
		clear_wait(current_thread(), THREAD_AWAKENED);
		return;
	}
	thread_block(THREAD_CONTINUE_NULL);
}

/* idle_ydk.c から: 届いた入力があるか (割り込みとして配るか) */
int
ydk_input_pending(void)
{
	return ydk_host->version >= 19 && ydk_host->input_mailbox != NULL && *ydk_host->input_mailbox != intr_seen;
}

/* idle_ydk.c から (割り込みの文脈): 待っている入力の kext のスレッドを起こす */
void
ydk_input_intr(void)
{
	intr_seen = *ydk_host->input_mailbox;
	thread_wakeup((event_t)&ydk_input_event_chan);
}
