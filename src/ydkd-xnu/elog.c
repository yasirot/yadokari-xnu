/* SPDX-License-Identifier: MIT */
/* 標準エラーへの 1 回の書き出し (elog.h) */
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include "elog.h"

void veprintf(const char *fmt, va_list ap)
{
	/*
	 * ほとんどの行はスタックの 4 KB に収まる。収まらない時だけ malloc する (落ちた時の文は短いので、ヒープの錠を持った
	 * まま落ちたスレッドの後でもここで止まりにくい)
	 */
	char sbuf[4096];
	va_list ap2;
	va_copy(ap2, ap);
	int n = vsnprintf(sbuf, sizeof sbuf, fmt, ap2);
	va_end(ap2);
	if (n <= 0)
		return;
	char *p = sbuf;
	if ((size_t)n >= sizeof sbuf) {
		char *h = malloc((size_t)n + 1);
		if (h && vsnprintf(h, (size_t)n + 1, fmt, ap) == n)
			p = h;
		else {
			free(h);
			n = (int)sizeof sbuf - 1;
		}
	}
	DWORD w;
	WriteFile(GetStdHandle(STD_ERROR_HANDLE), p, (DWORD)n, &w, NULL);
	if (p != sbuf)
		free(p);
}

void eprintf(const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	veprintf(fmt, ap);
	va_end(ap);
}
