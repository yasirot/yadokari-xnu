/* SPDX-License-Identifier: MIT */
#pragma once
/* いつもの形の値 (defaults.c)。環境変数は main の頭で、起動の引数は読み終えた後に */
void defaults_env(void);
const char *defaults_boot_args(const char *args);
