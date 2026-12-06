/*
 * SPDX-License-Identifier: MIT
 * ログ。標準エラーに "ydkx: " を付けて 1 行ずつ出す。
 */
#include <stdarg.h>
#include <stdio.h>
#include "core.h"

int core_verbose;

void core_log(const char *fmt, ...)
{
	char buf[1024];
	va_list ap;
	va_start(ap, fmt);
	int n = vsnprintf(buf, sizeof buf - 1, fmt, ap);
	va_end(ap);
	if (n < 0)
		return;
	if (n > (int)sizeof buf - 2)
		n = (int)sizeof buf - 2;
	buf[n++] = '\n';
	DWORD w;
	/* ゲストの write と混ざらないよう、1 回の WriteFile で出す */
	WriteFile(GetStdHandle(STD_ERROR_HANDLE), "ydkx: ", 6, &w, NULL);
	WriteFile(GetStdHandle(STD_ERROR_HANDLE), buf, (DWORD)n, &w, NULL);
}
