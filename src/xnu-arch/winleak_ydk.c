/*
 * SPDX-License-Identifier: MIT
 *
 * yadokari-xnu の arch 層: 案 A のパス (tools/wsl/winpass) の見張り (-mllvm -ydkwin-check) が呼ぶ口。
 *
 * パスはキャストの所で、形の合わない値を見つけるとここを呼ぶ:
 *   kind 1: 本物の形のポインタ (整数の番地が、キャストを通らずにポインタになった。pun など)
 *   kind 2: 窓の形の整数 (ポインタが、キャストを通らずに整数になった。アセンブリやホストが作った値も)
 * 値はそのまま変換して続ける (kind 2 は窓の形のまま使えるので動きは変わらない)。場所ごとに 1 回だけ出す。
 * internal/design/x1-plan.md の「案 A」。
 */
#include <stdint.h>

extern void kprintf(const char *fmt, ...) __printflike(1, 2);

#define YDK_WIN_SITES 1024
static const char *ydk_win_seen[YDK_WIN_SITES];
static const char *ydk_win_fast[YDK_WIN_SITES]; /* ロック無しの直引きキャッシュ (a64k のホットパスで spinlock + 線形走査を省く) */
static unsigned ydk_win_nseen;
static volatile int ydk_win_busy;
unsigned ydk_win_leaks; /* 見張りが見つけた場所の数 (重複を除く) */

void ydk_win_leak(uint64_t v, uint32_t kind, const char *site);
void
ydk_win_leak(uint64_t v, uint32_t kind, const char *site)
{
	uint32_t fh = (uint32_t)(((uintptr_t)site * 0x9e3779b97f4a7c15ull) >> 54) & (YDK_WIN_SITES - 1);
	if (__atomic_load_n(&ydk_win_fast[fh], __ATOMIC_RELAXED) == site) {
		return;
	}
	if (__atomic_exchange_n(&ydk_win_busy, 1, __ATOMIC_ACQUIRE)) {
		return; /* kprintf の中のキャストから戻ってきた (か、ほかの CPU が書いている。そのときは出さない) */
	}
	for (unsigned i = 0; i < ydk_win_nseen; i++) {
		if (ydk_win_seen[i] == site) {
			__atomic_store_n(&ydk_win_fast[fh], site, __ATOMIC_RELAXED);
			__atomic_store_n(&ydk_win_busy, 0, __ATOMIC_RELEASE);
			return;
		}
	}
	if (ydk_win_nseen < YDK_WIN_SITES) {
		ydk_win_seen[ydk_win_nseen++] = site;
	}
	__atomic_store_n(&ydk_win_fast[fh], site, __ATOMIC_RELAXED);
	ydk_win_leaks++;
	static const char *const what[] = {"?", "real-form pointer", "window-form integer", "pun fixed (pointer slot)",
					   "pun fixed (integer slot)"};
	kprintf("ydkwin: %s %#llx at %s\n", what[kind < 5 ? kind : 0], (unsigned long long)v, site);
	__atomic_store_n(&ydk_win_busy, 0, __ATOMIC_RELEASE);
}
