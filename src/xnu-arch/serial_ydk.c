/*
 * SPDX-License-Identifier: MIT
 *
 * yadokari-xnu の arch 層: シリアルのコンソール (pexpert/i386/pe_serial.c の置き換え)。
 *
 * 本物の x86 では UART (I/O ポートや LPSS) を叩く。ここには UART が無いので、ホストのコンソールにつなぐ。
 * - 出力 (serial_putc): XNU のコンソール (console_write から _cnputc、/dev/console と km の tty) の文字を、行ごとに
 *   まとめてホストの write に出す。プロンプトのように改行の無い出力も見えるよう、入力を見に来たとき
 *   (serial_getc) にも出す
 * - 入力 (serial_getc): ホストの標準入力から 1 文字 (無ければ -1)。XNU のシリアルのキーボードのスレッド
 *   (serial_keyboard_poll。boot.c が serialmode に入力を入れる) が 16ms ごとに見て、cons_cinput で tty に入れる
 */
#include <stdint.h>
#include <stdbool.h>
#include <ydk_xnu/host.h>

extern const struct ydk_host_ops *ydk_host;

/* 溜め置きは全部の CPU で 1 つ (改行の無いプロンプトを、入力を待つ CPU が書き出せるように)。錠で守る */
static char outbuf[256];
static unsigned outlen;
static volatile int outlock;

static void
out_lock(void)
{
	while (__atomic_exchange_n(&outlock, 1, __ATOMIC_ACQUIRE)) {
		__builtin_ia32_pause();
	}
}

static void
out_unlock(void)
{
	__atomic_store_n(&outlock, 0, __ATOMIC_RELEASE);
}

static void
flush_out(void)
{
	if (outlen) {
		ydk_host->write(outbuf, outlen);
		outlen = 0;
	}
}

int serial_init(void);
int
serial_init(void)
{
	return 1;
}

void lpss_uart_enable(bool on_off);
void
lpss_uart_enable(bool on_off)
{
	(void)on_off;
}

void serial_putc(char c);
void
serial_putc(char c)
{
	out_lock();
	outbuf[outlen++] = c;
	if (c == '\n' || outlen == sizeof(outbuf)) {
		flush_out();
	}
	out_unlock();
}

/*
 * コンソールの文字は起動の画面 (--fb) にも描く。XNU のコンソールは 1 つ (cons_ops_index) で、boot.c がシリアルに
 * しているので、ここから画面の文字の口 (vcputc_options) も呼ぶ。描くのは文字の画面が有効な時だけ (-v で arch 層が
 * boot_args の Video を FB_TEXT_MODE にした時。本物の boot.efi と同じ。グラフィックスの起動や、IOFramebuffer が
 * 画面を取った後は何もしない)
 */
extern void vcputc_options(char c, bool poll);
void serial_putc_options(char c, bool poll);
void
serial_putc_options(char c, bool poll)
{
	serial_putc(c);
	vcputc_options(c, poll);
}

int serial_getc(void);
int
serial_getc(void)
{
	out_lock();
	flush_out();
	out_unlock();
	return ydk_host->cons_getc();
}
