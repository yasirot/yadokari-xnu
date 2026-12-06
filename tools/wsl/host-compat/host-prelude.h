#pragma once
/* host-cc がすべてのホストの道具のソースの先頭で読む。BSD の型 (u_int など) と Apple の sys/cdefs.h の拡張 */
#include <sys/types.h>
#include <apple-cdefs.h>
/* BSD の関数 (getprogname、setmode、getmode など) は libbsd のものを使う (host-cc がリンクのときに -lbsd を足す) */
#include <bsd/stdlib.h>
#include <bsd/unistd.h>
