/* SPDX-License-Identifier: MIT */
/*
 * yadokari-xnu: clang は Darwin のターゲットで memset(p, 0, n) を __bzero の呼び出しに置き換えることがある
 * (Darwin の libc にある)。volatile で書く (memset に戻されて自分を呼ばないように)
 */
#include <stddef.h>

void __bzero(void *s, size_t n)
{
	volatile unsigned char *p = s;
	while (n--)
		*p++ = 0;
}
