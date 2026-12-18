/*
 * SPDX-License-Identifier: MIT
 *
 * arm64e の kext の試験 K1 (internal/design/arm64.md の「arm64 だけの kext」): start と stop でログを出す。
 * tools/a64kext.py が x86_64 の外枠に包み、カーネルの変換器 (src/xnu-arch/a64k_ydk.c) が動かす。確かめること:
 * - カーネルの関数を呼ぶ (bl の踏み台と GOT)。可変長の引数 (IOLog、snprintf) は Apple の arm64 では全部スタックに積む
 * - カーネルの変数を読む (__stack_chk_guard を GOT から。-mkernel はスタックの守りを付ける)
 * - image の中の関数ポインタ (rebase) を呼ぶ。読み込むたびに 0 から始まる変数
 * 見出しは使わない (x86_64 のカーネルの見出しを arm64 で読ませない)。名前と引数は XNU のものと同じ
 */
typedef unsigned long size_t;
extern void IOLog(const char *fmt, ...);
extern int snprintf(char *buf, size_t n, const char *fmt, ...);
extern size_t strlen(const char *s);

struct k1_op {
	const char *name;
	long (*fn)(long);
};
static long k1_twice(long x) { return x * 2; }
static long k1_inc(long x) { return x + 1; }
struct k1_op k1_ops[] = {{"twice", k1_twice}, {"inc", k1_inc}}; /* 外に見せて、表のまま残す (rebase の試験) */
static int k1_count;
static volatile unsigned k1_nops = 2;
static volatile double k1_f = 1.5; /* 浮動小数点の命令 (カーネルではホストが動かす。host ops の a64_simd) */

int k1_start(void *ki, void *data)
{
	char buf[64];
	long v = 20;
	for (unsigned i = 0; i < k1_nops; i++)
		v = k1_ops[i].fn(v);
	int n = snprintf(buf, sizeof buf, "%s-%d-%s", "k1", 7, k1_ops[1].name);
	k1_count++;
	int fp = (int)(k1_f * 3.0 + 0.25) * 10 + (int)(__builtin_sqrt(k1_f * 6.0)); /* 4 * 10 + 3 = 43 */
	IOLog("ydk_a64k_test: start v=%ld buf=%s len=%d/%lu hex=%llx count=%d fp=%d ki=%s\n", v, buf, n, strlen(buf), 0x1234abcdull,
	    k1_count, fp, ki ? "あり" : "なし");
	return 0;
}

int k1_stop(void *ki, void *data)
{
	IOLog("ydk_a64k_test: stop count=%d\n", k1_count);
	return 0;
}
