/*
 * SPDX-License-Identifier: MIT
 *
 * term.c の試験 (ホストで走る): gcc -Wall -Wextra -o term_test term_test.c term.c && ./term_test
 */
#include "term.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int bad, total;
static char reply[256];

static void
on_reply(void *ctx, const char *b, size_t n)
{
	(void)ctx;
	size_t at = strlen(reply);
	if (at + n < sizeof(reply)) {
		memcpy(reply + at, b, n);
		reply[at + n] = 0;
	}
}

static void
row_text(const struct term *t, int row, char *out)
{
	int n;
	const struct term_cell *c = term_line(t, row, &n);
	size_t k = 0;
	for (int i = 0; i < n; i++) {
		uint32_t ch = c[i].ch ? c[i].ch : ' ';
		if (c[i].width == 0) {
			continue;
		}
		if (ch < 0x80) {
			out[k++] = (char)ch;
		} else {
			k += (size_t)sprintf(out + k, "<%x>", ch);
		}
		if (c[i].comb) {
			k += (size_t)sprintf(out + k, "+<%x>", c[i].comb);
		}
	}
	while (k > 0 && out[k - 1] == ' ') {
		k--;
	}
	out[k] = 0;
}

static void
check(const char *name, struct term *t, int row, const char *want)
{
	char b[4096];
	row_text(t, row, b);
	total++;
	if (strcmp(b, want) != 0) {
		bad++;
		printf("BAD %s: 行 %d = \"%s\" (期待 \"%s\")\n", name, row, b, want);
	}
}

static void
check_at(const char *name, struct term *t, int row, int col)
{
	int r, c;
	term_cursor(t, &r, &c);
	total++;
	if (r != row || c != col) {
		bad++;
		printf("BAD %s: カーソル %d,%d (期待 %d,%d)\n", name, r, c, row, col);
	}
}

static void
check_true(const char *name, bool ok)
{
	total++;
	if (!ok) {
		bad++;
		printf("BAD %s\n", name);
	}
}

static struct term *
with(int rows, int cols, const char *s)
{
	struct term *t = term_new(rows, cols, on_reply, NULL);
	reply[0] = 0;
	/* 1 バイトずつ渡しても同じになること */
	for (const char *p = s; *p; p++) {
		term_feed(t, p, 1);
	}
	return t;
}

int
main(void)
{
	struct term *t = with(4, 10, "hello\r\nworld\b\bXY\r\n\tT");
	check("基本", t, 0, "hello");
	check("戻す", t, 1, "worXY");
	check("tab", t, 2, "        T");
	check_at("基本", t, 2, 9);
	term_free(t);

	t = with(3, 5, "abcdefg");
	check("折り返し", t, 0, "abcde");
	check("折り返し", t, 1, "fg");
	term_free(t);

	t = with(3, 5, "abcde\r\nX");
	check("端での改行は 1 回", t, 1, "X");
	term_free(t);

	t = with(2, 8, "1\r\n2\r\n3\r\n4");
	check("流れる", t, 0, "3");
	check("流れる", t, 1, "4");
	check("履歴", t, -1, "2");
	check("履歴", t, -2, "1");
	check_true("履歴の数", term_history(t) == 2);
	term_free(t);

	t = with(4, 10, "aaaaaaaaaa\r\nbbbbbbbbbb\r\ncccccccccc\033[2;4H\033[K\033[1;3H\033[1K\033[3;5H\033[J");
	check("EL 1", t, 0, "   aaaaaaa");
	check("EL 0", t, 1, "bbb");
	check("ED 0", t, 2, "cccc");
	term_free(t);

	t = with(3, 10, "abcdef\033[1;3H\033[2P\033[1;2H\033[3@Z\033[1;9H\033[99X");
	check("DCH と ICH", t, 0, "aZ  bef");
	term_free(t);

	t = with(5, 6, "1\r\n2\r\n3\r\n4\r\n5\033[2;4r\033[2;1H\033[L\033[4;1H\n\033[r");
	check("範囲の外は残る", t, 0, "1");
	check("範囲の中", t, 1, "2");
	check("範囲の中", t, 2, "3");
	check("範囲の中", t, 3, "");
	check("範囲の外は残る", t, 4, "5");
	check_true("範囲の中の流れは履歴に入れない", term_history(t) == 0);
	term_free(t);

	t = with(3, 10, "\xe3\x81\x82\xe3\x81\x84x\xe3\x81\x8b\xe3\x82\x99\033[1;2H!");
	check("全角の右半分に書く", t, 0, " !<3044>x<304b>+<3099>");
	term_free(t);

	t = with(2, 5, "abcd\xe3\x81\x82");
	check("全角の折り返し", t, 0, "abcd");
	check("全角の折り返し", t, 1, "<3042>");
	term_free(t);

	t = with(2, 10, "a\xff" "b\xe3\x81" "c\xc0\xaf");
	check("壊れた UTF-8", t, 0, "a<fffd>b<fffd>c<fffd><fffd>");
	term_free(t);

	t = with(3, 10, "main\033[?1049h\033[Halt\033[?25l");
	check("別画面", t, 0, "alt");
	int r, c;
	check_true("カーソルを隠す", !term_cursor(t, &r, &c));
	check_true("別画面に履歴は無い", term_history(t) == 0);
	term_feed(t, "\033[?1049l\033[?25h", 14);
	check("戻る", t, 0, "main");
	check_at("戻る", t, 0, 4);
	term_free(t);

	t = with(3, 20, "\033[1;31;44mA\033[0;38;5;208mB\033[38;2;1;2;3mC\033[7mD\033[mE");
	int n;
	const struct term_cell *l = term_line(t, 0, &n);
	check_true("SGR A", l[0].attr == TERM_BOLD && l[0].fg == (TERM_PAL | 1) && l[0].bg == (TERM_PAL | 4));
	check_true("SGR B", l[1].attr == 0 && l[1].fg == (TERM_PAL | 208) && l[1].bg == 0);
	check_true("SGR C", l[2].fg == (TERM_RGB | 0x010203));
	check_true("SGR D", l[3].attr == TERM_INVERSE);
	check_true("SGR E", l[4].attr == 0 && l[4].fg == 0);
	check_true("256 色", term_rgb(TERM_PAL | 208, 0) == 0xff8700 && term_rgb(0, 0xabcdef) == 0xabcdef);
	term_free(t);

	t = with(5, 20, "\033[3;7H\033[6n\033[5n\033[c");
	check_true("返事", strcmp(reply, "\033[3;7R\033[0n\033[?6c") == 0);
	term_free(t);

	t = with(3, 20, "\033]0;title\007A\033]2;x\033\\B\033P1$q\033\\C\033(0qx\033(BD");
	check("題名は読み捨てる", t, 0, "ABC<2500><2502>D");
	term_free(t);

	t = with(4, 6, "1\r\n2\r\n3\r\n$");
	term_resize(t, 2, 4);
	check("低くする", t, 0, "3");
	check("低くする", t, 1, "$");
	check("低くする", t, -1, "2");
	check_at("低くする", t, 1, 1);
	term_resize(t, 5, 30);
	check("高くする", t, 1, "$");
	term_free(t);

	/* でたらめを流しても、枠の外を触らない (-fsanitize か番兵で見る)。カーソルは必ず画面の中 */
	srand(1);
	t = term_new(7, 13, on_reply, NULL);
	bool in = true;
	for (int i = 0; i < 2000000; i++) {
		static const char pool[] = "\033\033\033[[[[;;;?0123456789ABCDEFGHJKLMPSTXYZ@`abcdefhlmnrsu78(0\r\n\b\t \xe3\x81\x82\xf0\x9f\x98\x80\xcc\x81z";
		term_feed(t, &pool[(size_t)rand() % (sizeof(pool) - 1)], 1);
		if (i % 997 == 0) {
			term_resize(t, 1 + rand() % 20, 2 + rand() % 40);
		}
		term_cursor(t, &r, &c);
		in = in && r >= 0 && r < term_rows(t) && c >= 0 && c < term_cols(t);
		reply[0] = 0;
	}
	check_true("でたらめ", in);
	term_free(t);

	printf("%d 件中 %d 件が違う\n", total, bad);
	return bad != 0;
}
