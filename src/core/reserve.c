/*
 * SPDX-License-Identifier: MIT
 *
 * ゲストの決まった番地の窓を、プロセスの早いうちに予約する (core.h)。
 *
 * 予約は MEM_RESERVE だけで、コミットはしない (アドレス空間を取るだけで、メモリは使わない)。窓の中を使うときは
 * VirtualAlloc の MEM_COMMIT でコミットする。窓を外したり分けたりする処理は、ydkproc が XNU の pmap から置かれる形
 * (設計書 4.2 の B) にするときに placeholder に替える。
 */
#include "core.h"

static u64 win_lo, win_hi;

int core_window_reserve(u64 lo, u64 size)
{
	void *p = VirtualAlloc((void *)lo, size, MEM_RESERVE, PAGE_NOACCESS);
	if (p != (void *)lo) {
		if (p)
			VirtualFree(p, 0, MEM_RELEASE);
		core_vlog(1, "窓 [%#llx, +%#llx) を予約できない (err=%lu)。読み込むときに予約し直す", (unsigned long long)lo,
			  (unsigned long long)size, GetLastError());
		return -1;
	}
	win_lo = lo;
	win_hi = lo + size;
	return 0;
}

int core_window_contains(u64 lo, u64 hi)
{
	return win_hi && lo >= win_lo && hi <= win_hi && lo < hi;
}
