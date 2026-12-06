#pragma once
/* libmacho の mach-o/arch.h の代わり。kextsymboltool が使う NXArchInfo と NXGetLocalArchInfo だけ */
#include <mach/machine.h>
#include <architecture/byte_order.h> /* enum NXByteOrder */
typedef struct {
	const char *name;
	cpu_type_t cputype;
	cpu_subtype_t cpusubtype;
	enum NXByteOrder byteorder;
	const char *description;
} NXArchInfo;

/* このビルド環境のホストは x86_64 (WSL2 の Ubuntu) */
static inline const NXArchInfo *NXGetLocalArchInfo(void)
{
	static const NXArchInfo host = {"x86_64", CPU_TYPE_X86_64, CPU_SUBTYPE_X86_64_ALL, NX_LittleEndian, "Intel x86-64"};
	return &host;
}
