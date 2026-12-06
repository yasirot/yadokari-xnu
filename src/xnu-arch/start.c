/*
 * SPDX-License-Identifier: MIT
 *
 * yadokari-xnu の arch 層の入口。ydkd-xnu が XNU の dylib を読み込んだあと、スタックを全部コミットしたホストの
 * スレッドで ydk_xnu_start を呼ぶ。
 *
 * 取り決め (src/xnu-arch/include/ydk_xnu/host.h) を確かめ、CPU 0 の cpu_data_t (XNU の cpu_data_master) を TLS に
 * 置き、XNU の書式の処理 (kprintf → _doprnt_log) で行を出し、窓の自己試験をする。--boot のときは XNU の起動
 * (boot.c) に進む。ほかは試験のためのモード。
 */
#include <stdint.h>
#include <i386/cpu_data.h>
#include <mach/vm_param.h>
#include <pexpert/pexpert.h>
#include <kern/debug.h>
#include <ydk_xnu/host.h>
#include <ydk_xnu/window.h>

/* CPU_DATA() (patches/xnu/0002、ydk_xnu/cpu_data.h) が読む TLS のスロットの番号 */
uint32_t ydk_cpu_tls_index;
/* ホストの取り決め。arch 層のほかのファイルが使う */
const struct ydk_host_ops *ydk_host;

/* osfmk/i386/mp_desc.c。CPU 0 の cpu_data_t (scdatas[0]。cpu_this などは静的に埋まっている) */
extern cpu_data_t *cpu_data_master;

extern const char version[];
void PE_init_kprintf(void);
void ydk_selftest_window(void);
void ydk_startup_dump(void);
int32_t ydk_boot(void);
void ydk_test_kmap(void);
void ydk_test_fault(void);
extern void ydk_test_missing_fn(void);
void ydk_call_on_stack(void (*fn)(void), uint64_t lo, uint64_t hi);

static uint32_t ydk_small_test;

__attribute__((noreturn))
static void
ydk_small_stack_test(void)
{
	if (ydk_small_test == YDK_TEST_SMALL_PANIC) {
		panic("ydk small stack panic %d", 7);
	} else if (ydk_small_test == YDK_TEST_SMALL_ASSERT) {
		assert(ydk_small_test != YDK_TEST_SMALL_ASSERT);
	}
	ydk_test_missing_fn();
	__builtin_unreachable();
}

/* 見張りの試験: 戻らない。呼んだ所の鎖に ydk_xnu_start が出ることを確かめるため、別の関数にする */
__attribute__((noinline, noreturn))
static void
ydk_test_hang(void)
{
	for (;;) {
		__asm__ volatile ("pause");
	}
}

/* 試験用: どこにも定義しない記号。ホストが「まだ無い記号」として扱うことを確かめる */
extern void ydk_test_missing_fn(void);
extern volatile int ydk_test_missing_data;
extern void hw_lock_byte_lock(volatile uint8_t *lock_byte);

__attribute__((visibility("default"), used))
int32_t
ydk_xnu_start(const struct ydk_host_ops *ops)
{
	if (!ops || ops->size != sizeof(*ops) || ops->version != YDK_HOST_OPS_VERSION) {
		return YDK_XNU_START_EBADOPS;
	}
	if (ops->cpu_tls_index >= 64) {
		return YDK_XNU_START_ETLSINDEX;
	}
	if (ops->ncpus < 1 || ops->ncpus > YDK_MAX_CPUS) {
		return YDK_XNU_START_EBADOPS;
	}
	ydk_host = ops;
	ydk_cpu_tls_index = ops->cpu_tls_index;

	/* CPU 0: XNU 自身の cpu_data_master を、CPU_DATA() (パッチ 0002) が読む TLS に置く (x86 では %gs の基準) */
	ops->tls_set(ydk_host_addr((uint64_t)(uintptr_t)cpu_data_master));

	PE_init_kprintf();
	kprintf("xnu: %s\n", version);
	kprintf("xnu: %d %#llx %s\n", 42, 0x1234abcdULL, current_cpu_datap() == cpu_data_master ? "cpu0" : "cpu?");
	/* カーネルの窓 (patches/xnu/0003): XNU 自身の VM_KERNEL_ADDRESS() で、XNU の中のデータがカーネルの範囲と判定されるか */
	kprintf("xnu: window %#llx-%#llx version %p %s\n", (unsigned long long)VM_MIN_KERNEL_AND_KEXT_ADDRESS,
	    (unsigned long long)VM_MAX_KERNEL_ADDRESS, version, VM_KERNEL_ADDRESS(version) ? "in-window" : "OUT-OF-WINDOW");
	/* 窓の番地がポインタの詰め込みを往復するか (selftest.c) */
	ydk_selftest_window();

	if (ops->test == YDK_TEST_CALL_MISSING) {
		ydk_test_missing_fn();
	} else if (ops->test == YDK_TEST_READ_MISSING) {
		return ydk_test_missing_data;
	} else if (ops->test == YDK_TEST_PANIC) {
		panic("ydk test panic %d", 42);
	} else if (ops->test == YDK_TEST_ASSERT) {
		assert(ops->test != YDK_TEST_ASSERT);
		kprintf("xnu: assert is compiled out\n");
	} else if (ops->test == YDK_TEST_HANG) {
		ydk_test_hang();
	} else if (ops->test == YDK_TEST_SMALL_PANIC || ops->test == YDK_TEST_SMALL_ASSERT ||
	    ops->test == YDK_TEST_SMALL_MISSING) {
		/* カーネルのスタックと同じ 16KB。TEB の範囲もこのスタックにする (cswitch_ydk.s) */
		static uint8_t small_stack[16384] __attribute__((aligned(16)));
		ydk_small_test = ops->test;
		ydk_call_on_stack(ydk_small_stack_test, ydk_host_addr((uint64_t)(uintptr_t)small_stack),
		    ydk_host_addr((uint64_t)(uintptr_t)(small_stack + sizeof(small_stack))));
	} else if (ops->test == YDK_TEST_FAULT) {
		ydk_test_fault();
	} else if (ops->test == YDK_TEST_KMAP) {
		ydk_test_kmap();
	} else if (ops->test == YDK_TEST_BOOT) {
		return ydk_boot();
	} else if (ops->test == YDK_TEST_DUMP_STARTUP) {
		ydk_startup_dump();
	} else if (ops->test == YDK_TEST_POISON) {
		/* osfmk/i386/i386_lock.s。%gs でプリエンプションの数を書くので、ホストが塞いでいる */
		static volatile uint8_t b;
		hw_lock_byte_lock(&b);
	}
	return YDK_XNU_START_OK;
}
