#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <stdlib.h>
extern void *sandbox_create_params(void);
struct prof { char *builtin; unsigned char *bytecode; size_t len; };
extern struct prof *sandbox_compile_string(const char *, void *, char **);
int main(int c, char **v) {
	char *e = 0; struct prof *b = sandbox_compile_string(c > 2 ? "(version 1)(allow default)" : "(version 1)(deny default)", sandbox_create_params(), &e);
	if (!b) { printf("base %s\n", e); return 1; }
	uint16_t n = *(uint16_t *)(b->bytecode + 4); printf("count %d len %zu\n", n, b->len);
	uint16_t *t = (uint16_t *)(b->bytecode + 16);
	/* base の表を、節の中身 (8 バイト) に引いて比べる: 節の番号は組み立てごとにずれる */
	#define NODES(q) ((q)->bytecode + ((16 + 2 * n + 7) & ~7))
	char line[256]; FILE *f = fopen(v[1], "r");
	while (fgets(line, sizeof line, f)) {
		line[strcspn(line, "\r\n")] = 0; if (!*line) continue;
		char p[512]; snprintf(p, sizeof p, c > 2 ? "(version 1)(allow default)(deny %s)" : "(version 1)(deny default)(allow %s)", line); e = 0;
		struct prof *q = sandbox_compile_string(p, sandbox_create_params(), &e);
		if (!q) { printf("%s : - %.80s\n", line, e ? e : ""); continue; }
		uint16_t *u = (uint16_t *)(q->bytecode + 16); printf("%s :", line);
		for (int i = 0; i < n; i++) if (memcmp(NODES(b) + 8 * t[i], NODES(q) + 8 * u[i], 8)) printf(" %d", i);
		printf("\n");
	}
	return 0;
}
