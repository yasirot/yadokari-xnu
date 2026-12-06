/*
 * SPDX-License-Identifier: MIT
 *
 * yadokari-xnu の arch 層: kprintf。XNU の pexpert/i386/pe_kprintf.c の代わり (記号は同じものを定義する)。
 *
 * 書式は XNU の機種に依らない _doprnt_log (osfmk/kern/printf.c) で作り、1 行ずつホストの write に渡す。
 * x86 の版はシリアルポート (in / out の命令) か画面に出すが、ユーザーモードではどちらも使えない。
 * 行のバッファは CPU ごと (ほかの CPU の kprintf と混ざらないように。書式の処理はブロックしないので、kprintf の途中で
 * スレッドがほかの CPU に移ることは無い)。
 */
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <pexpert/pexpert.h>
#include <ydk_xnu/host.h>

extern const struct ydk_host_ops *ydk_host;
/* osfmk/kern/printf.c。pexpert のフラグでは osfmk の内部のヘッダ (kern/misc_protos.h) が見えないので、ここで宣言する */
extern void _doprnt_log(const char *fmt, va_list *argp, void (*putc)(char), int radix);

/* pe_kprintf.c が定義していた変数 (ほかのファイルが参照する) */
typedef void (*PE_kputc_t)(char);
PE_kputc_t PE_kputc;
bool disable_serial_output = false;
bool disable_iolog_serial_output = false;
bool enable_dklog_serial_output = false;

/* 今の CPU の番号 (mp_ydk.c。pexpert のフラグでは cpu_data が見えない) */
extern int ydk_cpu_number(void);
static struct {
	char line[256];
	unsigned int len;
} lines[YDK_MAX_CPUS];

static void flush_line(void)
{
	__typeof__(lines[0]) *l = &lines[ydk_cpu_number()];
	if (l->len && ydk_host)
		ydk_host->write(l->line, l->len);
	l->len = 0;
}

static void ydk_kputc(char c)
{
	__typeof__(lines[0]) *l = &lines[ydk_cpu_number()];
	l->line[l->len++] = c;
	if (c == '\n' || l->len == sizeof l->line)
		flush_line();
}

void
kprintf(const char *fmt, ...)
{
	va_list ap;
	if (disable_serial_output)
		return;
	va_start(ap, fmt);
	_doprnt_log(fmt, &ap, ydk_kputc, 16);
	va_end(ap);
}

/* arch 層の中だけで使う (machine_routines.c の panic)。disable_serial_output を見ずに必ず出す */
void ydk_kvprintf(const char *fmt, va_list *ap);
void
ydk_kvprintf(const char *fmt, va_list *ap)
{
	_doprnt_log(fmt, ap, ydk_kputc, 16);
}

void ydk_kprintf_raw(const char *fmt, ...);
void
ydk_kprintf_raw(const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	_doprnt_log(fmt, &ap, ydk_kputc, 16);
	va_end(ap);
}

/* 途中まで溜めた行を出す (panic の前に、書きかけの行を混ぜないため) */
void ydk_kprintf_flush(void);
void
ydk_kprintf_flush(void)
{
	if (lines[ydk_cpu_number()].len) {
		ydk_kputc('\n');
	}
}

void kprintf_break_lock(void);
void
kprintf_break_lock(void)
{
}

/* 起動の表から呼ばれる初期化。PE_kputc を ydk_kputc にする (console のほうからも使われる) */
void PE_init_kprintf(void);
void
PE_init_kprintf(void)
{
	PE_kputc = ydk_kputc;
}
