/*
 * SPDX-License-Identifier: MIT
 *
 * yadokari-xnu の arch 層: すべてのスレッドの状態を書き出す (調べるための道具)。
 *
 * CPU が時間切れなしで止まろうとしたとき (タイマーも無く、起こすものも無い) と、ホストの見張り (--watchdog) が
 * 鳴ったときに idle_ydk.c が呼ぶ。どのスレッドが何を待っているかを、待ちの印 (wait_event)、続き (continuation)、
 * 止まった所のスタックの鎖 (保存された rbp の鎖) を記号で出す。止まっている理由を名指しするため。
 *
 * ほかの CPU は走ったまま、錠も取らずに読む (アイドルのスレッドは眠れないので threads の錠を待てない)。その間に
 * スレッドが終わって片付けられたり、スタックが入れ替わったりする。このため、読む前に必ず番地を確かめる (カーネルの
 * 範囲にあり、ページの表で置かれているか。pmap_find_phys は kernel_pmap なら錠を取らない)。書き出しは調べるための
 * もので、どんな時もこれで止まってはいけない (以前、rbp の鎖が 0xffffffffffffffff を指した時に「fp + 16 <= hi」が
 * 桁あふれで通り、窓の外を読んで ydkd-xnu が終了コード 4 で終わった。2026-11-30)
 */
#include <stdbool.h>
#include <stdint.h>
#include <kern/processor.h>
#include <kern/queue.h>
#include <kern/thread.h>
#include <i386/thread.h>
#include <i386/pmap.h>
#include <i386/pmap_internal.h>
#include <ydk_xnu/host.h>
#include <ydk_xnu/window.h>

extern const struct ydk_host_ops *ydk_host;
extern void kprintf(const char *fmt, ...) __printflike(1, 2);
/* threadname_ydk.c (BSD の見出しで struct uthread を見る): uthread の中の pth_name の位置 */
extern uint64_t ydk_uthread_name_offset(void);

/* 一覧の長さの上限 (壊れた輪を回り続けない) */
#define YDK_DUMP_MAX_THREADS 8192

static const char *
sym(uint64_t a, char *buf, uint64_t len)
{
	if (a == 0) {
		return "0";
	}
	if (!ydk_host->addr2sym(ydk_host_addr(a), buf, len)) {
		return "?";
	}
	return buf;
}

/*
 * [va, va + len) を読んでよいか: カーネルの半分 (上位の 17 ビットが 1。本物の形の整数) にあり、桁あふれせず、
 * どのページもページの表で置かれている (image と physmap は pmap_find_pa が静的な対応で答える)。ホストのビューは
 * pmap_enter で写してある (pmap_sync.c) ので、置かれていれば読める
 */
static bool
kreadable(uint64_t va, uint64_t len)
{
	if (len == 0 || va + len < va || (va >> 47) != 0x1ffff) {
		return false;
	}
	uint64_t last = va + len - 1;
	for (uint64_t p = va & ~(uint64_t)PAGE_MASK;; p += PAGE_SIZE) {
		if (pmap_find_phys(kernel_pmap, (addr64_t)p) == 0) {
			return false;
		}
		if (p >= (last & ~(uint64_t)PAGE_MASK)) {
			break;
		}
	}
	return true;
}

/* ポインタ p の len バイトを読んでよいか (ポインタは窓の形。整数にすると本物の形) */
#define PREADABLE(p, len) kreadable((uint64_t)(uintptr_t)(p), (len))

/* スレッドの名前 (bsd_getthreadname と同じく uthread の pth_name から。名前の場所も確かめてから写す) */
static void
thread_name_safe(thread_t th, char *name)
{
	name[0] = 0;
	char *ut = (char *)get_bsdthread_info(th);
	char **pp = (char **)(void *)(ut + ydk_uthread_name_offset());
	if (!PREADABLE(pp, sizeof(*pp))) {
		return;
	}
	const char *src = *(char *const volatile *)pp;
	if (!src || !PREADABLE(src, MAXTHREADNAMESIZE)) {
		return;
	}
	int i;
	for (i = 0; i < MAXTHREADNAMESIZE - 1 && src[i]; i++) {
		name[i] = src[i];
	}
	name[i] = 0;
}

void ydk_dump_threads(const char *why);
void
ydk_dump_threads(const char *why)
{
	static char b1[160], b2[160];
	kprintf("xnu: threads (%s):\n", why);
	int count = 0;
	queue_entry_t e = queue_first(&threads);
	while (e != (queue_entry_t)&threads) {
		thread_t th = (thread_t)(void *)e;
		if (++count > YDK_DUMP_MAX_THREADS) {
			kprintf("xnu:   (%d 個を超えたので打ち切った)\n", YDK_DUMP_MAX_THREADS);
			break;
		}
		/* struct thread と、その直後の uthread の頭 (get_bsdthread_info) */
		if (!PREADABLE(th, sizeof(struct thread))) {
			kprintf("xnu:   (読めないスレッド %p。終わったスレッドを踏んだので打ち切った)\n", (void *)th);
			break;
		}
		/* 走っているスレッドの欄は変わるので、1 回ずつ読む */
		queue_entry_t next = *(queue_entry_t volatile *)&th->threads.next;
		uint32_t state = *(volatile uint32_t *)&th->state;
		uint64_t wait_event = (uint64_t)*(event64_t volatile *)&th->wait_event;
		uint64_t cont = (uint64_t)(uintptr_t)*(thread_continue_t volatile *)&th->continuation;
		vm_offset_t kstack = *(vm_offset_t volatile *)&th->kernel_stack;
		char name[MAXTHREADNAMESIZE];
		thread_name_safe(th, name);
		kprintf("xnu:   tid %llu %s state %#x wait_event %s continuation %s\n", (unsigned long long)thread_tid(th),
		    name[0] ? name : "-", state, sym(wait_event, b1, sizeof(b1)), sym(cont, b2, sizeof(b2)));
		e = next;
		if (kstack == 0 || th == current_thread()) {
			continue;
		}
		/* 止まった所: Switch_context が保存した rip と rbp。rbp の鎖をスタックの中だけたどる */
		struct x86_kernel_state *ks = STACK_IKS(kstack);
		if (!PREADABLE(ks, sizeof(*ks))) {
			continue;
		}
		uint64_t k_rip = *(volatile uint64_t *)&ks->k_rip;
		uint64_t k_rbp = *(volatile uint64_t *)&ks->k_rbp;
		kprintf("xnu:     at %s\n", sym(k_rip, b1, sizeof(b1)));
		uint64_t lo = kstack, hi = kstack + kernel_stack_size;
		/*
		 * rbp の鎖はアセンブリと CPU が積んだ値 (窓の形)。スタックの範囲 (C の整数) と比べるために変える。
		 * 範囲は「fp + 16 <= hi」ではなく「fp <= hi - 16」で比べる (fp が 0xffff… のとき桁あふれで通らないように)
		 */
		uint64_t fp = ydk_xnu_addr(k_rbp);
		for (int i = 0; i < 12; i++) {
			if (fp < lo || fp > hi - 16 || (fp & 7) || !kreadable(fp, 16)) {
				break;
			}
			volatile uint64_t *f = (volatile uint64_t *)(uintptr_t)fp;
			uint64_t ret = f[1], up = f[0];
			kprintf("xnu:     from %s\n", sym(ret, b1, sizeof(b1)));
			uint64_t nx = ydk_xnu_addr(up);
			if (nx <= fp) {
				break;
			}
			fp = nx;
		}
	}

	/*
	 * commpage のカーネル側のページが書き込み可か (タイマーの割り込みが書く。読み出しだけだと割り込みの中の
	 * ページフォルトで panic する。パッチ 0005 の commpage_allocate)
	 */
	extern char *commPagePtr32, *commPagePtr64;
	char *cps[2] = { commPagePtr32, commPagePtr64 };
	for (int i = 0; i < 2; i++) {
		if (!cps[i]) {
			continue;
		}
		pt_entry_t *pte = pmap_pte(kernel_pmap, (vm_map_offset_t)(uintptr_t)cps[i]);
		kprintf("xnu: commpage%d kernel pte %#llx %s\n", i ? 64 : 32, pte ? (unsigned long long)*pte : 0ULL,
		    (pte && (*pte & INTEL_PTE_VALID) && (*pte & INTEL_PTE_WRITE)) ? "writable" : "NOT writable");
	}
}
