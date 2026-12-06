#pragma once
/* XNU の bsd/i386/_types.h のうち、Mach のヘッダが使うものだけ (__uint32_t などは glibc の bits/types.h にある) */
#include <sys/types.h>
typedef unsigned int __darwin_natural_t;
typedef long __darwin_intptr_t;
typedef unsigned long __darwin_size_t;
