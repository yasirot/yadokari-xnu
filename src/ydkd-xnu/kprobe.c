/*
 * SPDX-License-Identifier: MIT
 *
 * kprobe: XNU の dylib を kload で読み込むだけの道具 (X1c の手前の確かめ)。XNU の関数はまだ呼ばない。
 *
 *   kprobe.exe xnu.dylib [記号...]
 *
 * ホストに無い記号 (arch 層がまだ用意していないもの) には「呼ばれたら止まる」関数を結び付け、名前を一覧に出す。
 * 引数の記号 (既定は主な入口) の番地を引いて出す。
 */
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "kload.h"

static void __attribute__((sysv_abi)) unimplemented(void)
{
	fprintf(stderr, "kprobe: arch 層にまだ無い関数が呼ばれた\n");
	abort();
}

#define MAX_NAMES 4096
static const char *names[MAX_NAMES];
static int nnames;

static void *resolve(const char *name, void *ctx)
{
	(void)ctx;
	for (int i = 0; i < nnames; i++)
		if (!strcmp(names[i], name))
			return (void *)unimplemented;
	if (nnames < MAX_NAMES)
		names[nnames++] = name;
	return (void *)unimplemented;
}

int main(int argc, char **argv)
{
	if (argc < 2) {
		fprintf(stderr, "使い方: kprobe xnu.dylib [記号...]\n");
		return 2;
	}
	/* 外に見える記号。kernel_bootstrap、bsd_init などは XNU が hidden にしているので外からは引けない (arch 層は
	 * dylib の中に入るので、中から呼べばよい) */
	static const char *const defaults[] = {"_i386_init",
					       "_unix_syscall64", "_kprintf", "_version"};
	struct kload_image img;
	char err[1024];
	LARGE_INTEGER f, t0, t1;
	QueryPerformanceFrequency(&f);
	QueryPerformanceCounter(&t0);
	if (kload_open(argv[1], resolve, NULL, &img, err, sizeof err) < 0) {
		printf("読み込めない: %s\n", err);
		return 1;
	}
	QueryPerformanceCounter(&t1);
	printf("置いた番地 %p、大きさ %zu、rebase %zu、bind %zu、%.1f ms\n", (void *)img.base, img.size, img.rebases,
	       img.binds, (double)(t1.QuadPart - t0.QuadPart) * 1000 / f.QuadPart);
	printf("ホストに無い記号 %d 個:", nnames);
	for (int i = 0; i < nnames; i++)
		printf(" %s", names[i]);
	printf("\n");
	int missing = 0;
	int n = argc > 2 ? argc - 2 : (int)(sizeof defaults / sizeof defaults[0]);
	for (int i = 0; i < n; i++) {
		const char *s = argc > 2 ? argv[2 + i] : defaults[i];
		void *a = kload_sym(&img, s);
		printf("  %-24s %p\n", s, a);
		if (!a)
			missing++;
	}
	/* version (文字列) が読めれば、データの置き場所と保護も正しい */
	const char *ver = kload_sym(&img, "_version");
	if (ver)
		printf("version: %.120s\n", ver);
	kload_close(&img);
	return missing ? 1 : 0;
}
