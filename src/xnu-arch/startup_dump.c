/*
 * SPDX-License-Identifier: MIT
 *
 * yadokari-xnu の arch 層: 起動の表 (STARTUP() の並び。osfmk/kern/startup.c) を、XNU が実行する順に書き出す。
 * ydkd-xnu --dump-startup で使う。表は実行も並べ替えもしない (写しを並べる)。
 *
 * 1 行に 1 つ: 「xnu: startup <subsystem> <rank> <関数> <引数>」。関数と引数は、dylib の中ならホストが記号にする。
 * どの段で x86 の機種依存のファイルの関数が走るかを、起動を始める前に見るためのもの (x1-plan.md の X1d の下準備)。
 */
#include <stdint.h>
#include <kern/startup.h>
#include <ydk_xnu/host.h>
#include <ydk_xnu/window.h>

extern const struct ydk_host_ops *ydk_host;
extern void kprintf(const char *fmt, ...) __printflike(1, 2);

extern struct startup_entry startup_entries[]
__SECTION_START_SYM(STARTUP_HOOK_SEGMENT, STARTUP_HOOK_SECTION);
extern struct startup_entry startup_entries_end[]
__SECTION_END_SYM(STARTUP_HOOK_SEGMENT, STARTUP_HOOK_SECTION);

#define YDK_MAX_STARTUP 8192
static struct startup_entry copy[YDK_MAX_STARTUP];

/* startup.c の startup_entry_cmp と同じ順 (subsystem、rank の昇順)。同じものの間の順は qsort と違いうる */
static int
before(const struct startup_entry *a, const struct startup_entry *b)
{
	if (a->subsystem != b->subsystem) {
		return a->subsystem < b->subsystem;
	}
	return a->rank < b->rank;
}

static const char *
sym(const void *p, char *buf, uint64_t len)
{
	if (p == NULL) {
		return "0";
	}
	if (!ydk_host->addr2sym(ydk_host_addr((uint64_t)(uintptr_t)p), buf, len)) {
		return "?";
	}
	return buf;
}

void ydk_startup_dump(void);
void
ydk_startup_dump(void)
{
	size_t n = (size_t)(startup_entries_end - startup_entries);
	static char fbuf[160], abuf[160];

	if (n > YDK_MAX_STARTUP) {
		kprintf("xnu: startup too many entries %lu\n", (unsigned long)n);
		n = YDK_MAX_STARTUP;
	}
	for (size_t i = 0; i < n; i++) {
		/* 挿入で並べる (要素が 5000 ほどなので、試験の時間に収まる) */
		struct startup_entry e = startup_entries[i];
		size_t j = i;
		while (j > 0 && before(&e, &copy[j - 1])) {
			copy[j] = copy[j - 1];
			j--;
		}
		copy[j] = e;
	}
	kprintf("xnu: startup entries %lu\n", (unsigned long)n);
	for (size_t i = 0; i < n; i++) {
		kprintf("xnu: startup %u %u %s %s\n", (unsigned)copy[i].subsystem, (unsigned)copy[i].rank,
		    sym((const void *)copy[i].func, fbuf, sizeof(fbuf)), sym(copy[i].arg, abuf, sizeof(abuf)));
	}
}
