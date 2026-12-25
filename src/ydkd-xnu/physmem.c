/*
 * SPDX-License-Identifier: MIT
 *
 * ydkd-xnu: XNU の「物理メモリ」と、カーネルの窓への写し (arch 層の pmap がホストの取り決めで呼ぶ)。
 *
 * - 物理メモリは、ページファイル裏付けのセクション (大きさの合計は --mem)。区画 i の中の位置 + i * sec_size = 物理番地
 * - その全体を physmap (YDK_PHYSMAP_BASE、本物の 0xFFFFFE80... と下 44 ビットがそろう帯) に区画ごとのビューで続けて
 *   置く。XNU の phystokv はここを指す
 * - XNU の image はセクションの外 (kload が置いた) にある。静的な対応での image の物理番地 [0, image の終わり) は
 *   physmap の上では中身が違う (0 のページ) ので、触れたら例外で名前が出るよう PAGE_NOACCESS にする
 * - カーネルの窓への写し (pmap_enter など) は 4KB のページごとに 1 つのビューにする (docs/research の E1)。
 *   placeholder を 4KB に切り分けて置き換え、外すときは placeholder に戻す。隣の placeholder とはまとめない
 */
#include <windows.h>
#include <intrin.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include "perf.h"
#include "physmem.h"
#include "pageset.h"

static volatile LONG64 kps_same; /* kmap で同じものが置いてあって省いた回数 (下の physmem_kmap) */
#include "../xnu-arch/include/ydk_xnu/window.h"
#include "elog.h"

typedef PVOID(WINAPI *VirtualAlloc2_t)(HANDLE, PVOID, SIZE_T, ULONG, ULONG, void *, ULONG);
typedef PVOID(WINAPI *MapViewOfFile3_t)(HANDLE, HANDLE, PVOID, ULONG64, SIZE_T, ULONG, ULONG, void *, ULONG);
typedef BOOL(WINAPI *UnmapViewOfFile2_t)(HANDLE, PVOID, ULONG);
static VirtualAlloc2_t pVA2;
static MapViewOfFile3_t pMV3;
static UnmapViewOfFile2_t pUV2;

/*
 * 物理メモリは区画 (sec_size ずつ、最後は端数) ごとに別のセクションにする (YDK_PMSEC_MB、0 で全体を 1 個)。
 * 1 個の大きいセクションを多くのプロセスに 4KB のビューで置くと (ゲスト全体で 100〜200 万個)、Windows の裏の仕事が
 * そのセクションの錠を長く持ち、置く / 外すが約 31 ms の倍数ずつ待たされることがある (internal/design/mempressure.md)
 */
#define MAX_SECTIONS 4096
static HANDLE sections[MAX_SECTIONS];
static int nsections;
static uint64_t sec_size;
static uint64_t phys_size;
#define PG 0x1000ull

/*
 * 装置の範囲 (Metal の段 1。internal/design/metal-stage1.md の 1): RAM の後ろの物理番地。
 * - セクションの裏付けのあるもの (BAR 2 の region): physmap のその番地にもビューを置き、カーネルと ydkproc には RAM と
 *   同じ道 (4KB のビュー) で写す
 * - 裏付けの無いもの (BAR 0 のレジスタ。mmio): カーネルの窓に写す時は placeholder のまま残し、どの仮想番地がどの物理
 *   番地かを覚える (触ると例外になり、ydkd-xnu が 1 命令を真似る。physmem_mmio_lookup)。ydkproc には写せない
 */
#define MAX_DEVS 8
#define DEV_CHUNK_SHIFT 21 /* 2 MB 単位で自動コミット */
#define DEV_CHUNK (1ull << DEV_CHUNK_SHIFT)
#define DEV_MAX_CHUNKS 1024 /* 最大 2 GiB */
static struct dev_region {
	uint64_t pa, size;
	HANDLE sec; /* NULL なら mmio */
	uint8_t *at;
	int auto_commit;
	volatile LONG commit_bits[DEV_MAX_CHUNKS / 32];
	volatile LONG64 committed, faults;
} devs[MAX_DEVS];
static SRWLOCK dev_commit_lock = SRWLOCK_INIT;
static int ndevs;
/* カーネルの窓に写した mmio の範囲 (仮想番地 → 物理番地) */
#define MAX_MMIO_MAPS 64
static struct {
	uint64_t va, pa, size;
} mmio_maps[MAX_MMIO_MAPS];
static SRWLOCK mmio_lock = SRWLOCK_INIT;

static int dev_commit(struct dev_region *d, uint64_t off, uint64_t len)
{
	if (!d->auto_commit || !len)
		return 1;
	if (off >= d->size)
		return 0;
	if (len > d->size - off)
		len = d->size - off;
	uint64_t c0 = off >> DEV_CHUNK_SHIFT;
	uint64_t c1 = (off + len - 1) >> DEV_CHUNK_SHIFT;
	for (uint64_t c = c0; c <= c1; c++) {
		if (_bittest((const LONG *)&d->commit_bits[c >> 5], (LONG)(c & 31)))
			continue;
		AcquireSRWLockExclusive(&dev_commit_lock);
		int ok = 1;
		if (!_bittest((const LONG *)&d->commit_bits[c >> 5], (LONG)(c & 31))) {
			uint64_t co = c << DEV_CHUNK_SHIFT;
			uint64_t clen = d->size - co < DEV_CHUNK ? d->size - co : DEV_CHUNK;
			if (!VirtualAlloc(d->at + co, (SIZE_T)clen, MEM_COMMIT, PAGE_READWRITE)) {
				ok = 0;
			} else {
				_interlockedbittestandset(&d->commit_bits[c >> 5], (LONG)(c & 31));
				InterlockedAdd64(&d->committed, (LONG64)clen);
			}
		}
		ReleaseSRWLockExclusive(&dev_commit_lock);
		if (!ok)
			return 0;
	}
	return 1;
}

static int pa_commit_range(uint64_t pa, uint64_t size)
{
	if (pa < phys_size)
		return 1;
	for (int i = 0; i < ndevs; i++) {
		if (pa >= devs[i].pa && pa + size <= devs[i].pa + devs[i].size)
			return devs[i].auto_commit ? dev_commit(&devs[i], pa - devs[i].pa, size) : 1;
	}
	return 1;
}

/* pa の 4KB の裏付け: 1 = セクション (*sec と *off)、2 = mmio、0 = 無い */
static DWORD WINAPI ram_touch_thread(void *p); /* YDK_RAM_TOUCH=2 */

static int pa_backing_ex(uint64_t pa, HANDLE *sec, uint64_t *off, int do_commit)
{
	if (pa < phys_size) {
		*sec = sections[pa / sec_size];
		*off = pa % sec_size;
		return 1;
	}
	for (int i = 0; i < ndevs; i++) {
		if (pa >= devs[i].pa && pa < devs[i].pa + devs[i].size) {
			*sec = devs[i].sec;
			*off = pa - devs[i].pa;
			if (do_commit && devs[i].sec && devs[i].auto_commit && !dev_commit(&devs[i], *off, PG))
				return 0;
			return devs[i].sec ? 1 : 2;
		}
	}
	return 0;
}

static int pa_backing(uint64_t pa, HANDLE *sec, uint64_t *off)
{
	return pa_backing_ex(pa, sec, off, 1);
}

/* [pa, pa + size) が RAM か 1 つの装置の範囲に収まるか */
static int pa_range_ok(uint64_t pa, uint64_t size)
{
	if (pa + size < pa)
		return 0;
	if (pa + size <= phys_size)
		return 1;
	for (int i = 0; i < ndevs; i++)
		if (pa >= devs[i].pa && pa + size <= devs[i].pa + devs[i].size)
			return 1;
	return 0;
}

static int dev_overlaps(uint64_t pa, uint64_t size)
{
	if (pa < phys_size)
		return 1;
	for (int i = 0; i < ndevs; i++)
		if (pa < devs[i].pa + devs[i].size && devs[i].pa < pa + size)
			return 1;
	return 0;
}

void *physmem_add_device(uint64_t pa, uint64_t size, int reserve)
{
	if ((pa | size) & 0xffff || !size || ndevs == MAX_DEVS || dev_overlaps(pa, size))
		return NULL;
	if (reserve == 2 && ((size + DEV_CHUNK - 1) >> DEV_CHUNK_SHIFT) > DEV_MAX_CHUNKS)
		reserve = 0;
	HANDLE s = CreateFileMappingA(INVALID_HANDLE_VALUE, NULL, PAGE_EXECUTE_READWRITE | (reserve ? SEC_RESERVE : SEC_COMMIT),
				      (DWORD)(size >> 32), (DWORD)size, NULL);
	if (!s) {
		eprintf("ydkd-xnu: 装置の範囲 %#llx (%llu MB) のセクションを作れない (err=%lu)\n", (unsigned long long)pa,
			(unsigned long long)(size >> 20), GetLastError());
		return NULL;
	}
	uint8_t *at = (uint8_t *)(uintptr_t)(YDK_PHYSMAP_BASE + pa);
	if (pVA2(GetCurrentProcess(), at, size, MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS, NULL, 0) != at ||
	    pMV3(s, GetCurrentProcess(), at, 0, size, MEM_REPLACE_PLACEHOLDER, PAGE_READWRITE, NULL, 0) != at) {
		eprintf("ydkd-xnu: physmap の %p に装置の範囲を置けない (err=%lu)\n", (void *)at, GetLastError());
		CloseHandle(s);
		return NULL;
	}
	memset(&devs[ndevs], 0, sizeof devs[ndevs]);
	devs[ndevs].pa = pa;
	devs[ndevs].size = size;
	devs[ndevs].sec = s;
	devs[ndevs].at = at;
	devs[ndevs].auto_commit = reserve == 2;
	ndevs++;
	return at;
}

int physmem_dev_precommit(uint64_t pa, uint64_t off, uint64_t len)
{
	for (int i = 0; i < ndevs; i++) {
		if (devs[i].pa == pa && devs[i].auto_commit)
			return dev_commit(&devs[i], off, len);
	}
	return 1;
}

static int kps_lookup_pa(uint64_t va, uint64_t *pa_out);

int physmem_dev_fault(uint64_t addr)
{
	for (int i = 0; i < ndevs; i++) {
		struct dev_region *d = &devs[i];
		if (!d->auto_commit || !d->at)
			continue;
		uint64_t lo = (uint64_t)(uintptr_t)d->at;
		if (addr >= lo && addr < lo + d->size) {
			if (dev_commit(d, addr - lo, 1)) {
				InterlockedIncrement64(&d->faults);
				return 1;
			}
			return 0;
		}
	}
	/* カーネルの窓 (physmem_kmap) に写した BAR 2 の未コミット領域への初回アクセス */
	if (addr >= YDK_KERNEL_WINDOW_BASE && addr < YDK_KERNEL_WINDOW_BASE + YDK_KERNEL_WINDOW_SIZE) {
		uint64_t pa = 0;
		if (kps_lookup_pa(addr & ~(PG - 1), &pa)) {
			for (int i = 0; i < ndevs; i++) {
				struct dev_region *d = &devs[i];
				if (d->auto_commit && pa >= d->pa && pa < d->pa + d->size) {
					if (dev_commit(d, pa - d->pa, PG)) {
						InterlockedIncrement64(&d->faults);
						return 1;
					}
					return 0;
				}
			}
		}
	}
	return 0;
}

void physmem_dev_report(void)
{
	for (int i = 0; i < ndevs; i++) {
		struct dev_region *d = &devs[i];
		if (!d->auto_commit)
			continue;
		eprintf("ydkd-xnu: 装置の範囲 %#llx: コミット %llu / %llu MB (VEH フォルト %lld 回)\n",
			(unsigned long long)d->pa, (unsigned long long)(d->committed >> 20),
			(unsigned long long)(d->size >> 20), (long long)d->faults);
	}
}

int physmem_ram_ranges(struct physmem_range *out, int max)
{
	int n = 0;
	for (int i = 0; i < nsections && n < max; i++, n++) {
		out[n].pa = (uint64_t)i * sec_size;
		out[n].size = phys_size - out[n].pa < sec_size ? phys_size - out[n].pa : sec_size;
		out[n].section = sections[i];
	}
	return n;
}

int physmem_add_mmio(uint64_t pa, uint64_t size)
{
	if ((pa | size) & (PG - 1) || !size || ndevs == MAX_DEVS || dev_overlaps(pa, size))
		return -1;
	devs[ndevs].pa = pa;
	devs[ndevs].size = size;
	devs[ndevs].sec = NULL;
	ndevs++;
	return 0;
}

int physmem_mmio_lookup(uint64_t va, uint64_t *pa)
{
	int hit = 0;
	AcquireSRWLockShared(&mmio_lock);
	for (int i = 0; i < MAX_MMIO_MAPS; i++) {
		if (mmio_maps[i].size && va >= mmio_maps[i].va && va < mmio_maps[i].va + mmio_maps[i].size) {
			*pa = mmio_maps[i].pa + (va - mmio_maps[i].va);
			hit = 1;
			break;
		}
	}
	ReleaseSRWLockShared(&mmio_lock);
	return hit;
}

/* カーネルの窓の mmio の写しを覚える / 消す ([va, va + size) に掛かるものを全部) */
static int mmio_note(uint64_t va, uint64_t pa)
{
	int ok = 0;
	AcquireSRWLockExclusive(&mmio_lock);
	for (int i = 0; i < MAX_MMIO_MAPS; i++) {
		if (mmio_maps[i].size && mmio_maps[i].va + mmio_maps[i].size == va &&
		    mmio_maps[i].pa + mmio_maps[i].size == pa) {
			mmio_maps[i].size += PG; /* 続きのページは前の記録に足す */
			ok = 1;
			break;
		}
	}
	for (int i = 0; !ok && i < MAX_MMIO_MAPS; i++) {
		if (!mmio_maps[i].size) {
			mmio_maps[i].va = va;
			mmio_maps[i].pa = pa;
			mmio_maps[i].size = PG;
			ok = 1;
		}
	}
	ReleaseSRWLockExclusive(&mmio_lock);
	return ok ? 0 : -1;
}
static void mmio_forget(uint64_t va, uint64_t size)
{
	AcquireSRWLockExclusive(&mmio_lock);
	for (int i = 0; i < MAX_MMIO_MAPS; i++)
		if (mmio_maps[i].size && mmio_maps[i].va < va + size && va < mmio_maps[i].va + mmio_maps[i].size)
			mmio_maps[i].size = 0; /* BAR 0 は 1 ページで、外す時は丸ごと外す */
	ReleaseSRWLockExclusive(&mmio_lock);
}

static DWORD win_prot(uint32_t prot)
{
	int r = prot & YDK_PROT_READ, w = prot & YDK_PROT_WRITE, x = prot & YDK_PROT_EXEC;
	if (x)
		return w ? PAGE_EXECUTE_READWRITE : r ? PAGE_EXECUTE_READ : PAGE_EXECUTE;
	if (w)
		return PAGE_READWRITE;
	return r ? PAGE_READONLY : PAGE_NOACCESS;
}

/*
 * 区画の大きさ (YDK_PMSEC_MB。既定は 64 MB、0 か全体以上なら前の形の 1 個)。2 つのゲストを同時に動かした比べ
 * (役を入れ替えて 2 回) で、System のスレッドが走る間、1 個の形は umap が 1 回 7〜16 ms、64 MB ずつは 0.02 ms のまま
 */
static uint64_t pick_sec_size(uint64_t size)
{
	uint64_t mb = 64;
	const char *e = getenv("YDK_PMSEC_MB");
	if (e && *e)
		mb = strtoull(e, NULL, 10);
	uint64_t s = mb << 20;
	if (!s || s >= size)
		return size;
	if (size / s + 1 > MAX_SECTIONS)
		s = (size / MAX_SECTIONS + 0xfffff) & ~0xfffffull;
	return s;
}

int physmem_init(uint64_t size, uint64_t static_end, char *err, size_t errlen)
{
	HMODULE k = GetModuleHandleA("kernelbase.dll");
	pVA2 = (VirtualAlloc2_t)(void *)GetProcAddress(k, "VirtualAlloc2");
	pMV3 = (MapViewOfFile3_t)(void *)GetProcAddress(k, "MapViewOfFile3");
	pUV2 = (UnmapViewOfFile2_t)(void *)GetProcAddress(k, "UnmapViewOfFile2");
	if (!pVA2 || !pMV3 || !pUV2) {
		snprintf(err, errlen, "VirtualAlloc2 / MapViewOfFile3 / UnmapViewOfFile2 が無い");
		return -1;
	}
	if (size & 0xffff) {
		snprintf(err, errlen, "物理メモリの大きさ %#llx が 64KB の倍数でない", (unsigned long long)size);
		return -1;
	}
	phys_size = size;
	sec_size = pick_sec_size(size);
	nsections = (int)((size + sec_size - 1) / sec_size);
	uint8_t *pm = pVA2(GetCurrentProcess(), (void *)YDK_PHYSMAP_BASE, size, MEM_RESERVE | MEM_RESERVE_PLACEHOLDER,
			   PAGE_NOACCESS, NULL, 0);
	if (pm != (void *)YDK_PHYSMAP_BASE) {
		snprintf(err, errlen, "physmap [%#llx, +%#llx) を予約できない (err=%lu)", YDK_PHYSMAP_BASE,
			 (unsigned long long)size, GetLastError());
		return -1;
	}
	uint64_t prot_end = (static_end + PG - 1) & ~(PG - 1);
	for (int i = 0; i < nsections; i++) {
		uint64_t off = (uint64_t)i * sec_size, len = size - off < sec_size ? size - off : sec_size;
		/* placeholder を区画ごとに切る (最後の区画は切った残り) */
		if (i + 1 < nsections && !VirtualFree(pm + off, len, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER)) {
			snprintf(err, errlen, "physmap の placeholder を区画 %d に切れない (err=%lu)", i, GetLastError());
			return -1;
		}
		/* 実行できるビューを置くには、セクションを PAGE_EXECUTE_READWRITE で作る (E1) */
		sections[i] = CreateFileMappingA(INVALID_HANDLE_VALUE, NULL, PAGE_EXECUTE_READWRITE | SEC_COMMIT,
						 (DWORD)(len >> 32), (DWORD)len, NULL);
		if (!sections[i]) {
			snprintf(err, errlen, "物理メモリのセクション %d (%llu MB) を作れない (err=%lu)", i,
				 (unsigned long long)(len >> 20), GetLastError());
			return -1;
		}
		if (pMV3(sections[i], GetCurrentProcess(), pm + off, 0, len, MEM_REPLACE_PLACEHOLDER, PAGE_READWRITE, NULL, 0) !=
		    pm + off) {
			snprintf(err, errlen, "physmap に物理メモリの区画 %d を置けない (err=%lu)", i, GetLastError());
			return -1;
		}
		/* image の分 [0, prot_end) は NOACCESS (VirtualProtect はビューの境を越えられないので区画ごとに) */
		if (off < prot_end) {
			DWORD old;
			uint64_t n = prot_end - off < len ? prot_end - off : len;
			if (!VirtualProtect(pm + off, n, PAGE_NOACCESS, &old)) {
				snprintf(err, errlen, "physmap の image の分を NOACCESS にできない (err=%lu)", GetLastError());
				return -1;
			}
		}
	}
	if (nsections > 1)
		eprintf("ydkd-xnu: 物理メモリ %llu MB を %d 個のセクション (%llu MB ずつ) に分けた\n",
			(unsigned long long)(size >> 20), nsections, (unsigned long long)(sec_size >> 20));
	/*
	 * 調べ (環境変数 YDK_RAM_TOUCH=1): 物理メモリの全部に 1 回触って、Windows のページを先に持たせる。まだ触っていない
	 * ページは、XNU が初めて書く時に Windows が用意して 0 にする (demand-zero) 手間が掛かる。cpm_allocate (続きの物理
	 * ページ、user_ydk.c の ct_begin) は物理メモリを頭から順に走るので、短い起動では毎回まだ触っていないページを取る
	 */
	{
		const char *e = getenv("YDK_RAM_TOUCH");
		if (e && *e == '2') {
			/*
			 * 2: 裏のスレッドで読むだけ (起動を待たせない。読みでも Windows はページを用意する。書くと XNU が同時に書いた
			 * 値を上書きしうるので書かない)
			 */
			static struct { uint8_t *pm; uint64_t lo, hi; } arg;
			arg.pm = pm;
			arg.lo = prot_end;
			arg.hi = size;
			HANDLE th = CreateThread(NULL, 0, ram_touch_thread, &arg, 0, NULL);
			if (th) {
				SetThreadPriority(th, THREAD_PRIORITY_BELOW_NORMAL);
				CloseHandle(th);
			}
		}
		if (e && *e == '1') {
			LARGE_INTEGER f, a, b;
			QueryPerformanceFrequency(&f);
			QueryPerformanceCounter(&a);
			for (uint64_t o = prot_end; o < size; o += PG)
				*(volatile uint8_t *)(pm + o) = *(volatile uint8_t *)(pm + o);
			QueryPerformanceCounter(&b);
			eprintf("ydkd-xnu: 物理メモリ %llu MB に先に触った (YDK_RAM_TOUCH=1、%.0f ms)\n", (unsigned long long)(size >> 20),
				(double)(b.QuadPart - a.QuadPart) * 1000.0 / (double)f.QuadPart);
		}
	}
	return 0;
}

uint64_t physmem_size(void)
{
	return phys_size;
}

/* YDK_RAM_TOUCH=2 の裏のスレッド: 物理メモリを頭から読むだけ */
static DWORD WINAPI ram_touch_thread(void *p)
{
	struct { uint8_t *pm; uint64_t lo, hi; } *a = p;
	LARGE_INTEGER f, t0, t1;
	QueryPerformanceFrequency(&f);
	QueryPerformanceCounter(&t0);
	uint64_t sum = 0;
	for (uint64_t o = a->lo; o < a->hi; o += PG)
		sum += *(volatile uint8_t *)(a->pm + o);
	QueryPerformanceCounter(&t1);
	eprintf("ydkd-xnu: 物理メモリ %llu MB を裏で読んだ (YDK_RAM_TOUCH=2、%.0f ms、%llu)\n",
		(unsigned long long)((a->hi - a->lo) >> 20), (double)(t1.QuadPart - t0.QuadPart) * 1000.0 / (double)f.QuadPart,
		(unsigned long long)(sum & 1));
	return 0;
}

/* YDK_PERF: physmem_map の内訳 (VirtualQueryEx、64KB の placeholder を作る、4KB を切り出す、MapViewOfFile3) */
static volatile LONG64 pf_q_n, pf_q_t, pf_a_n, pf_a_t, pf_s_n, pf_s_t, pf_m_n, pf_m_t, pf_u_n, pf_u_t;
#define PF_T0() uint64_t pf_t0 = ydk_perf ? __rdtsc() : 0
#define PF_ADD(n, t)                                                    \
	do {                                                            \
		if (ydk_perf) {                                         \
			InterlockedIncrement64(&(n));                   \
			InterlockedAdd64(&(t), (LONG64)(__rdtsc() - pf_t0)); \
		}                                                       \
	} while (0)

/*
 * YDK_PERF: 4KB の切り出しを番地の帯ごとに数える (12-15。使い回した ydkproc でも切り出しが 1 プロセス約 110 回残る訳を探す):
 * 0 = 4GB 未満、1 = 本体とヒープ [4GB, 0x600000000000)、2 = nano malloc [0x600000000000, 0x600040000000)、
 * 3 = その上からスタックの下 [0x600040000000, 0x7ff000000000)、4 = スタックのあたり [0x7ff000000000, 0x7ff800000000)、
 * 5 = 共有キャッシュと commpage [0x7ff800000000, ...)。[6..11] は同じ帯の physmem_map_in_ph (問わずに切り出す道) の分
 */
static volatile LONG64 pf_split_band[12];
static void split_note(uint64_t va, int known)
{
	if (!ydk_perf)
		return;
	int b = va < 0x100000000ull ? 0 : va < 0x600000000000ull ? 1 : va < 0x600040000000ull ? 2 :
		va < 0x7ff000000000ull ? 3 : va < 0x7ff800000000ull ? 4 : 5;
	InterlockedIncrement64(&pf_split_band[b + (known ? 6 : 0)]);
}

void physmem_perf_dump(double tsc_per_us)
{
	eprintf("ydkd-xnu: perf: physmem_map の内訳 (回数 / 平均µs): VirtualQueryEx %lld / %.2f、64KB の placeholder %lld / %.2f、"
		"切り出し %lld / %.2f、MapViewOfFile3 %lld / %.2f\n", (long long)pf_q_n, pf_q_n ? pf_q_t / tsc_per_us / pf_q_n : 0,
		(long long)pf_a_n, pf_a_n ? pf_a_t / tsc_per_us / pf_a_n : 0, (long long)pf_s_n, pf_s_n ? pf_s_t / tsc_per_us / pf_s_n : 0,
		(long long)pf_m_n, pf_m_n ? pf_m_t / tsc_per_us / pf_m_n : 0);
	eprintf("ydkd-xnu: perf: 切り出しの帯 (問い合わせの道 / 問わずの道): 4GB 未満 %lld / %lld、本体とヒープ %lld / %lld、nano %lld / %lld、"
		"その上 %lld / %lld、スタックのあたり %lld / %lld、共有キャッシュ %lld / %lld\n",
		(long long)pf_split_band[0], (long long)pf_split_band[6], (long long)pf_split_band[1], (long long)pf_split_band[7],
		(long long)pf_split_band[2], (long long)pf_split_band[8], (long long)pf_split_band[3], (long long)pf_split_band[9],
		(long long)pf_split_band[4], (long long)pf_split_band[10], (long long)pf_split_band[5], (long long)pf_split_band[11]);
	eprintf("ydkd-xnu: perf: physmem_unmap の VirtualQueryEx %lld 回、平均 %.2f µs\n", (long long)pf_u_n,
		pf_u_n ? pf_u_t / tsc_per_us / pf_u_n : 0);
	eprintf("ydkd-xnu: perf: kmap で同じものが置いてあって省いた %lld 回\n", (long long)kps_same);
}

/*
 * va の 4KB が今どうなっているか: 0 = placeholder (4KB ちょうど)、1 = もっと大きい placeholder の一部、2 = ビュー、
 * 3 = 何も無い (MEM_FREE。ほかのプロセスでは、最初はここに placeholder を作る)、-1 = それ以外 (Windows が使っている)
 */
static int page_state(HANDLE p, uint8_t *va)
{
	MEMORY_BASIC_INFORMATION mbi;
	PF_T0();
	SIZE_T qr = VirtualQueryEx(p, va, &mbi, sizeof mbi);
	PF_ADD(pf_q_n, pf_q_t);
	if (!qr)
		return -1;
	if (mbi.Type == MEM_MAPPED)
		return ((uint8_t *)mbi.AllocationBase == va && mbi.RegionSize == PG) ? 2 : 4;
	if (mbi.State == MEM_FREE)
		return 3;
	if (mbi.State == MEM_RESERVE && mbi.Type == MEM_PRIVATE)
		return ((uint8_t *)mbi.AllocationBase == va && mbi.RegionSize == PG) ? 0 : 1;
	return -1;
}
/*
 * 環境変数 YDK_PH_KNOWN=1: 自分の操作が成功した後の状態は問い直さない (64KB の placeholder を作れたら、その中の 4KB は
 * 「大きい placeholder の一部」、4KB を切り出せたら「4KB ちょうどの placeholder」)。新しい ydkproc に初めて置くページは
 * 問い合わせ 2〜3 回 (1 回 約 0.95 µs) を払っていた (internal/todo/decisions-2026-12-04.md)
 */
int physmem_ph_known_on(void)
{
	static int v = -1;
	if (v < 0) {
		const char *e = getenv("YDK_PH_KNOWN");
		v = e && *e == '1';
	}
	return v;
}

/* va の 4KB を、4KB ちょうどの placeholder にする (ビューなら外す、何も無ければ作る) */
static int to_placeholder(HANDLE p, uint8_t *va)
{
	int trust = physmem_ph_known_on();
	int st = page_state(p, va);
	if (st == 2 || st == 4) {
		if (!pUV2(p, va, MEM_PRESERVE_PLACEHOLDER))
			return -1;
		st = (st == 2 && trust) ? 0 : page_state(p, va);
	}
	if (st == 3) {
		/*
		 * 割り当ての単位 (64KB) で placeholder を作ってから 4KB を切り出す (64KB の境でない所に 4KB の placeholder を
		 * 直接作ると、MapViewOfFile3 が置き換えられない)
		 */
		uint8_t *base = (uint8_t *)((uintptr_t)va & ~(uintptr_t)0xffff);
		PF_T0();
		void *r = pVA2(p, base, 0x10000, MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS, NULL, 0);
		PF_ADD(pf_a_n, pf_a_t);
		if (r != base)
			return -1;
		st = trust ? 1 : page_state(p, va);
	}
	if (st == 1) {
		/* 大きい placeholder から 4KB を切り出す */
		PF_T0();
		BOOL ok = VirtualFreeEx(p, va, PG, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER);
		PF_ADD(pf_s_n, pf_s_t);
		split_note((uint64_t)(uintptr_t)va, 0);
		if (!ok)
			return -1;
		st = trust ? 0 : page_state(p, va);
	}
	return st == 0 ? 0 : -1;
}

/*
 * YDK_PH_KNOWN=1 の形: va の 4KB が、自分で作った大きい placeholder (64KB) の一部と分かっている時に、問わずに切り出して
 * 置く。断られたら -2 (呼ぶ側は physmem_map でやり直す。切り出した後に MapViewOfFile3 だけ断られた時も、その 4KB は
 * placeholder のままなので physmem_map が拾う)
 */
int32_t physmem_map_in_ph(HANDLE p, uint64_t va, uint64_t pa, uint32_t prot)
{
	if ((va | pa) & (PG - 1) || !pa_range_ok(pa, PG))
		return -1;
	uint64_t qoff = 0;
	HANDLE qs = NULL;
	if (pa_backing_ex(pa, &qs, &qoff, p != GetCurrentProcess()) != 1)
		return -2;
	uint8_t *a = (uint8_t *)(uintptr_t)va;
	{
		PF_T0();
		BOOL ok = VirtualFreeEx(p, a, PG, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER);
		PF_ADD(pf_s_n, pf_s_t);
		split_note(va, 1);
		if (!ok)
			return -2;
	}
	PF_T0();
	void *v = pMV3(qs, p, a, qoff, PG, MEM_REPLACE_PLACEHOLDER, win_prot(prot), NULL, 0);
	PF_ADD(pf_m_n, pf_m_t);
	return v == a ? 0 : -2;
}

/*
 * 環境変数 YDK_BIGVIEW=1 の形 (計画の 5 番の段 2): 続いた物理ページ [pa, pa + size) を、ほかのプロセスの [va, va + size)
 * に 1 つのビューで置く (size は 64KB の倍数 (YDK_BIGVIEW=2 で 64KB より大きく)、va は 64KB の境)。その場所は、空き /
 * ちょうどの placeholder / 小さい placeholder の並び (まとめる) / 大きい placeholder の一部 (切り出す) のどれかなら、
 * ちょうどの placeholder にしてから置く。それ以外や、
 * 区画をまたぐ時は -2 (呼ぶ側は 1 ページずつ置く)。exp/e14-view-batch: 置く + 外すが 4KB のビュー 16 枚の 1/10 ほど
 */
int32_t physmem_map_big(HANDLE p, uint64_t va, uint64_t pa, uint64_t size, uint32_t prot)
{
	if ((va | pa | size) & (PG - 1) || (va & 0xffff) || !pa_range_ok(pa, size))
		return -1;
	uint64_t qoff = 0, qoff2 = 0;
	HANDLE qs = NULL, qs2 = NULL;
	if (pa_backing(pa, &qs, &qoff) != 1 || pa_backing(pa + size - PG, &qs2, &qoff2) != 1 || qs2 != qs ||
	    qoff2 != qoff + size - PG || !pa_commit_range(pa, size))
		return -2;
	uint8_t *a = (uint8_t *)(uintptr_t)va;
	MEMORY_BASIC_INFORMATION mbi;
	SIZE_T qr;
	{
		PF_T0();
		qr = VirtualQueryEx(p, a, &mbi, sizeof mbi);
		PF_ADD(pf_q_n, pf_q_t);
	}
	if (!qr)
		return -2;
	uint64_t rb = (uint64_t)(uintptr_t)mbi.BaseAddress, re = rb + mbi.RegionSize;
	if (mbi.State == MEM_FREE) {
		if (pVA2(p, a, size, MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS, NULL, 0) != a)
			return -2;
	} else if (mbi.State == MEM_RESERVE && mbi.Type == MEM_PRIVATE) {
		if ((uint8_t *)mbi.AllocationBase == a && mbi.RegionSize == size) {
			/* ちょうどの placeholder (前に外した大きいビュー) */
		} else if (mbi.RegionSize < size && (uint8_t *)mbi.AllocationBase == a) {
			/*
			 * 小さい placeholder の並び (前に外した 4KB や 64KB のビュー): まとめる。どれかが placeholder でないか、終わりが
			 * placeholder の途中なら断られる
			 */
			if (!VirtualFreeEx(p, a, size, MEM_RELEASE | MEM_COALESCE_PLACEHOLDERS))
				return -2;
		} else if (rb <= va && re >= va + size) {
			/* 大きい placeholder の一部: 切り出す (placeholder でない予約なら断られる) */
			if (!VirtualFreeEx(p, a, size, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER))
				return -2;
		} else {
			return -2;
		}
	} else {
		return -2;
	}
	PF_T0();
	void *v = pMV3(qs, p, a, qoff, size, MEM_REPLACE_PLACEHOLDER, win_prot(prot), NULL, 0);
	PF_ADD(pf_m_n, pf_m_t);
	return v == a ? 0 : -2;
}

/*
 * 環境変数 YDK_BIGPH=1 の形: [va, va + size) がちょうど size の placeholder だと見込める時 (uproc.c の帳簿で、前に外した
 * 大きいビューの跡)、問い合わせずに置く。違えば MapViewOfFile3 が断るだけで何も変わらないので -2 (呼ぶ側は
 * physmem_map_big でやり直す)。ubench の fault_anon で、64KB を置くたびの VirtualQueryEx が 1 回 2.35 µs だった
 */
int32_t physmem_map_big_ph(HANDLE p, uint64_t va, uint64_t pa, uint64_t size, uint32_t prot)
{
	if ((va | pa | size) & (PG - 1) || (va & 0xffff) || !pa_range_ok(pa, size))
		return -1;
	uint64_t qoff = 0, qoff2 = 0;
	HANDLE qs = NULL, qs2 = NULL;
	if (pa_backing(pa, &qs, &qoff) != 1 || pa_backing(pa + size - PG, &qs2, &qoff2) != 1 || qs2 != qs ||
	    qoff2 != qoff + size - PG || !pa_commit_range(pa, size))
		return -2;
	uint8_t *a = (uint8_t *)(uintptr_t)va;
	PF_T0();
	void *v = pMV3(qs, p, a, qoff, size, MEM_REPLACE_PLACEHOLDER, win_prot(prot), NULL, 0);
	PF_ADD(pf_m_n, pf_m_t);
	return v == a ? 0 : -2;
}

/*
 * YDK_VAD_TRACK=1: [va & ~0xffff, +64KB) が MEM_FREE と分かっている時に、VirtualQueryEx を省いて
 * 64KB placeholder 作成 → 4KB 切り出し → MapViewOfFile3 を直に行う。失敗したら -2 (physmem_map へ戻す)
 */
int32_t physmem_map_new_64k(HANDLE p, uint64_t va, uint64_t pa, uint32_t prot)
{
	if ((va | pa) & (PG - 1) || !pa_range_ok(pa, PG))
		return -1;
	uint64_t qoff = 0;
	HANDLE qs = NULL;
	if (pa_backing(pa, &qs, &qoff) != 1)
		return -2;
	uint8_t *a = (uint8_t *)(uintptr_t)va;
	uint8_t *base = (uint8_t *)((uintptr_t)va & ~(uintptr_t)0xffff);
	{
		PF_T0();
		void *r = pVA2(p, base, 0x10000, MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS, NULL, 0);
		PF_ADD(pf_a_n, pf_a_t);
		if (r != base)
			return -2;
	}
	{
		PF_T0();
		BOOL ok = VirtualFreeEx(p, a, PG, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER);
		PF_ADD(pf_s_n, pf_s_t);
		split_note(va, 1);
		if (!ok)
			return -2;
	}
	PF_T0();
	void *v = pMV3(qs, p, a, qoff, PG, MEM_REPLACE_PLACEHOLDER, win_prot(prot), NULL, 0);
	PF_ADD(pf_m_n, pf_m_t);
	return v == a ? 0 : -2;
}

/* YDK_VAD_TRACK=1: [va, va + size) が MEM_FREE と分かっている時に VirtualQueryEx を省いて大きいビューを置く */
int32_t physmem_map_big_new(HANDLE p, uint64_t va, uint64_t pa, uint64_t size, uint32_t prot)
{
	if ((va | pa | size) & (PG - 1) || (va & 0xffff) || !pa_range_ok(pa, size))
		return -1;
	uint64_t qoff = 0, qoff2 = 0;
	HANDLE qs = NULL, qs2 = NULL;
	if (pa_backing(pa, &qs, &qoff) != 1 || pa_backing(pa + size - PG, &qs2, &qoff2) != 1 || qs2 != qs ||
	    qoff2 != qoff + size - PG || !pa_commit_range(pa, size))
		return -2;
	uint8_t *a = (uint8_t *)(uintptr_t)va;
	{
		PF_T0();
		void *r = pVA2(p, a, size, MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS, NULL, 0);
		PF_ADD(pf_a_n, pf_a_t);
		if (r != a)
			return -2;
	}
	PF_T0();
	void *v = pMV3(qs, p, a, qoff, size, MEM_REPLACE_PLACEHOLDER, win_prot(prot), NULL, 0);
	PF_ADD(pf_m_n, pf_m_t);
	return v == a ? 0 : -2;
}

/* YDK_BIGVIEW=1 の形: 外した大きいビューの跡 (ちょうど size の placeholder) を piece ごとの placeholder に割る */
int32_t physmem_split_ph_by(HANDLE p, uint64_t va, uint64_t size, uint64_t piece)
{
	for (uint64_t o = 0; o + piece < size; o += piece) {
		PF_T0();
		BOOL ok = VirtualFreeEx(p, (void *)(uintptr_t)(va + o), piece, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER);
		PF_ADD(pf_s_n, pf_s_t);
		split_note(va + o, 1);
		if (!ok)
			return -1;
	}
	return 0;
}

int32_t physmem_split_ph(HANDLE p, uint64_t va, uint64_t size)
{
	return physmem_split_ph_by(p, va, size, PG);
}

/*
 * 環境変数 YDK_UPROT=1 の形: 自分が置いた 4KB のビューの保護だけを変える (外して置き直さない)。置いた時より強い保護には
 * できない (exp/e11-bigview: 読むだけで置いたものを実行できるようにするのは err=87) ので、断られたら -2 (呼ぶ側は外して
 * 置き直す)
 */
int32_t physmem_protect_known(HANDLE p, uint64_t va, uint32_t prot)
{
	DWORD old;
	return VirtualProtectEx(p, (void *)(uintptr_t)va, PG, win_prot(prot), &old) ? 0 : -2;
}
int32_t physmem_protect_known_range(HANDLE p, uint64_t va, uint64_t size, uint32_t prot)
{
	DWORD old;
	return VirtualProtectEx(p, (void *)(uintptr_t)va, (SIZE_T)size, win_prot(prot), &old) ? 0 : -2;
}
int physmem_is_mapped(uint64_t va)
{
	return page_state(GetCurrentProcess(), (uint8_t *)(uintptr_t)(va & ~(PG - 1))) == 2;
}
int32_t physmem_map(HANDLE p, uint64_t va, uint64_t pa, uint64_t size, uint32_t prot)
{
	if ((va | pa | size) & (PG - 1) || !pa_range_ok(pa, size))
		return -1;
	for (uint64_t o = 0; o < size; o += PG) {
		uint8_t *a = (uint8_t *)(uintptr_t)(va + o);
		int ph = to_placeholder(p, a);
		PF_T0();
		uint64_t q = pa + o, qoff = 0;
		HANDLE qs = NULL;
		int kind = pa_backing_ex(q, &qs, &qoff, p != GetCurrentProcess());
		if (kind == 2) {
			/* mmio: カーネルの窓だけ。placeholder のまま残して覚える (触ると例外 → ydkd-xnu が真似る) */
			if (ph < 0 || p != GetCurrentProcess() || mmio_note(va + o, q) != 0)
				return -1;
			continue;
		}
		void *v = ph < 0 || kind != 1 ? NULL : pMV3(qs, p, a, qoff, PG, MEM_REPLACE_PLACEHOLDER, win_prot(prot), NULL, 0);
		if (ph >= 0)
			PF_ADD(pf_m_n, pf_m_t);
		if (v != a) {
			DWORD e = GetLastError();
			MEMORY_BASIC_INFORMATION mbi = {0};
			VirtualQueryEx(p, a, &mbi, sizeof mbi);
			eprintf("ydkd-xnu: %p に置けない (err=%lu): 今ある領域 %p〜+%#llx state %#lx type %#lx protect %#lx\n",
				(void *)a, e, mbi.BaseAddress, (unsigned long long)mbi.RegionSize, mbi.State, mbi.Type, mbi.Protect);
			/* 12-15 の調べ: その 64KB の塊の中の領域を全部出す (塊の一部だけが空き (MEM_FREE) だと、そこには placeholder を作れない) */
			for (uint8_t *q = (uint8_t *)((uintptr_t)a & ~(uintptr_t)0xffff), *qe = q + 0x10000; q < qe;) {
				MEMORY_BASIC_INFORMATION m2 = {0};
				if (VirtualQueryEx(p, q, &m2, sizeof m2) != sizeof m2 || !m2.RegionSize)
					break;
				eprintf("ydkd-xnu:   塊の中: %p〜+%#llx state %#lx type %#lx protect %#lx alloc %p allocprot %#lx\n", m2.BaseAddress,
					(unsigned long long)m2.RegionSize, m2.State, m2.Type, m2.Protect, m2.AllocationBase, m2.AllocationProtect);
				q = (uint8_t *)m2.BaseAddress + m2.RegionSize;
			}
			return -1;
		}
	}
	return 0;
}
/*
 * 1 ページを、今の状態が分かっている時に問い合わせずに置く (uproc.c が ydkproc ごとの帳簿で知っている時)。
 * state: 0 = ちょうど 4KB の placeholder (前に外した所)、2 = 自分が置いた 4KB のビュー (外してから置く)。
 * 思った状態でなかった (Windows が断った) 時は -2 を返し、呼ぶ側は physmem_map (問い合わせる形) でやり直す。
 * physmem_map は 1 ページにつき VirtualQueryEx を 2 回ほど呼んでいた (1 回 約 2 µs。MapViewOfFile3 は 1.7 µs)
 */
/* 調べるため (uproc.c の YDK_SLOWTRAP): このスレッドが MapViewOfFile3 / UnmapViewOfFile2 の中にいた時間の積み上げ (rdtsc) */
__thread uint64_t physmem_win_tsc;

int32_t physmem_map_known(HANDLE p, uint64_t va, uint64_t pa, uint32_t prot, int state)
{
	if ((va | pa) & (PG - 1) || !pa_range_ok(pa, PG))
		return -1;
	uint64_t qoff = 0;
	HANDLE qs = NULL;
	if (pa_backing_ex(pa, &qs, &qoff, p != GetCurrentProcess()) != 1)
		return -2;
	uint8_t *a = (uint8_t *)(uintptr_t)va;
	uint64_t w0 = __rdtsc();
	if (state == 2 && !pUV2(p, a, MEM_PRESERVE_PLACEHOLDER)) {
		physmem_win_tsc += __rdtsc() - w0;
		return -2;
	}
	PF_T0();
	void *v = pMV3(qs, p, a, qoff, PG, MEM_REPLACE_PLACEHOLDER, win_prot(prot), NULL, 0);
	PF_ADD(pf_m_n, pf_m_t);
	physmem_win_tsc += __rdtsc() - w0;
	return v == a ? 0 : -2;
}

/*
 * 自分が置いたと分かっている 4KB のビュー 1 枚を、問い合わせずに外す (uproc.c の帳簿で、物理番地と保護を確かめたページ
 * だけ。physmem_map_known と同じ考え)。外せなければ -2 (呼ぶ側は physmem_unmap でやり直す)。外した後はちょうど 4KB の
 * placeholder になる
 */
int32_t physmem_unmap_known(HANDLE p, uint64_t va)
{
	if (va & (PG - 1))
		return -1;
	uint64_t w0 = __rdtsc();
	BOOL ok = pUV2(p, (void *)(uintptr_t)va, MEM_PRESERVE_PLACEHOLDER);
	physmem_win_tsc += __rdtsc() - w0;
	return ok ? 0 : -2;
}

int32_t physmem_unmap(HANDLE p, uint64_t va, uint64_t size)
{
	if ((va | size) & (PG - 1))
		return -1;
	if (ndevs && p == GetCurrentProcess())
		mmio_forget(va, size);
	uint64_t end = va + size;
	/* Windows のプロセスに置けるのは [64KB, 上限) だけ (その外は VirtualQueryEx でも引けない。置いた物も無い) */
	static uint64_t cached_lo, cached_hi;
	if (!cached_hi) {
		SYSTEM_INFO si;
		GetSystemInfo(&si);
		cached_lo = (uint64_t)(uintptr_t)si.lpMinimumApplicationAddress;
		cached_hi = (uint64_t)(uintptr_t)si.lpMaximumApplicationAddress + 1;
	}
	uint64_t lo = cached_lo, hi = cached_hi;
	if (va < lo)
		va = lo;
	if (end > hi)
		end = hi;
	for (uint64_t a = va; a < end;) {
		MEMORY_BASIC_INFORMATION mbi;
		PF_T0();
		SIZE_T qr = VirtualQueryEx(p, (void *)(uintptr_t)a, &mbi, sizeof mbi);
		PF_ADD(pf_u_n, pf_u_t);
		if (!qr) {
			eprintf("ydkd-xnu: physmem_unmap: VirtualQueryEx %#llx に失敗 (err=%lu)\n", (unsigned long long)a,
				GetLastError());
			return -1;
		}
		/*
		 * 置いたビューは 4KB ちょうどの 1 つの割り当て。ほかのビュー (ydkproc の共有の枠、Windows が置く NLS の
		 * ファイルなど。どれも 4KB より大きい) には触らない
		 */
		if (mbi.Type == MEM_MAPPED && mbi.RegionSize == PG && mbi.AllocationBase == mbi.BaseAddress) {
			/*
			 * placeholder から作ったビューでなければ (Windows が置いた 4KB のもの) 外せない
			 * (ERROR_INVALID_ADDRESS)。それは置いた物ではないので飛ばす
			 */
			if (!pUV2(p, (void *)(uintptr_t)a, MEM_PRESERVE_PLACEHOLDER) && GetLastError() != ERROR_INVALID_ADDRESS) {
				eprintf("ydkd-xnu: physmem_unmap: UnmapViewOfFile2 %#llx に失敗 (err=%lu)\n",
					(unsigned long long)a, GetLastError());
				return -1;
			}
			a += PG;
			continue;
		}
		/* ビューでない所 (placeholder など) は、その領域の終わりまでまとめて飛ばす */
		uint64_t next = (uint64_t)(uintptr_t)mbi.BaseAddress + mbi.RegionSize;
		a = next > a ? next : a + PG;
	}
	return 0;
}
int32_t physmem_protect(HANDLE p, uint64_t va, uint64_t size, uint32_t prot)
{
	if ((va | size) & (PG - 1))
		return -1;
	for (uint64_t o = 0; o < size; o += PG) {
		DWORD old;
		uint8_t *a = (uint8_t *)(uintptr_t)(va + o);
		uint64_t mpa;
		if (ndevs && p == GetCurrentProcess() && physmem_mmio_lookup(va + o, &mpa))
			continue; /* mmio は写していない (保護は無い) */
		if (page_state(p, a) != 2 || !VirtualProtectEx(p, a, PG, win_prot(prot), &old))
			return -1;
	}
	return 0;
}
/*
 * カーネルの窓に置いたものの控え (pageset.h)。arch 層の kernel_pmap の同期 (pmap_sync.c) は範囲の PTE のあるページを
 * 全部置き直すので、変わっていないページを外して置き直していた (posix_spawn 1 回あたり kmap 約 445 回、1 回 8 µs)。
 * 同じ物理ページを同じ保護で置いてあれば何もしない。環境変数 YDK_KMAP_SAME=0 で前の形
 */
static struct pageset kps, kph, kph64;
static SRWLOCK kps_lock = SRWLOCK_INIT;
static int kps_on = -1;
static volatile LONG64 kps_same;
#define KPH64_KNOWN 0x10000ull

static int kps_lookup_pa(uint64_t va, uint64_t *pa_out)
{
	if (kps_on <= 0)
		return 0;
	int hit = 0;
	AcquireSRWLockShared(&kps_lock);
	size_t ki = ps_find(&kps, va);
	if (ki != SIZE_MAX && kps.val[ki]) {
		*pa_out = kps.val[ki] & ~(PG - 1);
		hit = 1;
	}
	ReleaseSRWLockShared(&kps_lock);
	return hit;
}

int32_t physmem_kmap(uint64_t va, uint64_t pa, uint64_t size, uint32_t prot)
{
	if (kps_on < 0) {
		const char *e = getenv("YDK_KMAP_SAME");
		kps_on = !(e && *e == '0');
	}
	if (!kps_on)
		return physmem_map(GetCurrentProcess(), va, pa, size, prot);
	HANDLE self = GetCurrentProcess();
	int trust = physmem_ph_known_on();
	int32_t ret = 0;
	for (uint64_t o = 0; o < size; o += PG) {
		uint64_t v = va + o, p = pa + o, base = v & ~0xffffull;
		uint64_t want = PS_VAL(p, prot);
		unsigned k = (unsigned)((v >> 12) & 15);
		int st = -1;
		uint64_t cur = 0, mask = 0;
		int has_ph64 = 0;
		AcquireSRWLockShared(&kps_lock);
		size_t ki = ps_find(&kps, v);
		if (ki != SIZE_MAX) {
			cur = kps.val[ki];
			st = 2;
		} else if (ps_has(&kph, v)) {
			st = 0;
		} else if (trust) {
			size_t p6 = ps_find(&kph64, base);
			if (p6 != SIZE_MAX) {
				has_ph64 = 1;
				mask = kph64.val[p6];
			}
		}
		ReleaseSRWLockShared(&kps_lock);
		if (st == 2 && cur == want) {
			InterlockedIncrement64(&kps_same);
			continue;
		}
		int32_t rr = -2;
		if (st == 2 && (cur & ~0xfffull) == p)
			rr = physmem_protect_known(self, v, prot);
		if (rr == -2 && st >= 0)
			rr = physmem_map_known(self, v, p, prot, st);
		if (rr == -2 && st < 0 && has_ph64) {
			int exact = (mask & KPH64_KNOWN) &&
				    ((k == 0 || ((mask >> (k - 1)) & 1)) && (k == 15 || ((mask >> (k + 1)) & 1)));
			rr = exact ? physmem_map_known(self, v, p, prot, 0) : physmem_map_in_ph(self, v, p, prot);
		}
		int new64 = 0;
		if (rr == -2) {
			rr = physmem_map(self, v, p, PG, prot);
			if (rr == 0 && trust && !has_ph64)
				new64 = 1;
		}
		AcquireSRWLockExclusive(&kps_lock);
		ps_del(&kph, v);
		(void)ps_set(&kps, v, rr == 0 ? want : 0);
		if (rr == 0 && trust) {
			size_t p6 = ps_find(&kph64, base);
			if (p6 != SIZE_MAX) {
				if (kph64.val[p6] & KPH64_KNOWN)
					kph64.val[p6] |= (1ull << k);
			} else if (new64) {
				/* physmem_map で新しく 64KB placeholder を作ったか既存だったか不確かなので 0 (安全側) */
				(void)ps_set(&kph64, base, 0);
			}
		}
		ReleaseSRWLockExclusive(&kps_lock);
		if (rr != 0)
			ret = rr;
	}
	return ret;
}
int32_t physmem_kunmap(uint64_t va, uint64_t size)
{
	if ((va | size) & (PG - 1))
		return -1;
	HANDLE self = GetCurrentProcess();
	if (ndevs)
		mmio_forget(va, size);
	if (kps_on <= 0)
		return physmem_unmap(self, va, size);
	int32_t ret = 0;
	for (uint64_t o = 0; o < size; o += PG) {
		uint64_t v = va + o;
		int known = 0;
		AcquireSRWLockExclusive(&kps_lock);
		size_t ki = ps_find(&kps, v);
		if (ki != SIZE_MAX) {
			known = kps.val[ki] != 0;
			ps_del(&kps, v);
		}
		ReleaseSRWLockExclusive(&kps_lock);
		if (known && physmem_unmap_known(self, v) == 0) {
			AcquireSRWLockExclusive(&kps_lock);
			(void)ps_add(&kph, v);
			ReleaseSRWLockExclusive(&kps_lock);
		} else if (physmem_unmap(self, v, PG) != 0) {
			ret = -1;
		}
	}
	return ret;
}
int32_t physmem_kprotect(uint64_t va, uint64_t size, uint32_t prot)
{
	if (kps_on > 0) {
		AcquireSRWLockExclusive(&kps_lock);
		ps_forget_vals(&kps, va, va + size);
		ReleaseSRWLockExclusive(&kps_lock);
	}
	return physmem_protect(GetCurrentProcess(), va, size, prot);
}
long long physmem_kmap_same(void)
{
	return (long long)kps_same;
}
