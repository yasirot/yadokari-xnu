/*
 * SPDX-License-Identifier: MIT
 * kload の試験。tests/kload/run.sh が試験用の dylib を作ってから動かす。
 *   kload-test.exe ok toy.dylib         読み込んで呼ぶ (toy_entry(10) == 229、toy_hooks() == 2)
 *   kload-test.exe nocounter toy.dylib  host_counter を渡さない: 見つからない記号として失敗する
 *   kload-test.exe fail ファイル キー   読み込みが失敗し、理由にキーの文 (chained、notdylib、nofile) が含まれる
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "../../src/ydkd-xnu/kload.h"

/* XNU の側 (Darwin、LP64) の long は 64 ビット、mingw (LLP64) の long は 32 ビットなので、取り決めは int64_t にする */
static int64_t __attribute__((sysv_abi)) host_add(int64_t a, int64_t b) { return a + b; }
static int64_t host_counter = 100;
static int no_counter;

static void *resolve(const char *name, void *ctx)
{
	(void)ctx;
	if (!strcmp(name, "_host_add"))
		return (void *)host_add;
	if (!strcmp(name, "_host_counter") && !no_counter)
		return &host_counter;
	return NULL;
}

int main(int argc, char **argv)
{
	struct kload_image img;
	char err[512];
	if (argc >= 3 && !strcmp(argv[1], "ok")) {
		if (kload_open(argv[2], resolve, NULL, &img, err, sizeof err) < 0) {
			printf("読み込めない: %s\n", err);
			return 1;
		}
		int64_t (__attribute__((sysv_abi)) *entry)(int64_t) = (int64_t (__attribute__((sysv_abi)) *)(int64_t))kload_sym(&img, "_toy_entry");
		int64_t (__attribute__((sysv_abi)) *hooks)(void) = (int64_t (__attribute__((sysv_abi)) *)(void))kload_sym(&img, "_toy_hooks");
		if (!entry || !hooks) {
			printf("記号が見つからない\n");
			return 1;
		}
		int64_t r = entry(10), h = hooks();
		void *nosym = kload_sym(&img, "_no_such_symbol");
		printf("toy_entry(10) = %lld、toy_hooks() = %lld、rebase %zu、bind %zu、置いた番地 %p\n", r, h, img.rebases,
		       img.binds, (void *)img.base);
		int ok = r == 229 && h == 2 && img.rebases >= 4 && img.binds >= 2 && !nosym;
		kload_close(&img);
		return ok ? 0 : 1;
	}
	if (argc >= 3 && !strcmp(argv[1], "nocounter")) {
		no_counter = 1;
		if (kload_open(argv[2], resolve, NULL, &img, err, sizeof err) == 0) {
			printf("読み込めてしまった\n");
			return 1;
		}
		printf("%s\n", err);
		return strstr(err, "_host_counter") ? 0 : 1;
	}
	if (argc >= 4 && !strcmp(argv[1], "fail")) {
		/* 期待する理由はキーで受ける (日本語をコマンドの引数で渡すと、Windows では文字コードが変わる) */
		static const char *const reasons[][2] = {
			{"chained", "chained fixups"}, {"notdylib", "dylib ではない"}, {"nofile", "読めない"}};
		const char *want = NULL;
		for (size_t i = 0; i < sizeof reasons / sizeof reasons[0]; i++)
			if (!strcmp(argv[3], reasons[i][0]))
				want = reasons[i][1];
		if (!want) {
			printf("理由のキー %s を知らない\n", argv[3]);
			return 2;
		}
		if (kload_open(argv[2], resolve, NULL, &img, err, sizeof err) == 0) {
			printf("読み込めてしまった\n");
			return 1;
		}
		printf("%s\n", err);
		return strstr(err, want) ? 0 : 1;
	}
	fprintf(stderr, "使い方: kload-test ok|nocounter|fail ファイル [文字列]\n");
	return 2;
}
