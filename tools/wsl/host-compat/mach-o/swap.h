#pragma once
/*
 * libmacho の mach-o/swap.h の代わり。ホストとビルドする XNU がどちらも little endian なので、kextsymboltool が
 * バイト順の違うときにだけ呼ぶこれらは呼ばれない。呼ばれたら止まる (黙って間違った出力を作らない)。
 */
#include <stdio.h>
#include <stdlib.h>
#include <mach-o/arch.h>
#include <mach-o/loader.h>
#include <mach-o/nlist.h>

static inline void yx_swap_unsupported(const char *fn)
{
	fprintf(stderr, "%s: バイト順の入れ替えは yadokari-xnu のホストの道具では使えない\n", fn);
	abort();
}
#define YX_SWAP_STUB(name, type) \
	static inline void name(type *p, enum NXByteOrder o) { (void)p; (void)o; yx_swap_unsupported(#name); }
YX_SWAP_STUB(swap_mach_header, struct mach_header)
YX_SWAP_STUB(swap_mach_header_64, struct mach_header_64)
YX_SWAP_STUB(swap_segment_command, struct segment_command)
YX_SWAP_STUB(swap_segment_command_64, struct segment_command_64)
YX_SWAP_STUB(swap_symtab_command, struct symtab_command)
YX_SWAP_STUB(swap_uuid_command, struct uuid_command)
static inline void swap_nlist(struct nlist *p, uint32_t n, enum NXByteOrder o)
{
	(void)p; (void)n; (void)o;
	yx_swap_unsupported("swap_nlist");
}
static inline void swap_nlist_64(struct nlist_64 *p, uint32_t n, enum NXByteOrder o)
{
	(void)p; (void)n; (void)o;
	yx_swap_unsupported("swap_nlist_64");
}
