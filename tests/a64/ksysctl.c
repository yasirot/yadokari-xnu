/*
 * SPDX-License-Identifier: MIT
 *
 * 整数の sysctl を読む / 書く (arm64 の kext の試験 K2 で。小さな環境に sysctl の道具が無いので)。tests/a64/build-dyn.sh が作る
 *   ksysctl <名前>          値を出す
 *   ksysctl <名前> <値>     書いてから読み直して出す
 */
#include <stddef.h>
int printf(const char *fmt, ...);
int sysctlbyname(const char *name, void *oldp, size_t *oldlenp, void *newp, size_t newlen);
int atoi(const char *s);
int *__error(void);

int main(int argc, char **argv)
{
	if (argc < 2)
		return 2;
	if (argc > 2) {
		int nv = atoi(argv[2]);
		if (sysctlbyname(argv[1], NULL, NULL, &nv, sizeof nv) != 0) {
			printf("ksysctl: %s に書けない (errno %d)\n", argv[1], *__error());
			return 1;
		}
	}
	int v = 0;
	size_t len = sizeof v;
	if (sysctlbyname(argv[1], &v, &len, NULL, 0) != 0) {
		printf("ksysctl: %s を読めない (errno %d)\n", argv[1], *__error());
		return 1;
	}
	printf("ksysctl: %s = %d\n", argv[1], v);
	return 0;
}
