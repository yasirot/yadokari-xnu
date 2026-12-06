#pragma once
/* Apple の libsyscall の mach/mach_init.h の代わり。kextsymboltool が使う mach_vm_round_page だけ (4KB のページ) */
#include <stdint.h>
#ifndef mach_vm_round_page
#define mach_vm_round_page(x) (((uint64_t)(x) + 0xfffull) & ~0xfffull)
#endif
