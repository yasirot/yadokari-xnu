#pragma once
/* Apple の sys/_types.h の代わり。sys/_types/ の小さなヘッダ (XNU の bsd/sys/_types を見せる) が使う __darwin_* の型 */
#include <i386/_types.h>
typedef __darwin_natural_t __darwin_mach_port_name_t;
typedef __darwin_mach_port_name_t __darwin_mach_port_t;
typedef unsigned char __darwin_uuid_t[16];
typedef char __darwin_uuid_string_t[37];
