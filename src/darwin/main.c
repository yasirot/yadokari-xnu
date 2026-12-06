/*
 * SPDX-License-Identifier: MIT
 *
 * ydkxrun: Darwin の x86_64 の実行ファイルを 1 つ、このプロセスの中で動かす (X0)。yadokari の ydkrun (LKL と
 * Linux のプログラムを同じプロセスに置く版) に当たる。
 *
 *   ydkxrun [-v|-vv] [--kernel=fake|xnu] [--allow-lc-main] <Mach-O> [引数...]
 *
 * --kernel はカーネルの層を選ぶ機能フラグ。fake は偽のカーネル (fakek.c)、xnu はユーザー空間の XNU (X1 から)。
 * 環境変数 YDKX_KERNEL でも選べ、コマンドラインが優先する。既定は fake。
 *
 * 終了コード: ゲストの exit の値。ゲストがシグナルで終われば 128 + 番号。ydkxrun の使い方の誤りとカーネルを
 * 始められないときは 2、実行ファイルが無ければ 127、形が違うか置けなければ 126。
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "darwin.h"

static const struct ydk_kernel *const kernels[] = {&darwin_fake_kernel, &darwin_xnu_kernel};

static int usage(void)
{
	fprintf(stderr, "使い方: ydkxrun [-v|-vv] [--kernel=fake|xnu] [--allow-lc-main] <Mach-O> [引数...]\n");
	return 2;
}

int main(int argc, char **argv)
{
	/* Mach-O の既定の番地 (0x100000000 から) を、ほかのものが置かれる前に 4GB 予約しておく。予約できなければ、
	 * 読み込むときに要る範囲だけを予約し直す */
	core_window_reserve(0x100000000ull, 0x100000000ull);
	const char *kname = getenv("YDKX_KERNEL");
	unsigned flags = 0;
	int i = 1;
	for (; i < argc && argv[i][0] == '-'; i++) {
		if (!strcmp(argv[i], "-v"))
			core_verbose = 1;
		else if (!strcmp(argv[i], "-vv"))
			core_verbose = 2;
		else if (!strncmp(argv[i], "--kernel=", 9))
			kname = argv[i] + 9;
		else if (!strcmp(argv[i], "--allow-lc-main"))
			flags |= MACHO_ALLOW_LC_MAIN;
		else if (!strcmp(argv[i], "--"))
		{
			i++;
			break;
		}
		else
			return usage();
	}
	if (i >= argc)
		return usage();
	if (!kname || !*kname)
		kname = "fake";

	for (size_t k = 0; k < sizeof kernels / sizeof *kernels; k++)
		if (!strcmp(kernels[k]->name, kname))
			darwin_kernel = kernels[k];
	if (!darwin_kernel) {
		core_log("カーネル \"%s\" は無い (fake か xnu)", kname);
		return 2;
	}
	char msg[256] = "";
	if (darwin_kernel->init(msg, sizeof msg) < 0) {
		core_log("カーネル %s を始められない: %s", darwin_kernel->name, msg);
		return 2;
	}
	core_vlog(1, "カーネル: %s", darwin_kernel->name);

	struct macho_image img;
	char err[512];
	int r = macho_load(argv[i], flags, &img, err, sizeof err);
	if (r < 0) {
		core_log("%s", err);
		return r == -2 ? 127 : 126;
	}
	core_vlog(1, "置いた範囲 [%#llx, %#llx)、syscall %zu 個を書き換えた", (unsigned long long)img.lo,
		  (unsigned long long)img.hi, img.syscalls);

	core_trap_init(&darwin_os_ops);
	darwin_start(&img, argc - i, argv + i, argv[i]);
	return 125;
}
