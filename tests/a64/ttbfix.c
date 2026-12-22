/*
 * SPDX-License-Identifier: MIT
 *
 * TBFIX (src/a64/tbfix.h) の直しが、このプロセスから見えるかを確かめる。shared cache の直す所 (26 は 24 か所、27.3 は 1 か所) を put と比べ、次に直しのある 64 KB の粒ごとに、隣のページ
 * (同じ粒の中) を mach_vm_protect の VM_PROT_COPY で写しにして (影があれば粒が切れる)、もう一度比べる。両方で put のままなら OK。影 (ydk_a64_shadow=1) の
 * 側で直した粒を置く形では、後の比べで 24 か所が元の中身に戻った (やめた。arch 層は直しのある粒を初めから穴にする)
 *   A64_DYN=ttbfix bash tests/a64/build-dyn.sh、dyn.ps1 -Ok ttbfix -Cmds '/apple/ttbfix'
 */
typedef unsigned char uint8_t;
typedef unsigned int uint32_t;
typedef unsigned long long uint64_t;
typedef unsigned long size_t;
#define YDK_TBFIX_NO_STDINT
#include "../../src/a64/tbfix.h"
extern int printf(const char *, ...);
extern const void *_dyld_get_shared_cache_range(size_t *length);
extern unsigned int mach_task_self_;
extern int mach_vm_protect(unsigned int task, uint64_t address, uint64_t size, int set_maximum, int new_protection);

static const struct tb_fix *fix;
static unsigned NF;

static int count(uint64_t slide, int show)
{
	int put = 0, old = 0, other = 0;
	for (unsigned k = 0; k < NF; k++) {
		const volatile uint32_t *w = (const volatile uint32_t *)(fix[k].va + slide);
		int p = 1, o = 1;
		for (uint32_t m = 0; m < fix[k].n; m++) {
			p &= w[m] == fix[k].put[m];
			o &= w[m] == fix[k].old[m];
		}
		put += p;
		old += o && !p;
		other += !p && !o;
		if (show && !p)
			printf("ttbfix:   %s (%#llx) が %s\n", fix[k].what, (unsigned long long)fix[k].va, o ? "元のまま" : "ほかの中身");
	}
	printf("ttbfix: 直した %d、元のまま %d、ほか %d (%u か所)\n", put, old, other, NF);
	return put == (int)NF;
}

int main(void)
{
	size_t len = 0;
	const unsigned char *base = _dyld_get_shared_cache_range(&len);
	if (!base) {
		printf("ttbfix: NG shared cache が無い\n");
		return 1;
	}
	const uint32_t moff = *(const uint32_t *)(base + 0x10);
	const uint64_t slide = (uint64_t)base - *(const uint64_t *)(base + moff);
	fix = tb_table(base + 0x58, &NF);
	int ok1 = count(slide, 1);
	/* 直しのある粒ごとに、隣のページ (同じ 64 KB の中) を写しにする */
	int cut = 0;
	uint64_t last = 0;
	for (unsigned k = 0; k < NF; k++) {
		const uint64_t g = (fix[k].va + slide) & ~0xffffull;
		if (g == last)
			continue;
		last = g;
		const uint64_t nb = ((fix[k].va + slide) & ~0xfffull) ^ 0x1000;
		if (mach_vm_protect(mach_task_self_, nb, 4096, 0, 0x10 | 2 | 1) == 0 && mach_vm_protect(mach_task_self_, nb, 4096, 0, 1) == 0)
			cut++;
	}
	printf("ttbfix: 隣のページを写しにした粒 %d\n", cut);
	int ok2 = count(slide, 1);
	printf("ttbfix: %s\n", ok1 && ok2 ? "OK" : "NG");
	return ok1 && ok2 ? 0 : 1;
}
