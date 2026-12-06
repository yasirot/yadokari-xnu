/*
 * SPDX-License-Identifier: MIT
 * kload の試験用の dylib (Darwin 向け。XNU と同じく -mkernel でコンパイルする)。ローダーが扱うものを一通り使う:
 * section$start の表 (中の関数ポインタは rebase)、ホストの関数の呼び出し (遅延結合)、ホストの変数 (ふつうの結合)、
 * データの中の文字列へのポインタ (rebase)。
 */
struct ent {
	long (*fn)(long);
	long prio;
};
static long f1(long x) { return x + 1; }
static long f2(long x) { return x * 2; }
__attribute__((used, section("__DATA,__hooks"))) static struct ent e1 = {f1, 1};
__attribute__((used, section("__DATA,__hooks"))) static struct ent e2 = {f2, 2};
extern struct ent hooks_start[] __asm__("section$start$__DATA$__hooks");
extern struct ent hooks_end[] __asm__("section$end$__DATA$__hooks");

extern long host_add(long a, long b); /* ホストの関数 */
extern long host_counter;             /* ホストの変数 */
const char *names[] = {"alpha", "beta"};

/* f1(x) + f2(x) を host_add で host_counter に足し、names[1] の先頭の文字の値を足す */
long toy_entry(long x)
{
	long s = 0;
	for (struct ent *e = hooks_start; e < hooks_end; e++)
		s += e->fn(x);
	s = host_add(s, host_counter);
	return s + names[1][0];
}

long toy_hooks(void)
{
	return hooks_end - hooks_start;
}
