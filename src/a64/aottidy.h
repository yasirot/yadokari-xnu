/* SPDX-License-Identifier: MIT */
#pragma once
#include <stddef.h>

/* a64.aot の使わなくなった塊を捨てて詰め直す (aottidy.c)。force: 増えていなくても。msg に結果 (何もしなければ空) */
int a64_aot_tidy(const char *path, int force, char *msg, size_t msglen);
/* 環境変数 YDK_A64_AOT のファイルを裏で詰め直し始める。最初の arm64 の ydkproc を作る前に wait で待つ */
void a64_aot_tidy_start(void);
void a64_aot_tidy_wait(void);
