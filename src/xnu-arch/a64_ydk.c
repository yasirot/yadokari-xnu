/*
 * SPDX-License-Identifier: MIT
 *
 * yadokari-xnu の arch 層: arm64 のプロセスの commpage (internal/design/arm64.md の段 3。パッチ 0048 の vm_map_exec から)。
 *
 * arm64 の libsystem は 0xFFFFFC000 (書き換わる値) と 0xFFFFF4000 (変わらない値) を読む。欄の並びは osfmk/arm/cpu_capabilities.h。
 * 2 つの番地で使う欄は重ならないので、同じ 1 枚を両方に読むだけで置く。時刻の欄は 0 のままにし、libsyscall にトラップを使わせる
 * (mach_absolute_time は ydkproc が x86_64 と同じ値を答える)。ページの大きさは、この XNU と同じ 4 KB と答える。
 */
#include <stdint.h>
#include <kern/debug.h>
#include <kern/locks.h>
#include <kern/startup.h>
#include <mach/vm_map.h>
#include <mach/mach_vm.h>
#include <ipc/ipc_port.h>
#include <machine/commpage.h>
#include <vm/vm_kern_xnu.h>
#include <vm/vm_map_xnu.h>
#include <vm/vm_map_internal.h>
#include <vm/vm_map_lock_internal.h>
#include <vm/vm_object_internal.h>
#include <vm/vm_fault.h>
#include <kern/kalloc.h>
#include <kern/clock.h>
#include <kern/timer_call.h>
#include <kern/task.h>
#include <i386/pmap.h>
#include <i386/pmap_internal.h>
#include <mach/shared_region.h>
#include <pexpert/pexpert.h>

#define A64_COMM_BASE 0x0000000FFFFFC000ull
#define A64_COMM_RO   0x0000000FFFFF4000ull

/* CPU の機能の印 (kHas*)。インタプリタ (src/a64) が受ける M1 の範囲だけ。BF16、I8MM、AFP、SME は立てない */
#define A64_CAPS (0x00000008ull /* FP16 */ | 0x00000040ull /* 128 バイトの行 */ | 0x00000100ull /* AdvSIMD */ | 0x00000200ull /* HPFPCvt */ | \
	0x00000400ull /* VFP */ | 0x00000800ull /* UCNormal */ | 0x00001000ull /* Event */ | 0x00002000ull /* FMA */ | 0x00004000ull /* FHM */ | \
	0x01000000ull /* Crypto */ | 0x02000000ull /* LSE */ | 0x04000000ull /* CRC32 */ | 0x80000000ull /* SHA512 */ | \
	0x0000000100000000ull /* SHA3 */ | 0x0000000200000000ull /* FCMA */ | 0x0000010000000000ull /* FlagM */ | \
	0x0000020000000000ull /* FlagM2 */ | 0x0000040000000000ull /* DotProd */ | 0x0000080000000000ull /* RDM */ | \
	0x0000200000000000ull /* SB */ | 0x0000400000000000ull /* FRINTTS */ | 0x0001000000000000ull /* LRCPC */ | \
	0x0002000000000000ull /* LRCPC2 */ | 0x0004000000000000ull /* JSCVT */ | 0x0008000000000000ull /* PAuth */ | \
	0x0010000000000000ull /* DPB */ | 0x0020000000000000ull /* DPB2 */ | 0x0040000000000000ull /* LSE2 */ | 0x0200000000000000ull /* DIT */)

extern char *commPagePtr64; /* x86_64 の commpage (カーネルの番地)。CPU の数とメモリの量を写す */

static LCK_GRP_DECLARE(a64_comm_grp, "ydk_a64_comm");
static LCK_MTX_DECLARE(a64_comm_mtx, &a64_comm_grp);
static ipc_port_t a64_comm_handle;
static uint8_t *a64_comm_kva;
static int a64_fast_mode = -1;

/* 起動の引数 ydk_a64_fast=1 (既定 0): arm64 起動経路の高速化 (commpage boottime / commpage 先置き / protfault / alloc_prof) */
int ydk_a64_fast_on(void);
int
ydk_a64_fast_on(void)
{
	if (a64_fast_mode < 0) {
		int v = 0;
		(void)PE_parse_boot_argn("ydk_a64_fast", &v, sizeof(v));
		a64_fast_mode = v > 0;
	}
	return a64_fast_mode;
}

/*
 * パッチ 0063 (vm_fault.c の vm_fault_page) から: 書くページを写し先の object (vo_copy) へ移す前に、その錠が取れなかった時の待ち方。
 * n は続けて失敗した回数。0 を返したらここで待ち終えている (呼び元は取り直す)。0 でなければ、その数で mutex_pause する。
 *
 * mutex_pause(1) は 50 µs のタイマーで眠る。arm64 のプロセスの fork の直後は、親 (ydk_forkcow) と子 (replay_ydk.c の fork_start) が
 * 同じページを同時に解くので、親がここで眠り、親が busy にしたページを子も待って、2 つとも 60 µs ほど止まっていた (27.3 で fork 1 回に
 * 約 2 回。2026-12-23)。錠は 1 µs ほどで空くので、初めの 5 回は眠らずに 1、2、4、8、16 µs 回って取り直す。錠は何も持っていない。
 * x86_64 のプロセスは前のまま。起動の引数 ydk_a64_faultspin=0 で切る
 */
#define A64_FAULTSPIN_N 5
uint32_t ydk_a64_fault_backoff(uint32_t n);
uint32_t
ydk_a64_fault_backoff(uint32_t n)
{
	extern bool ydk_a64_self(void);
	static int on = -1;
	if (on < 0) {
		int v = 1;
		(void)PE_parse_boot_argn("ydk_a64_faultspin", &v, sizeof(v));
		on = v > 0;
	}
	if (on == 0 || n == 0 || !ydk_a64_self()) {
		return n;
	}
	if (n > A64_FAULTSPIN_N) {
		return n - A64_FAULTSPIN_N;
	}
	uint64_t end = mach_absolute_time() + ((uint64_t)NSEC_PER_USEC << (n - 1));
	do {
		__builtin_ia32_pause();
	} while (mach_absolute_time() < end);
	return 0;
}

/*
 * 起動の引数 ydk_a64_commtime (既定 3): arm64 の commpage の時刻の欄。1: gettimeofday の欄、2: mach_absolute_time に mrs で時計を読ませる。
 * 欄が無いと、gettimeofday は svc -3 (mach_absolute_time) と svc 116 の 2 回、変換したコードから抜ける (88 ns。2026-12-24)
 */
static int
a64_commtime(void)
{
	static int v = -1;
	if (v < 0) {
		int n = 3;
		(void)PE_parse_boot_argn("ydk_a64_commtime", &n, sizeof(n));
		v = n & 3;
	}
	return v;
}
/*
 * タイマーの合流 (coalescing) を弱める (2026-12-25。起動の引数 ydk_a64_tcoal=0 で XNU のまま)。XNU は省電力のために、画面と操作のスレッドの待ちも
 * 12.5% (1 ms まで)、ふつうのスレッドは 25% (5 ms まで)、その下は 50% (20 ms まで) 遅らせてよいことにしている。8.3 ms (120 Hz の 1 コマ) の待ちが 2.1 ms
 * 遅れ、CoreAnimation と音の周期がずれていた。ここは電池の無い PC なので、上の 3 つを 1.6% (0.1 ms)、3% (0.5 ms)、6% (2 ms) までにする。
 * 裏の仕事の 3 つ (400% と、まとめる分) は変えない: 暇な時の CPU が増えないように
 */
static void
a64_tcoal(void)
{
	int v = 1;
	(void)PE_parse_boot_argn("ydk_a64_tcoal", &v, sizeof(v));
	if (v <= 0) {
		return;
	}
	static const struct {
		uint32_t scale;
		uint64_t max_ns;
	} t[3] = { { 6, 100 * NSEC_PER_USEC }, { 5, 500 * NSEC_PER_USEC }, { 4, 2 * NSEC_PER_MSEC } };
	for (int i = 0; i < 3; i++) {
		uint64_t a;
		nanoseconds_to_absolutetime(t[i].max_ns, &a);
		tcoal_prio_params.latency_qos_scale[i] = t[i].scale;
		tcoal_prio_params.latency_qos_abstime_max[i] = a;
	}
	tcoal_prio_params.timer_coalesce_fp_shift = 6;
	tcoal_prio_params.timer_coalesce_ts_shift = 5;
}
static void
a64_comm_fill(uint8_t *p)
{
	a64_tcoal(); /* 初めの arm64 のプロセスの時に 1 回 */
	const uint8_t *x = (const uint8_t *)commPagePtr64;
	uint8_t ncpu = x[0x22];
	memcpy(p, "commpage 64-bit\0", 16);
	*(uint64_t *)(p + 0x10) = A64_CAPS | ((uint64_t)ncpu << 16);
	*(uint16_t *)(p + 0x1e) = 3; /* 版 */
	*(uint32_t *)(p + 0x20) = (uint32_t)A64_CAPS | ((uint32_t)ncpu << 16);
	p[0x24] = PAGE_SHIFT; /* 32 ビット、64 ビット、カーネルのページの大きさ */
	p[0x25] = PAGE_SHIFT;
	p[0x37] = PAGE_SHIFT;
	*(uint16_t *)(p + 0x26) = 128;
	p[0x2f] = 1; /* CPU の組の数 */
	p[0x34] = x[0x34];
	p[0x35] = x[0x35];
	p[0x36] = x[0x36];
	*(uint64_t *)(p + 0x38) = *(const uint64_t *)(x + 0x38);
	*(uint32_t *)(p + 0x80) = 0x1b588bb3u; /* CPUFAMILY_ARM_FIRESTORM_ICESTORM (M1) */
	if (ydk_a64_fast_on()) {
		/* _COMM_PAGE_BOOTTIME_USEC: x86_64 (+0x0c8) → arm64 (+0x0a0)。0 のままだと libsystem が kern.boottime を毎回 34 回 sysctl する */
		*(uint64_t *)(p + 0xa0) = *(const uint64_t *)(x + 0xc8);
	}
	if (a64_commtime() & 2) {
		p[0x90] = 2; /* _COMM_PAGE_USER_TIMEBASE = USER_TIMEBASE_NOSPEC: mach_absolute_time は mrs CNTVCTSS_EL0 + 0x88 の欄 (0) */
	}
}

/*
 * パッチ 0064 (i386 の commpage_set_timestamp の終わり) から: gettimeofday の欄 (_COMM_PAGE_NEWTIMEOFDAY_DATA、+0x120) を x86_64 と同じ値にする。
 * mach_absolute_time は x86_64 と同じ値なので、そのまま使える。毎秒と、時刻を直す時に来る (直す前は全部 0 で、libsystem は XNU に聞く)。
 * commpage を作った直後は 0 のままで、次に来た時から効く。呼び元が時計の錠を持っているので、書くのはここだけ
 */
void ydk_a64_comm_timestamp(uint64_t tick, uint64_t sec, uint64_t frac, uint64_t scale, uint64_t per);
void
ydk_a64_comm_timestamp(uint64_t tick, uint64_t sec, uint64_t frac, uint64_t scale, uint64_t per)
{
	uint8_t *kva = __atomic_load_n(&a64_comm_kva, __ATOMIC_ACQUIRE);
	if (kva == NULL || !(a64_commtime() & 1)) {
		return;
	}
	volatile uint64_t *g = (volatile uint64_t *)(kva + 0x120);
	g[0] = 0;
	__atomic_thread_fence(__ATOMIC_RELEASE);
	g[1] = sec;
	g[2] = frac;
	g[3] = scale;
	g[4] = per;
	__atomic_thread_fence(__ATOMIC_RELEASE);
	g[0] = tick;
}

/* 1 枚を作って配線し、メモリの項目にする (osfmk/i386/commpage/commpage.c の commpage_allocate と同じ手順) */
static kern_return_t
a64_comm_make(void)
{
	mach_vm_offset_t ka = 0;
	vm_size_t size = PAGE_SIZE;
	ipc_port_t h = IPC_PORT_NULL;
	kern_return_t kr = mach_vm_map_kernel(kernel_map, vm_sanitize_wrap_addr_ref(&ka), PAGE_SIZE, 0,
	    VM_MAP_KERNEL_FLAGS_ANYWHERE(.vm_tag = VM_KERN_MEMORY_OSFMK), NULL, 0, FALSE, VM_PROT_ALL, VM_PROT_ALL, VM_INHERIT_NONE);
	if (kr != KERN_SUCCESS) {
		return kr;
	}
	kr = vm_map_wire_kernel(kernel_map, ka, ka + PAGE_SIZE, VM_PROT_DEFAULT, VM_KERN_MEMORY_OSFMK, FALSE);
	if (kr != KERN_SUCCESS) {
		return kr;
	}
	vm_map_ilk_lock(kernel_map);
	vm_map_entry_t e = vm_map_lookup(kernel_map, ka);
	if (e == VM_MAP_ENTRY_NULL || e->is_sub_map) {
		vm_map_ilk_unlock(kernel_map);
		return KERN_INVALID_ADDRESS;
	}
	VME_OBJECT(e)->copy_strategy = MEMORY_OBJECT_COPY_NONE; /* 利用者の側に置いても写しを作らない */
	vm_map_ilk_unlock(kernel_map);
	a64_comm_fill((uint8_t *)ka);
	__atomic_store_n(&a64_comm_kva, (uint8_t *)ka, __ATOMIC_RELEASE); /* ydk_a64_comm_timestamp は錠なしで読む */
	kr = mach_make_memory_entry(kernel_map, &size, ka, VM_PROT_READ, &h, NULL);
	if (kr == KERN_SUCCESS) {
		a64_comm_handle = h;
	}
	return kr;
}

void ydk_a64_commpage_enter(vm_map_t map);
void
ydk_a64_commpage_enter(vm_map_t map)
{
	static const uint64_t at[2] = { A64_COMM_BASE, A64_COMM_RO };
	kern_return_t kr = KERN_SUCCESS;
	lck_mtx_lock(&a64_comm_mtx);
	if (a64_comm_handle == IPC_PORT_NULL) {
		kr = a64_comm_make();
	} else if (a64_comm_kva != NULL && ydk_a64_fast_on()) {
		*(uint64_t *)(a64_comm_kva + 0xa0) = *(const uint64_t *)((const uint8_t *)commPagePtr64 + 0xc8);
	}
	lck_mtx_unlock(&a64_comm_mtx);
	for (int i = 0; i < 2 && kr == KERN_SUCCESS; i++) {
		mach_vm_offset_t va = at[i];
		kr = mach_vm_map_kernel(map, vm_sanitize_wrap_addr_ref(&va), PAGE_SIZE, 0, VM_MAP_KERNEL_FLAGS_FIXED(), a64_comm_handle, 0, FALSE,
		    VM_PROT_READ, VM_PROT_READ, VM_INHERIT_SHARE);
	}
	if (kr != KERN_SUCCESS) {
		kprintf("ydk: arm64 の commpage を置けない (%d)\n", kr); /* プロセスは commpage を読んだ所で落ちる */
	}
}

/* ydk_a64_tbfix_k=1: XNU が arm64e 共有領域の TBFIX を 1 度だけ直し終わった印と UUID を commpage の末尾 (+0xfc0) に書く */
void ydk_a64_comm_set_tbfix(const uint8_t uuid[16]);
void
ydk_a64_comm_set_tbfix(const uint8_t uuid[16])
{
	lck_mtx_lock(&a64_comm_mtx);
	if (a64_comm_kva == NULL) {
		(void)a64_comm_make();
	}
	if (a64_comm_kva != NULL) {
		memcpy(a64_comm_kva + 0xfc8, uuid, 16);
		__atomic_thread_fence(__ATOMIC_RELEASE);
		memcpy(a64_comm_kva + 0xfc0, "YDKTBFIX", 8);
	}
	lck_mtx_unlock(&a64_comm_mtx);
}

/*
 * exec の後の、arm64 の共有キャッシュのフォルトの先回り (2026-12-17)。考え方は replay_ydk.c の共有領域と同じ: 同じ名前のプログラムが前に触った
 * ページを、共有領域につないだ時にまとめて置く。x86_64 と違って影が無く、変換 (src/a64) が命令も読みで触るので、小さいプログラムでも 1,000 枚近い
 * (1 回 約 7 µs で、exec の 1/3 の時間だった)。表は x86_64 のものと分け、arm64 のプロセスが来るまでは何も取らない。
 * - 覚えるのは、つないでから 2 秒の間に触った共有領域のページ (番地 | 書きの印)。プロセスが消えるか、次につなぐものが来た時に、名前の表に足す
 * - AR_PROBE 回に 1 回は先に置かず、触ったものだけで表を入れ替える (使わなくなったページを落とす)
 * - 起動の引数 ydk_a64_replay=0 で使わない
 */
#define AR_CAP 3072
#define AR_SLOTS 64
#define AR_NAMES 128
#define AR_PROBE 32
#define AR_W 1ull

struct ar_slot {
	pmap_t pmap; /* NULL は空き */
	char name[17];
	uint64_t t0;
	uint64_t *va;
	volatile uint32_t n, closed;
	uint32_t merge;
};
struct ar_name {
	char name[17];
	uint32_t n, runs;
	uint64_t used;
	uint64_t *va; /* 番地の順 */
};
static struct ar_slot ar_slots[AR_SLOTS];
static struct ar_name ar_names[AR_NAMES];
static volatile int ar_open;  /* 記録しているスロットの数 (0 なら ydk_a64_replay_note はすぐ戻る) */
static int ar_on = -1;
static uint64_t ar_clock, ar_rec, ar_hits, ar_pages, ar_attach, ar_skip_sh;
static LCK_MTX_DECLARE(ar_mtx, &a64_comm_grp);

extern void proc_selfname(char *buf, int size);
extern int ydk_replay_sync_begin(pmap_t pmap);
extern kern_return_t ydk_rp_fault(int slot, vm_map_t map, uint64_t va, vm_prot_t prot);
extern void ydk_replay_sync_flush_ex(int slot, pmap_t pmap, uint64_t *vas, uint32_t n, int prefetch);

static void
ar_sort(uint64_t *a, uint32_t n)
{
	for (uint32_t start = n / 2, end = n; end > 1;) {
		uint64_t v;
		if (start > 0) {
			v = a[--start];
		} else {
			v = a[--end];
			a[end] = a[0];
		}
		uint32_t r = start, c;
		while ((c = 2 * r + 1) < end) {
			if (c + 1 < end && a[c + 1] > a[c]) {
				c++;
			}
			if (a[c] <= v) {
				break;
			}
			a[r] = a[c];
			r = c;
		}
		a[r] = v;
	}
}

/* 錠の中で: 記録を名前の表に入れ、スロットを空ける */
static void
ar_commit(struct ar_slot *s)
{
	__atomic_store_n(&s->closed, 1, __ATOMIC_SEQ_CST);
	uint32_t n = __atomic_load_n(&s->n, __ATOMIC_SEQ_CST);
	n = n > AR_CAP ? AR_CAP : n;
	struct ar_name *e = NULL, *old = &ar_names[0];
	for (int i = 0; i < AR_NAMES && e == NULL; i++) {
		if (ar_names[i].name[0] && strncmp(ar_names[i].name, s->name, sizeof(s->name)) == 0) {
			e = &ar_names[i];
		} else if (ar_names[i].used < old->used) {
			old = &ar_names[i];
		}
	}
	uint64_t *m = n > 0 || !s->merge ? kalloc_data(AR_CAP * sizeof(uint64_t), Z_WAITOK) : NULL;
	if (m != NULL) {
		if (e == NULL) {
			e = old;
			strlcpy(e->name, s->name, sizeof(e->name));
			e->n = 0;
			e->runs = 1;
		}
		ar_sort(s->va, n);
		uint32_t i = 0, j = 0, k = 0, en = s->merge ? e->n : 0;
		while ((i < n || j < en) && k < AR_CAP) {
			uint64_t v = j >= en || (i < n && s->va[i] < e->va[j]) ? s->va[i++] : e->va[j++];
			if (v == 0) {
				continue; /* 番号を取って、まだ書いていなかった欄 */
			}
			if (k > 0 && (m[k - 1] & ~(uint64_t)PAGE_MASK) == (v & ~(uint64_t)PAGE_MASK)) {
				m[k - 1] |= v & PAGE_MASK;
			} else {
				m[k++] = v;
			}
		}
		if (e->va != NULL) {
			kfree_data(e->va, AR_CAP * sizeof(uint64_t));
		}
		e->va = m;
		e->n = k;
		e->used = ++ar_clock;
	}
	__atomic_store_n(&s->pmap, NULL, __ATOMIC_RELEASE);
	__atomic_fetch_sub(&ar_open, 1, __ATOMIC_RELAXED);
}

/* shadow_ydk.c の ydk_shared_region_attached から */
void ydk_a64_replay_attach(task_t task);
void
ydk_a64_replay_attach(task_t task)
{
	if (ar_on < 0) {
		int v = 1;
		(void)PE_parse_boot_argn("ydk_a64_replay", &v, sizeof(v));
		nanoseconds_to_absolutetime(2 * NSEC_PER_SEC, &ar_rec);
		ar_on = v > 0;
	}
	char name[17] = "";
	if (!ar_on || task == TASK_NULL || task != current_task() || task->map == VM_MAP_NULL) {
		return;
	}
	proc_selfname(name, sizeof(name));
	uint64_t *va = kalloc_data(AR_CAP * sizeof(uint64_t), Z_WAITOK);
	if (name[0] == 0 || va == NULL) {
		kfree_data(va, AR_CAP * sizeof(uint64_t));
		return;
	}
	vm_map_t map = task->map;
	pmap_t pmap = vm_map_pmap(map);
	uint32_t n = 0, merge = 0;
	uint64_t now = mach_absolute_time();
	struct ar_slot *s = NULL;
	lck_mtx_lock(&ar_mtx);
	ar_attach++;
	for (int i = 0; i < AR_SLOTS; i++) {
		if (ar_slots[i].pmap != NULL && (ar_slots[i].pmap == pmap || now - ar_slots[i].t0 > ar_rec)) {
			ar_commit(&ar_slots[i]);
		}
		if (ar_slots[i].pmap == NULL && s == NULL) {
			s = &ar_slots[i];
		}
	}
	for (int i = 0; i < AR_NAMES; i++) {
		if (ar_names[i].name[0] && strncmp(ar_names[i].name, name, sizeof(name)) == 0) {
			ar_names[i].used = ++ar_clock;
			if (++ar_names[i].runs % AR_PROBE != 0) {
				n = ar_names[i].n;
				memcpy(va, ar_names[i].va, n * sizeof(uint64_t));
				merge = 1;
			}
			break;
		}
	}
	if (s != NULL && (s->va != NULL || (s->va = kalloc_data(AR_CAP * sizeof(uint64_t), Z_WAITOK)) != NULL)) {
		strlcpy(s->name, name, sizeof(s->name));
		bzero(s->va, AR_CAP * sizeof(uint64_t));
		s->t0 = now;
		s->n = 0;
		s->merge = merge;
		s->closed = 0;
		__atomic_store_n(&s->pmap, pmap, __ATOMIC_RELEASE);
		__atomic_fetch_add(&ar_open, 1, __ATOMIC_RELAXED);
	}
	lck_mtx_unlock(&ar_mtx);
	if (n > 0) {
		__atomic_fetch_add(&ar_hits, 1, __ATOMIC_RELAXED);
	}
	/*
	 * 影 (shadow_ydk.c、起動の引数 ydk_a64_shadow=1) が覆うページは先に入れない (入れると、その粒が影の穴になる)。影が無ければ何も覆わない
	 */
	extern void ydk_shadow_covers_batch(pmap_t pmap, const uint64_t *va_fl, uint32_t n, uint8_t *out);
	uint8_t cov[256];
	uint32_t kept = 0;
	for (uint32_t i = 0; i < n; i += 256) {
		uint32_t c = n - i < 256 ? n - i : 256;
		ydk_shadow_covers_batch(pmap, va + i, c, cov);
		for (uint32_t j = 0; j < c; j++) {
			if (!cov[j]) {
				va[kept++] = va[i + j];
			}
		}
	}
	__atomic_fetch_add(&ar_skip_sh, n - kept, __ATOMIC_RELAXED);
	n = kept;
	uint64_t done[256];
	for (uint32_t i = 0; i < n;) {
		uint32_t k = 0;
		int slot = ydk_replay_sync_begin(pmap);
		for (; i < n && k < 256; i++) {
			uint64_t a = va[i] & ~(uint64_t)PAGE_MASK;
			pt_entry_t *pte = pmap_pte(pmap, a);
			if (pte != NULL && (*pte & INTEL_PTE_VALID) && (!(va[i] & AR_W) || (*pte & INTEL_PTE_WRITE))) {
				continue;
			}
			if (ydk_rp_fault(slot, map, a, VM_PROT_READ | ((va[i] & AR_W) ? VM_PROT_WRITE : 0)) == KERN_SUCCESS) {
				done[k++] = a;
			}
		}
		ydk_replay_sync_flush_ex(slot, pmap, done, k, 1);
		__atomic_fetch_add(&ar_pages, k, __ATOMIC_RELAXED);
	}
	kfree_data(va, AR_CAP * sizeof(uint64_t));
}

/* user_ydk.c のフォルトの道から。1: 記録した (ほかの記録に入れない) */
int ydk_a64_replay_note(pmap_t pmap, uint64_t va, uint64_t err);
int
ydk_a64_replay_note(pmap_t pmap, uint64_t va, uint64_t err)
{
	if (__atomic_load_n(&ar_open, __ATOMIC_RELAXED) == 0 || va - SHARED_REGION_BASE_ARM64 >= SHARED_REGION_SIZE_ARM64) {
		return 0;
	}
	for (int i = 0; i < AR_SLOTS; i++) {
		struct ar_slot *s = &ar_slots[i];
		if (__atomic_load_n(&s->pmap, __ATOMIC_ACQUIRE) == pmap) {
			if (!__atomic_load_n(&s->closed, __ATOMIC_ACQUIRE) && mach_absolute_time() - s->t0 <= ar_rec && s->n < AR_CAP) {
				uint32_t k = __atomic_fetch_add(&s->n, 1, __ATOMIC_ACQ_REL);
				if (k < AR_CAP) {
					s->va[k] = (va & ~(uint64_t)PAGE_MASK) | ((err & 2) ? AR_W : 0);
				}
			}
			return 1;
		}
	}
	return 0;
}

/* プロセスの地図が消える時 (replay_ydk.c の ydk_replay_pmap_gone から) */
void ydk_a64_replay_gone(pmap_t pmap);
void
ydk_a64_replay_gone(pmap_t pmap)
{
	if (__atomic_load_n(&ar_open, __ATOMIC_RELAXED) == 0) {
		return;
	}
	for (int i = 0; i < AR_SLOTS; i++) {
		if (__atomic_load_n(&ar_slots[i].pmap, __ATOMIC_ACQUIRE) == pmap) {
			lck_mtx_lock(&ar_mtx);
			if (ar_slots[i].pmap == pmap) {
				ar_commit(&ar_slots[i]);
			}
			lck_mtx_unlock(&ar_mtx);
			return;
		}
	}
}

void ydk_a64_replay_dump(void);
void
ydk_a64_replay_dump(void)
{
	if (ar_attach > 0) {
		kprintf("ydk_a64_replay: つないだ %llu、記録が当たった %llu、先に置いた %llu 枚、影が覆うので飛ばした %llu 枚\n", ar_attach, ar_hits, ar_pages, ar_skip_sh);
	}
}
