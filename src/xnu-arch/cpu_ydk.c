/*
 * SPDX-License-Identifier: MIT
 *
 * yadokari-xnu の arch 層: 制御レジスタ (CR0、CR3、CR4) と MSR の影の値 (patches/xnu/0005 の proc_reg.h)。
 *
 * ユーザーモードでは特権命令を実行できず、実行すると ydkd-xnu の例外の処理が真似をする。スレッドの切り替えのたびに
 * CR0 (FPU の TS)、CR3 (pmap)、MSR (GS の基点など) を読み書きするので、ユーザーのプロセスとの往復ごとに数回の例外に
 * なっていた (往復の半分ほどの時間)。ここではただの変数に置く。
 * - CR の初めの値は ydkd-xnu の真似と同じ (CR0 は PE、MP、ET、NE、WP、PG)
 * - MSR は初めて読むときだけ本当の rdmsr を実行し (ydkd-xnu の真似の表の初めの値が返る)、後は表で答える。書いた値は
 *   表にだけ置く (ホストに伝える意味のある MSR は無い)
 * 影の値は CPU ごと (本物でも CR と MSR は CPU ごと)。今の CPU は cpu_number() で引く。XNU は CR / MSR をプリエンプションを
 * 止めて読み書きするので、途中でほかの CPU に移ることはない。
 */
#include <stdint.h>
#include <i386/cpu_number.h>
#include <i386/mp.h>
#include <ydk_xnu/host.h>

extern const struct ydk_host_ops *ydk_host;

/* CPU ごとの CR0、CR3、CR4 (0005 の proc_reg.h の ydk_cr0 などが ydk_cr_shadow() で引く) */
static uintptr_t ydk_crs[MAX_CPUS][4];

uintptr_t *ydk_cr_shadow(void);
uintptr_t *
ydk_cr_shadow(void)
{
	uintptr_t *c = ydk_crs[cpu_number()];
	if (c[3] == 0) {
		c[0] = 0x80050033;
		c[3] = 1; /* 初めの値を入れた */
	}
	return c;
}

#define YDK_MSRS 64
static struct {
	uint32_t msr;
	uint32_t used;
	uint64_t val;
} ydk_msrs_all[MAX_CPUS][YDK_MSRS];

static int
msr_find(uint32_t msr, int create)
{
	__typeof__(ydk_msrs_all[0][0]) *ydk_msrs = ydk_msrs_all[cpu_number()];
	for (int i = 0; i < YDK_MSRS; i++) {
		if (ydk_msrs[i].used && ydk_msrs[i].msr == msr) {
			return i;
		}
	}
	if (!create) {
		return -1;
	}
	for (int i = 0; i < YDK_MSRS; i++) {
		if (!ydk_msrs[i].used) {
			ydk_msrs[i].used = 1;
			ydk_msrs[i].msr = msr;
			ydk_msrs[i].val = 0;
			return i;
		}
	}
	return -1;
}

uint64_t ydk_rdmsr64(uint32_t msr);
uint64_t
ydk_rdmsr64(uint32_t msr)
{
	int i = msr_find(msr, 0);
	if (i >= 0) {
		return ydk_msrs_all[cpu_number()][i].val;
	}
	uint32_t lo, hi;
	__asm__ volatile ("rdmsr" : "=a" (lo), "=d" (hi) : "c" (msr)); /* ydkd-xnu が真似する (初めの値) */
	uint64_t v = ((uint64_t)hi << 32) | lo;
	if (msr == 0x35) {
		/*
		 * MSR_CORE_THREAD_COUNT: パッケージの中の有効なコア (31:16) とスレッド (15:0) の数。XNU の CPU の形
		 * (cpu_threads.c の topoParms) はここから決まる。ホストの --cpus の数のコアで、SMT は無いとする
		 */
		v = ((uint64_t)ydk_host->ncpus << 16) | ydk_host->ncpus;
	}
	i = msr_find(msr, 1);
	if (i >= 0) {
		ydk_msrs_all[cpu_number()][i].val = v;
	}
	return v;
}

void ydk_wrmsr64(uint32_t msr, uint64_t val);
void
ydk_wrmsr64(uint32_t msr, uint64_t val)
{
	int i = msr_find(msr, 1);
	if (i >= 0) {
		ydk_msrs_all[cpu_number()][i].val = val;
	} else {
		__asm__ volatile ("wrmsr" : : "c" (msr), "a" ((uint32_t)val), "d" ((uint32_t)(val >> 32)));
	}
}
