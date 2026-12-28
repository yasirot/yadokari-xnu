/* SPDX-License-Identifier: MIT */
#pragma once

/*
 * busybox の写しとコマンドのリンクを dir に用意する (dir/busybox、dir/bin/<コマンド>)。applets は 1 行に 1 つの名前。
 * うまくいかなければ -1 で、理由は shell_error()
 */
int shell_prepare(const char *busybox, const char *applets, const char *dir);
/* 端末 (pty) の上で ash を起こす。返すのは端末の親の側の fd (失敗は -1) */
int shell_start(const char *dir, const char *home, const char *user, int rows, int cols, int *pid);
/* 実行ファイル from を dir/bin/name に写す (中身が同じなら触らない)。shell_prepare の後に呼ぶ。失敗は -1 */
int shell_add(const char *dir, const char *name, const char *from);
void shell_resize(int fd, int rows, int cols);
long shell_read(int fd, void *b, unsigned long n);       /* 読めた長さ。0 は終わり、-1 はまだ無い */
int shell_write(int fd, const char *b, unsigned long n); /* 全部書けたら 0 */
void shell_end(int fd, int pid);                         /* 閉じて、子を片付ける */
const char *shell_error(void);
