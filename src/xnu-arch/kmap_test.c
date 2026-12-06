/*
 * SPDX-License-Identifier: MIT
 *
 * yadokari-xnu の arch 層: ホストの kmap / kunmap / kprotect を単独で試す (ydkd-xnu --test=kmap)。
 * pmap を書く前に、窓への 4KB の写しが思ったとおりに動くかを確かめる。最後に読み出しだけのページに書いて、ホストが
 * 例外を名指しすることを確かめる (戻らない)。
 */
#include <stdint.h>
#include <mach/vm_param.h>
#include <ydk_xnu/host.h>
#include <ydk_xnu/window.h>

extern const struct ydk_host_ops *ydk_host;
extern void kprintf(const char *fmt, ...) __printflike(1, 2);

#define PG 0x1000ull

static int fails;

static void
expect(const char *what, int ok)
{
	if (!ok) {
		fails++;
		kprintf("xnu: kmap NG %s\n", what);
	}
}

void ydk_test_kmap(void);
void
ydk_test_kmap(void)
{
	const struct ydk_host_ops *h = ydk_host;
	/* 窓のずっと上 (image から離れた所)。va2 は大きい placeholder の途中の 4KB */
	uint64_t va1 = VM_MIN_KERNEL_ADDRESS + (256ull << 30);
	uint64_t va2 = va1 + 0x13000;
	uint64_t pa = h->phys_size - PG, pb = h->phys_size - 2 * PG;
	volatile uint64_t *pm = (volatile uint64_t *)(uintptr_t)(YDK_PHYSMAP_BASE_XNU + pa);
	volatile uint64_t *pmb = (volatile uint64_t *)(uintptr_t)(YDK_PHYSMAP_BASE_XNU + pb);
	volatile uint64_t *v1 = (volatile uint64_t *)(uintptr_t)va1, *v2 = (volatile uint64_t *)(uintptr_t)va2;

	expect("map va1", h->kmap(ydk_host_addr(va1), pa, PG, YDK_PROT_READ | YDK_PROT_WRITE) == 0);
	expect("map va2", h->kmap(ydk_host_addr(va2), pa, PG, YDK_PROT_READ) == 0);
	*pm = 0x1122334455667788ull;
	expect("va1 sees physmap", *v1 == 0x1122334455667788ull);
	expect("va2 sees physmap", *v2 == 0x1122334455667788ull);
	*v1 = 42;
	expect("physmap sees va1", *pm == 42 && *v2 == 42);

	/* 外して置き直す (placeholder がもう 4KB ちょうどの場合) */
	expect("unmap va1", h->kunmap(ydk_host_addr(va1), PG) == 0);
	expect("unmap again is ok", h->kunmap(ydk_host_addr(va1), PG) == 0);
	expect("remap va1", h->kmap(ydk_host_addr(va1), pa, PG, YDK_PROT_READ | YDK_PROT_WRITE) == 0);
	expect("remapped va1 reads", *v1 == 42);

	/* 置いてある所に別のページを置く */
	*pmb = 7;
	expect("map over existing", h->kmap(ydk_host_addr(va1), pb, PG, YDK_PROT_READ | YDK_PROT_WRITE) == 0);
	expect("va1 now sees pb", *v1 == 7);

	/* 速さ: 置いて外すのを 1 万回 */
	uint64_t t0 = __builtin_ia32_rdtsc();
	for (int i = 0; i < 10000; i++) {
		h->kmap(ydk_host_addr(va2 + PG), pa, PG, YDK_PROT_READ);
		h->kunmap(ydk_host_addr(va2 + PG), PG);
	}
	uint64_t t1 = __builtin_ia32_rdtsc();
	kprintf("xnu: kmap map+unmap %llu tsc cycles each\n", (unsigned long long)((t1 - t0) / 10000));

	expect("protect va1 read-only", h->kprotect(ydk_host_addr(va1), PG, YDK_PROT_READ) == 0);
	expect("protect unmapped fails", h->kprotect(ydk_host_addr(va2 + PG), PG, YDK_PROT_READ) != 0);
	kprintf("xnu: kmap %s (%d NG)\n", fails ? "NG" : "ok", fails);

	/* 読み出しだけのページに書く。ホストが例外を名指しして止まる */
	*v1 = 1;
	kprintf("xnu: kmap write to read-only page did not fault\n");
}

/*
 * --test=fault: カーネルのページフォルトの受け渡し (ydkd-xnu → trap_ydk.c) を単独で試す。kernel_trap の代わりに
 * 試験用の手当て (ydk_trap_test_hook) を呼ばせ、手当てがページを置いて戻ったら、フォルトした命令が続き、レジスタと
 * フラグと割り込みの許可の印が元のままかを見る
 */
#include <i386/machine_routines.h>
#include <mach/i386/thread_status.h>

uint64_t ydk_fault_out[17];
extern void (*ydk_trap_test_hook)(x86_saved_state64_t *ss);
extern void ydk_fault_selftest(uint64_t addr);

static uint64_t fault_pa;
static int fault_hits;

static void
fault_hook_map(x86_saved_state64_t *ss)
{
	fault_hits++;
	ydk_host->kmap(ydk_host_addr(ss->cr2 & ~(PG - 1)), fault_pa, PG, YDK_PROT_READ | YDK_PROT_WRITE);
}

static void
fault_hook_protect(x86_saved_state64_t *ss)
{
	fault_hits++;
	ydk_host->kprotect(ydk_host_addr(ss->cr2 & ~(PG - 1)), PG, YDK_PROT_READ | YDK_PROT_WRITE);
}

static void
check_regs(const char *what)
{
	static const uint64_t want[16] = {
		0x1111111111111111ull, 0x2222222222222222ull, 0x3333333333333333ull, 0x4444444444444444ull, 0, 0,
		0x6666666666666666ull, 0, 0x8888888888888888ull, 0x9999999999999999ull, 0xaaaaaaaaaaaaaaaaull,
		0xbbbbbbbbbbbbbbbbull, 0xccccccccccccccccull, 0xddddddddddddddddull, 0xeeeeeeeeeeeeeeeeull,
		0xffffffffffffffffull,
	};
	for (int i = 0; i < 16; i++) {
		if (i == 4 || i == 5 || i == 7) {
			continue; /* rsp、rbp、rdi (番地) は決まった値ではない */
		}
		if (ydk_fault_out[i] != want[i]) {
			fails++;
			kprintf("xnu: fault NG %s gpr %d %#llx\n", what, i, (unsigned long long)ydk_fault_out[i]);
		}
	}
	if (!(ydk_fault_out[16] & 1)) {
		fails++;
		kprintf("xnu: fault NG %s CF lost\n", what);
	}
}

void ydk_test_fault(void);
void
ydk_test_fault(void)
{
	const struct ydk_host_ops *h = ydk_host;
	uint64_t va = VM_MIN_KERNEL_ADDRESS + (300ull << 30);
	fault_pa = h->phys_size - 3 * PG;
	volatile uint64_t *pm = (volatile uint64_t *)(uintptr_t)(YDK_PHYSMAP_BASE_XNU + fault_pa);
	fails = 0;

	/* 1. 置いていないページ (割り込みは許可の状態で) */
	*pm = 5;
	fault_hits = 0;
	ydk_trap_test_hook = fault_hook_map;
	(void)ml_set_interrupts_enabled(TRUE);
	ydk_fault_selftest(va);
	expect("not-present fault delivered once", fault_hits == 1);
	expect("not-present access completed", *pm == 6);
	expect("interrupts still enabled", ml_get_interrupts_enabled() == TRUE);
	check_regs("not-present");

	/* 2. 読み出しだけのページに書く (割り込みは禁止の状態で) */
	h->kprotect(ydk_host_addr(va), PG, YDK_PROT_READ);
	fault_hits = 0;
	ydk_trap_test_hook = fault_hook_protect;
	(void)ml_set_interrupts_enabled(FALSE);
	ydk_fault_selftest(va);
	expect("protection fault delivered once", fault_hits == 1);
	expect("protection access completed", *pm == 7);
	expect("interrupts still disabled", ml_get_interrupts_enabled() == FALSE);
	check_regs("protection");

	ydk_trap_test_hook = NULL;
	h->kunmap(ydk_host_addr(va), PG);
	kprintf("xnu: fault %s (%d NG)\n", fails ? "NG" : "ok", fails);
}
