/*
 * SPDX-License-Identifier: MIT
 *
 * E10 段取り 3: gstramp.c の gs_plan が作るトランポリンを XED で逆アセンブルして目で確かめる (CPU で走らせる差分試験は
 * 段取り 4)。引数は命令のバイト列 (16 進)。
 *   gcc -O2 -o gsxed gsxed.c ../../src/ydkd-xnu/gstramp.c -I$XED/obj/wkit/include $XED/obj/wkit/lib/libxed.a
 *   gsxed 650f280425a0000000 65660f7f0c25a0000000 ...
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../../src/ydkd-xnu/gstramp.h"
#include "xed/xed-interface.h"

static void dis(const uint8_t *p, int n)
{
	int i = 0;
	while (i < n) {
		xed_decoded_inst_t x;
		xed_decoded_inst_zero(&x);
		xed_decoded_inst_set_mode(&x, XED_MACHINE_MODE_LONG_64, XED_ADDRESS_WIDTH_64b);
		if (xed_decode(&x, p + i, (unsigned)(n - i > 15 ? 15 : n - i)) != XED_ERROR_NONE) {
			printf("    +%2d: (デコードできない) %02x\n", i, p[i]);
			i++;
			continue;
		}
		char buf[128];
		xed_format_context(XED_SYNTAX_ATT, &x, buf, sizeof buf, 0, 0, 0);
		int l = (int)xed_decoded_inst_get_length(&x);
		printf("    +%2d: ", i);
		for (int k = 0; k < 12; k++)
			printf(k < l ? "%02x" : "  ", p[i + k]);
		printf("  %s\n", buf);
		i += l;
	}
}

int main(int argc, char **argv)
{
	xed_tables_init();
	static const char *kinds[] = {"書き換えない", "速い形", "汎用の形", "int3"};
	for (int a = 1; a < argc; a++) {
		uint8_t p[16], t[GS_TRAMP_MAX + 5];
		int n = 0, tl = 0;
		for (const char *s = argv[a]; s[0] && s[1] && n < 16; s += 2) {
			char h[3] = {s[0], s[1], 0};
			p[n++] = (uint8_t)strtoul(h, NULL, 16);
		}
		int k = gs_plan(p, n, t, &tl);
		printf("%s: %s、TSD の形 %d\n  元:\n", argv[a], kinds[k], gs_tsd_shaped(p, n));
		dis(p, n);
		if (tl) {
			printf("  トランポリン (%d バイト、戻りの jmp は含めない):\n", tl);
			dis(t, tl);
		}
	}
	return 0;
}
