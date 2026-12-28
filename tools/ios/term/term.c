/* SPDX-License-Identifier: MIT */
#include "term.h"

void *malloc(size_t n);
void *calloc(size_t n, size_t m);
void free(void *p);
void *memmove(void *d, const void *s, size_t n);
void *memcpy(void *d, const void *s, size_t n);
int snprintf(char *s, size_t n, const char *fmt, ...);

#define HISTORY 2000
#define MAXPARAM 16

struct saved {
	int row, col;
	struct term_cell pen;
	bool g0;
};

struct histline {
	int n;
	struct term_cell c[];
};

struct term {
	int rows, cols;
	struct term_cell *main, *alt, *cur; /* rows * cols。cur は main か alt */
	bool *dirty;
	int row, col, top, bot; /* bot は範囲の最後の行 */
	bool wrap_next, autowrap, origin, visible, app_cursor, paste, insert, linedraw;
	struct term_cell pen;
	struct saved save[2];
	struct histline *hist[HISTORY];
	int hist_at, hist_n;
	/* 読み取り */
	enum { GROUND, ESC, ESC_SKIP, CHARSET, CSI, STRING, STRING_ESC } st;
	int param[MAXPARAM], nparam;
	char priv, inter;
	uint32_t u;
	int uleft;
	uint32_t umin;
	void (*reply)(void *, const char *, size_t);
	void *ctx;
};

static int
clampi(int v, int lo, int hi)
{
	return v < lo ? lo : v > hi ? hi : v;
}

static struct term_cell
blank(const struct term *t)
{
	return (struct term_cell){ .bg = t->pen.bg, .width = 1 };
}

static struct term_cell *
at(struct term *t, int row, int col)
{
	return &t->cur[(size_t)row * (size_t)t->cols + (size_t)col];
}

static void
touch(struct term *t, int a, int b)
{
	for (int r = a; r <= b; r++) {
		t->dirty[r] = true;
	}
}

static void
clear(struct term *t, int row, int from, int to) /* to は含まない */
{
	from = clampi(from, 0, t->cols);
	to = clampi(to, 0, t->cols);
	if (from >= to) {
		return;
	}
	struct term_cell b = blank(t);
	/* 全角の片方だけを消す時は、もう片方も空きにする */
	if (from > 0 && at(t, row, from)->width == 0) {
		*at(t, row, from - 1) = b;
	}
	if (to < t->cols && at(t, row, to)->width == 0) {
		*at(t, row, to) = b;
	}
	for (int c = from; c < to; c++) {
		*at(t, row, c) = b;
	}
	t->dirty[row] = true;
}

static void
push_history(struct term *t, const struct term_cell *line, int cols)
{
	int n = cols;
	while (n > 0 && line[n - 1].ch == 0 && line[n - 1].bg == 0) {
		n--;
	}
	struct histline *h = malloc(sizeof(*h) + (size_t)n * sizeof(h->c[0]));
	if (h == NULL) {
		return;
	}
	h->n = n;
	memcpy(h->c, line, (size_t)n * sizeof(h->c[0]));
	free(t->hist[t->hist_at]);
	t->hist[t->hist_at] = h;
	t->hist_at = (t->hist_at + 1) % HISTORY;
	if (t->hist_n < HISTORY) {
		t->hist_n++;
	}
}

static void
scroll_up(struct term *t, int top, int bot, int n, bool keep)
{
	n = clampi(n, 0, bot - top + 1);
	if (n == 0) {
		return;
	}
	for (int i = 0; keep && i < n; i++) {
		push_history(t, at(t, top + i, 0), t->cols);
	}
	memmove(at(t, top, 0), at(t, top, 0) + (size_t)n * (size_t)t->cols,
	    (size_t)(bot - top + 1 - n) * (size_t)t->cols * sizeof(struct term_cell));
	for (int r = bot - n + 1; r <= bot; r++) {
		struct term_cell b = blank(t);
		for (int c = 0; c < t->cols; c++) {
			*at(t, r, c) = b;
		}
	}
	touch(t, top, bot);
}

static void
scroll_down(struct term *t, int top, int bot, int n)
{
	n = clampi(n, 0, bot - top + 1);
	if (n == 0) {
		return;
	}
	memmove(at(t, top, 0) + (size_t)n * (size_t)t->cols, at(t, top, 0),
	    (size_t)(bot - top + 1 - n) * (size_t)t->cols * sizeof(struct term_cell));
	for (int r = top; r < top + n; r++) {
		struct term_cell b = blank(t);
		for (int c = 0; c < t->cols; c++) {
			*at(t, r, c) = b;
		}
	}
	touch(t, top, bot);
}

static void
move_to(struct term *t, int row, int col)
{
	t->dirty[t->row] = true;
	t->row = clampi(row, 0, t->rows - 1);
	t->col = clampi(col, 0, t->cols - 1);
	t->dirty[t->row] = true;
	t->wrap_next = false;
}

static void
line_feed(struct term *t)
{
	if (t->row == t->bot) {
		scroll_up(t, t->top, t->bot, 1, t->cur == t->main && t->top == 0);
		t->wrap_next = false;
	} else {
		move_to(t, t->row + 1, t->col);
	}
}

static void
reset(struct term *t)
{
	t->cur = t->main;
	t->pen = (struct term_cell){ .width = 1 };
	t->top = 0;
	t->bot = t->rows - 1;
	t->autowrap = t->visible = true;
	t->origin = t->app_cursor = t->paste = t->insert = t->linedraw = false;
	t->save[0] = t->save[1] = (struct saved){ .pen = t->pen };
	for (int r = 0; r < t->rows; r++) {
		clear(t, r, 0, t->cols);
	}
	move_to(t, 0, 0);
}

/* 文字の幅 (0、1、2)。端末で使う範囲だけの大まかな表 */
static int
char_width(uint32_t c)
{
	static const uint32_t zero[][2] = { { 0x300, 0x36f }, { 0x200b, 0x200f }, { 0x20d0, 0x20ff }, { 0x3099, 0x309a },
		{ 0xfe00, 0xfe0f }, { 0xfe20, 0xfe2f }, { 0xfeff, 0xfeff }, { 0xe0100, 0xe01ef } };
	static const uint32_t wide[][2] = { { 0x1100, 0x115f }, { 0x2e80, 0x303e }, { 0x3041, 0x4dbf }, { 0x4e00, 0xa4cf },
		{ 0xa960, 0xa97f }, { 0xac00, 0xd7a3 }, { 0xf900, 0xfaff }, { 0xfe30, 0xfe6f }, { 0xff01, 0xff60 }, { 0xffe0, 0xffe6 },
		{ 0x1f300, 0x1f64f }, { 0x1f680, 0x1f6ff }, { 0x1f900, 0x1f9ff }, { 0x20000, 0x3fffd } };
	if (c < 0x300) {
		return 1;
	}
	for (size_t i = 0; i < sizeof(zero) / sizeof(zero[0]); i++) {
		if (c >= zero[i][0] && c <= zero[i][1]) {
			return 0;
		}
	}
	for (size_t i = 0; i < sizeof(wide) / sizeof(wide[0]); i++) {
		if (c >= wide[i][0] && c <= wide[i][1]) {
			return 2;
		}
	}
	return 1;
}

static void
put(struct term *t, uint32_t c)
{
	/* DEC の罫線 (ESC ( 0): ` から ~ */
	static const uint16_t lines[31] = { 0x25c6, 0x2592, 0x2409, 0x240c, 0x240d, 0x240a, 0xb0, 0xb1, 0x2424, 0x240b, 0x2518, 0x2510,
		0x250c, 0x2514, 0x253c, 0x23ba, 0x23bb, 0x2500, 0x23bc, 0x23bd, 0x251c, 0x2524, 0x2534, 0x252c, 0x2502, 0x2264, 0x2265,
		0x3c0, 0x2260, 0xa3, 0xb7 };
	if (t->linedraw && c >= 0x60 && c <= 0x7e) {
		c = lines[c - 0x60];
	}
	int w = char_width(c);
	if (w == 0) {
		int col = t->wrap_next ? t->col : t->col - 1;
		if (col > 0 && at(t, t->row, col)->width == 0) {
			col--;
		}
		if (col >= 0 && at(t, t->row, col)->ch != 0) {
			at(t, t->row, col)->comb = c;
			t->dirty[t->row] = true;
		}
		return;
	}
	if (w > t->cols) {
		return;
	}
	if (t->autowrap && (t->wrap_next || t->col + w > t->cols)) {
		t->col = 0;
		line_feed(t);
		t->col = 0;
	}
	if (t->col + w > t->cols) {
		t->col = t->cols - w;
	}
	if (t->insert) {
		int left = t->cols - t->col - w;
		if (left > 0) {
			memmove(at(t, t->row, t->col + w), at(t, t->row, t->col), (size_t)left * sizeof(struct term_cell));
		}
	}
	clear(t, t->row, t->col, t->col + w);
	struct term_cell *p = at(t, t->row, t->col);
	*p = t->pen;
	p->ch = c;
	p->comb = 0;
	p->width = (uint8_t)w;
	if (w == 2) {
		p[1] = t->pen;
		p[1].ch = p[1].comb = 0;
		p[1].width = 0;
	}
	if (t->col + w >= t->cols) {
		t->col = t->cols - 1;
		t->wrap_next = true;
	} else {
		t->col += w;
		t->wrap_next = false;
	}
}

static void
save_cursor(struct term *t)
{
	t->save[t->cur == t->alt] = (struct saved){ t->row, t->col, t->pen, t->linedraw };
}

static void
restore_cursor(struct term *t)
{
	const struct saved *s = &t->save[t->cur == t->alt];
	t->pen = s->pen;
	t->linedraw = s->g0;
	move_to(t, s->row, s->col);
}

static void
use_alt(struct term *t, bool on, bool wipe)
{
	if (on == (t->cur == t->alt)) {
		return;
	}
	t->cur = on ? t->alt : t->main;
	for (int r = 0; on && wipe && r < t->rows; r++) {
		clear(t, r, 0, t->cols);
	}
	touch(t, 0, t->rows - 1);
}

static void
set_mode(struct term *t, bool on)
{
	for (int i = 0; i < t->nparam; i++) {
		int m = t->param[i];
		if (t->priv == 0) {
			if (m == 4) {
				t->insert = on;
			}
			continue;
		}
		if (t->priv != '?') {
			continue;
		}
		switch (m) {
		case 1:
			t->app_cursor = on;
			break;
		case 6:
			t->origin = on;
			move_to(t, on ? t->top : 0, 0);
			break;
		case 7:
			t->autowrap = on;
			break;
		case 25:
			t->visible = on;
			t->dirty[t->row] = true;
			break;
		case 47:
		case 1047:
			use_alt(t, on, true);
			break;
		case 1048:
			on ? save_cursor(t) : restore_cursor(t);
			break;
		case 1049:
			if (on) {
				save_cursor(t);
				use_alt(t, true, true);
			} else {
				use_alt(t, false, false);
				restore_cursor(t);
			}
			break;
		case 2004:
			t->paste = on;
			break;
		}
	}
}

static uint32_t
ext_color(struct term *t, int *i, uint32_t old)
{
	const int *p = t->param;
	if (*i + 2 < t->nparam && p[*i + 1] == 5) {
		*i += 2;
		return TERM_PAL | (uint32_t)clampi(p[*i], 0, 255);
	}
	if (*i + 4 < t->nparam && p[*i + 1] == 2) {
		*i += 4;
		return TERM_RGB | (uint32_t)clampi(p[*i - 2], 0, 255) << 16 | (uint32_t)clampi(p[*i - 1], 0, 255) << 8 |
		       (uint32_t)clampi(p[*i], 0, 255);
	}
	*i = t->nparam;
	return old;
}

static void
sgr(struct term *t)
{
	struct term_cell *p = &t->pen;
	if (t->nparam == 0) {
		t->param[t->nparam++] = 0;
	}
	for (int i = 0; i < t->nparam; i++) {
		int m = t->param[i];
		static const uint8_t on[10] = { 0, TERM_BOLD, TERM_DIM, TERM_ITALIC, TERM_UNDER, 0, 0, TERM_INVERSE, TERM_HIDDEN, TERM_STRIKE };
		if (m == 0) {
			*p = (struct term_cell){ .width = 1 };
		} else if (m < 10) {
			p->attr |= on[m];
		} else if (m == 22) {
			p->attr &= (uint8_t)~(TERM_BOLD | TERM_DIM);
		} else if (m > 22 && m < 30) {
			p->attr &= (uint8_t)~on[m - 20];
		} else if (m >= 30 && m < 38) {
			p->fg = TERM_PAL | (uint32_t)(m - 30);
		} else if (m == 38) {
			p->fg = ext_color(t, &i, p->fg);
		} else if (m == 39) {
			p->fg = 0;
		} else if (m >= 40 && m < 48) {
			p->bg = TERM_PAL | (uint32_t)(m - 40);
		} else if (m == 48) {
			p->bg = ext_color(t, &i, p->bg);
		} else if (m == 49) {
			p->bg = 0;
		} else if (m >= 90 && m < 98) {
			p->fg = TERM_PAL | (uint32_t)(m - 90 + 8);
		} else if (m >= 100 && m < 108) {
			p->bg = TERM_PAL | (uint32_t)(m - 100 + 8);
		}
	}
}

static void
csi(struct term *t, char f)
{
	int p0 = t->nparam > 0 ? t->param[0] : 0, p1 = t->nparam > 1 ? t->param[1] : 0;
	int n = p0 > 0 ? p0 : 1, base = t->origin ? t->top : 0;
	char b[32];
	if (t->inter != 0) {
		return; /* ESC[!p など。使わない */
	}
	if (t->priv != 0 && f != 'h' && f != 'l') {
		if (t->priv == '>' && f == 'c' && t->reply) {
			t->reply(t->ctx, "\033[>0;0;0c", 9);
		}
		return;
	}
	switch (f) {
	case 'A':
		move_to(t, t->row >= t->top && t->row - n < t->top ? t->top : t->row - n, t->col);
		break;
	case 'B':
	case 'e':
		move_to(t, t->row <= t->bot && t->row + n > t->bot ? t->bot : t->row + n, t->col);
		break;
	case 'C':
	case 'a':
		move_to(t, t->row, t->col + n);
		break;
	case 'D':
		move_to(t, t->row, t->col - n);
		break;
	case 'E':
		move_to(t, t->row + n, 0);
		break;
	case 'F':
		move_to(t, t->row - n, 0);
		break;
	case 'G':
	case '`':
		move_to(t, t->row, n - 1);
		break;
	case 'd':
		move_to(t, base + n - 1, t->col);
		break;
	case 'H':
	case 'f':
		move_to(t, base + n - 1, (p1 > 0 ? p1 : 1) - 1);
		break;
	case 'J':
		if (p0 == 0) {
			clear(t, t->row, t->col, t->cols);
		} else if (p0 == 1) {
			clear(t, t->row, 0, t->col + 1);
		}
		for (int r = p0 == 0 ? t->row + 1 : 0; p0 <= 2 && r < (p0 == 1 ? t->row : t->rows); r++) {
			clear(t, r, 0, t->cols);
		}
		if (p0 == 3) {
			t->hist_n = 0;
			touch(t, 0, t->rows - 1);
		}
		break;
	case 'K':
		clear(t, t->row, p0 == 0 ? t->col : 0, p0 == 1 ? t->col + 1 : t->cols);
		break;
	case 'L':
		if (t->row >= t->top && t->row <= t->bot) {
			scroll_down(t, t->row, t->bot, n);
		}
		break;
	case 'M':
		if (t->row >= t->top && t->row <= t->bot) {
			scroll_up(t, t->row, t->bot, n, false);
		}
		break;
	case 'S':
		scroll_up(t, t->top, t->bot, n, false);
		break;
	case 'T':
		scroll_down(t, t->top, t->bot, n);
		break;
	case 'P':
	case '@': {
		n = clampi(n, 0, t->cols - t->col);
		size_t left = (size_t)(t->cols - t->col - n) * sizeof(struct term_cell);
		struct term_cell *c = at(t, t->row, t->col);
		if (f == 'P') {
			memmove(c, c + n, left);
			clear(t, t->row, t->cols - n, t->cols);
		} else {
			memmove(c + n, c, left);
			clear(t, t->row, t->col, t->col + n);
		}
		t->dirty[t->row] = true;
		t->wrap_next = false;
		break;
	}
	case 'X':
		clear(t, t->row, t->col, n > t->cols ? t->cols : t->col + n);
		break;
	case 'm':
		sgr(t);
		break;
	case 'h':
	case 'l':
		set_mode(t, f == 'h');
		break;
	case 'r': {
		int a = n - 1, z = p1 > 0 ? p1 - 1 : t->rows - 1;
		z = clampi(z, 0, t->rows - 1);
		if (a < z) {
			t->top = a;
			t->bot = z;
			move_to(t, t->origin ? a : 0, 0);
		}
		break;
	}
	case 's':
		save_cursor(t);
		break;
	case 'u':
		restore_cursor(t);
		break;
	case 'c':
		if (t->reply) {
			t->reply(t->ctx, "\033[?6c", 5);
		}
		break;
	case 'n':
		if (t->reply && p0 == 5) {
			t->reply(t->ctx, "\033[0n", 4);
		} else if (t->reply && p0 == 6) {
			int k = snprintf(b, sizeof(b), "\033[%d;%dR", t->row - base + 1, t->col + 1);
			t->reply(t->ctx, b, (size_t)k);
		}
		break;
	}
}

static void
control(struct term *t, uint8_t c)
{
	switch (c) {
	case '\b':
		move_to(t, t->row, t->col - 1);
		break;
	case '\t':
		move_to(t, t->row, (t->col / 8 + 1) * 8);
		break;
	case '\n':
	case 11:
	case 12:
		line_feed(t);
		break;
	case '\r':
		move_to(t, t->row, 0);
		break;
	}
}

static void
escape(struct term *t, uint8_t c)
{
	t->st = GROUND;
	switch (c) {
	case '[':
		t->st = CSI;
		t->nparam = 0;
		t->priv = t->inter = 0;
		break;
	case ']':
	case 'P':
	case '_':
	case '^':
	case 'X':
		t->st = STRING;
		break;
	case '(':
		t->st = CHARSET;
		break;
	case ')':
	case '*':
	case '+':
	case '#':
	case '%':
	case ' ':
		t->st = ESC_SKIP;
		break;
	case '7':
		save_cursor(t);
		break;
	case '8':
		restore_cursor(t);
		break;
	case 'D':
		line_feed(t);
		break;
	case 'E':
		move_to(t, t->row, 0);
		line_feed(t);
		break;
	case 'M':
		if (t->row == t->top) {
			scroll_down(t, t->top, t->bot, 1);
		} else {
			move_to(t, t->row - 1, t->col);
		}
		break;
	case 'c':
		reset(t);
		break;
	}
}

static void
csi_byte(struct term *t, uint8_t c)
{
	if (c >= '0' && c <= '9') {
		if (t->nparam == 0) {
			t->param[t->nparam++] = 0;
		}
		int *p = &t->param[t->nparam - 1];
		*p = *p > 9999 ? 9999 : *p * 10 + (c - '0');
	} else if (c == ';' || c == ':') {
		if (t->nparam == 0) {
			t->param[t->nparam++] = 0;
		}
		if (t->nparam < MAXPARAM) {
			t->param[t->nparam++] = 0;
		}
	} else if (c >= 0x3c && c <= 0x3f) {
		t->priv = (char)c;
	} else if (c >= 0x20 && c < 0x30) {
		t->inter = (char)c;
	} else if (c >= 0x40 && c < 0x7f) {
		t->st = GROUND;
		csi(t, (char)c);
	}
}

static void
ground(struct term *t, uint8_t c)
{
	if (t->uleft > 0) {
		if ((c & 0xc0) == 0x80) {
			t->u = t->u << 6 | (c & 0x3f);
			if (--t->uleft == 0) {
				bool bad = t->u < t->umin || t->u > 0x10ffff || (t->u >= 0xd800 && t->u < 0xe000);
				put(t, bad ? 0xfffd : t->u);
			}
			return;
		}
		t->uleft = 0;
		put(t, 0xfffd);
	}
	if (c < 0x20) {
		control(t, c);
	} else if (c < 0x7f) {
		put(t, c);
	} else if (c >= 0xc2 && c < 0xf5) {
		t->uleft = c < 0xe0 ? 1 : c < 0xf0 ? 2 : 3;
		t->u = c & (0x3f >> t->uleft);
		t->umin = t->uleft == 1 ? 0x80 : t->uleft == 2 ? 0x800 : 0x10000;
	} else if (c != 0x7f) {
		put(t, 0xfffd);
	}
}

void
term_feed(struct term *t, const void *b, size_t n)
{
	const uint8_t *s = b;
	for (size_t i = 0; i < n; i++) {
		uint8_t c = s[i];
		if (t->st == STRING || t->st == STRING_ESC) { /* 題名など。読み捨てる (BEL か ESC \ まで) */
			if (c == 7 || c == 0x18 || c == 0x1a || (t->st == STRING_ESC && c == '\\')) {
				t->st = GROUND;
			} else {
				t->st = c == 0x1b ? STRING_ESC : STRING;
			}
			continue;
		}
		if (c == 0x1b) {
			t->st = ESC;
			t->uleft = 0;
			continue;
		}
		if (c == 0x18 || c == 0x1a) {
			t->st = GROUND;
			continue;
		}
		if (t->st != GROUND && c < 0x20) {
			control(t, c);
			continue;
		}
		switch (t->st) {
		case ESC:
			escape(t, c);
			break;
		case CHARSET:
			t->linedraw = c == '0';
			t->st = GROUND;
			break;
		case ESC_SKIP:
			t->st = GROUND;
			break;
		case CSI:
			csi_byte(t, c);
			break;
		default:
			ground(t, c);
		}
	}
}

struct term *
term_new(int rows, int cols, void (*reply)(void *, const char *, size_t), void *ctx)
{
	struct term *t = calloc(1, sizeof(*t));
	if (t == NULL) {
		return NULL;
	}
	t->rows = clampi(rows, 1, 1000);
	t->cols = clampi(cols, 2, 1000);
	size_t n = (size_t)t->rows * (size_t)t->cols;
	t->main = calloc(n, sizeof(*t->main));
	t->alt = calloc(n, sizeof(*t->alt));
	t->dirty = calloc((size_t)t->rows, sizeof(*t->dirty));
	t->reply = reply;
	t->ctx = ctx;
	if (t->main == NULL || t->alt == NULL || t->dirty == NULL) {
		term_free(t);
		return NULL;
	}
	for (size_t i = 0; i < n; i++) {
		t->alt[i].width = 1;
	}
	reset(t);
	return t;
}

void
term_free(struct term *t)
{
	if (t == NULL) {
		return;
	}
	for (int i = 0; i < HISTORY; i++) {
		free(t->hist[i]);
	}
	free(t->main);
	free(t->alt);
	free(t->dirty);
	free(t);
}

void
term_resize(struct term *t, int rows, int cols)
{
	rows = clampi(rows, 1, 1000);
	cols = clampi(cols, 2, 1000);
	if (rows == t->rows && cols == t->cols) {
		return;
	}
	size_t n = (size_t)rows * (size_t)cols;
	struct term_cell *scr[2] = { calloc(n, sizeof(struct term_cell)), calloc(n, sizeof(struct term_cell)) };
	bool *dirty = calloc((size_t)rows, sizeof(bool));
	if (scr[0] == NULL || scr[1] == NULL || dirty == NULL) {
		free(scr[0]);
		free(scr[1]);
		free(dirty);
		return;
	}
	/* 低くなる時は、カーソルの行が残るように上から流す */
	int cut = t->row >= rows ? t->row - rows + 1 : 0;
	for (int r = 0; r < cut && t->cur == t->main; r++) {
		push_history(t, at(t, r, 0), t->cols);
	}
	for (int k = 0; k < 2; k++) {
		const struct term_cell *old = k == 0 ? t->main : t->alt;
		for (size_t i = 0; i < n; i++) {
			scr[k][i].width = 1;
		}
		for (int r = 0; r < rows && r + cut < t->rows; r++) {
			struct term_cell *d = scr[k] + (size_t)r * (size_t)cols;
			int m = cols < t->cols ? cols : t->cols;
			memcpy(d, old + (size_t)(r + cut) * (size_t)t->cols, (size_t)m * sizeof(*d));
			if (d[m - 1].width == 2) { /* 全角の右半分が切れた */
				d[m - 1] = (struct term_cell){ .width = 1 };
			}
		}
	}
	bool alt = t->cur == t->alt;
	free(t->main);
	free(t->alt);
	free(t->dirty);
	t->main = scr[0];
	t->alt = scr[1];
	t->cur = alt ? t->alt : t->main;
	t->dirty = dirty;
	t->rows = rows;
	t->cols = cols;
	t->top = 0;
	t->bot = rows - 1;
	t->row = clampi(t->row - cut, 0, rows - 1);
	t->col = clampi(t->col, 0, cols - 1);
	t->wrap_next = false;
	touch(t, 0, rows - 1);
}

int
term_rows(const struct term *t)
{
	return t->rows;
}

int
term_cols(const struct term *t)
{
	return t->cols;
}

int
term_history(const struct term *t)
{
	return t->cur == t->main ? t->hist_n : 0;
}

const struct term_cell *
term_line(const struct term *t, int row, int *n)
{
	*n = 0;
	if (row >= 0) {
		if (row >= t->rows) {
			return NULL;
		}
		*n = t->cols;
		return t->cur + (size_t)row * (size_t)t->cols;
	}
	if (-row > t->hist_n) {
		return NULL;
	}
	const struct histline *h = t->hist[(t->hist_at + row + HISTORY) % HISTORY];
	*n = h->n < t->cols ? h->n : t->cols;
	return h->c;
}

bool
term_cursor(const struct term *t, int *row, int *col)
{
	*row = t->row;
	*col = t->col;
	return t->visible;
}

bool
term_app_cursor(const struct term *t)
{
	return t->app_cursor;
}

bool
term_paste_mode(const struct term *t)
{
	return t->paste;
}

bool
term_take_dirty(struct term *t, int row)
{
	bool d = t->dirty[row];
	t->dirty[row] = false;
	return d;
}

uint32_t
term_rgb(uint32_t color, uint32_t dflt)
{
	static const uint32_t base[16] = { 0x1e1e1e, 0xf0524f, 0x5cb85c, 0xd9a62e, 0x4d8df0, 0xc678dd, 0x35b5c1, 0xd0d0d0, 0x777777, 0xff7b72,
		0x7ee787, 0xf2cc60, 0x79b8ff, 0xe2a6f5, 0x6fe0ea, 0xffffff };
	uint32_t n = color & 0xffffff;
	if (color & TERM_RGB) {
		return n;
	}
	if (!(color & TERM_PAL)) {
		return dflt;
	}
	if (n < 16) {
		return base[n];
	}
	if (n >= 232) {
		return (8 + (n - 232) * 10) * 0x010101;
	}
	n -= 16;
	uint32_t r = n / 36, g = n / 6 % 6, b = n % 6;
	return (r ? 55 + r * 40 : 0) << 16 | (g ? 55 + g * 40 : 0) << 8 | (b ? 55 + b * 40 : 0);
}
