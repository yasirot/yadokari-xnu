/*
 * SPDX-License-Identifier: MIT
 *
 * yadokari-xnu の arch 層: 共有キャッシュの中身をゲストに読ませる (code_ingest の段 DSC_*。host.h、
 * internal/todo/decisions-2026-12-04.md の「2」)。
 *
 * 共有キャッシュの影 (ホストの書き換え済みの写し) を、HDD の上の写しからではなくゲストの読みから作るための道。
 * - 署名の時 (ingest_ydk.c、BEGIN が 0 = 知っているファイル) に DSC_REF で問い、ホストが番号を返したファイルは vnode の
 *   参照 (usecount) を持っておく。共有キャッシュの組のファイルは共有領域が写していて、もともと参照がある
 * - ホストは読んでほしい範囲を溜めるたびに mailbox (DSC_BOX) を増やして CPU 0 を起こす。arch 層は割り込みを許すたびに
 *   (idle_ydk.c の ydk_timer_check) 数を見て、変わっていれば読むスレッドを起こす (net_ydk.c と同じ形)
 * - 読むスレッドは DSC_NEXT で頼みを受け取り、vn_rdwr で読んで (decmpfs の展開もここで XNU がする) DSC_DATA で渡す。
 *   ページキャッシュのページは、実行されたものだけパッチ 0009 で書き換え済み、ほかは元のまま (混ざる)。ホストは届いた
 *   ページを必ず page_patch に通す
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/vnode.h>
#include <sys/uio.h>
#include <sys/proc.h>
#include <sys/errno.h>
#include <kern/locks.h>
#include <kern/kalloc.h>
#include <kern/thread.h>
#include <kern/sched_prim.h>
#include <ydk_xnu/host.h>
#include <ydk_xnu/window.h>

extern const struct ydk_host_ops *ydk_host;
extern unsigned int vm_page_free_count;
extern unsigned int vm_page_pageable_external_count; /* ファイル裏の、捨てられるページ */
extern uint32_t c_segment_pages_compressed;           /* 圧縮して持っているページ */

#define DSC_MAXREF 64

static LCK_GRP_DECLARE(ydk_dsc_lck_grp, "ydk_dscfill");
static LCK_MTX_DECLARE(ydk_dsc_mtx, &ydk_dsc_lck_grp);
static struct {
	struct vnode *vp;
	uint32_t slot;
} refs[DSC_MAXREF];
static int nrefs;
static int thread_started;
static int disabled;                 /* ホストが段を知らない */
static volatile int32_t *box;        /* DSC_BOX */
static int ydk_dsc_event_chan;
static int32_t intr_seen;
static volatile int32_t consumer_seen;

void ydk_dscfill_ref(struct vnode *vp, const void *head, off_t size);
int ydk_dscfill_pending(void);
void ydk_dscfill_intr(void);

static struct vnode *
vp_of(uint32_t slot)
{
	struct vnode *vp = NULL;
	lck_mtx_lock(&ydk_dsc_mtx);
	for (int i = 0; i < nrefs; i++) {
		if (refs[i].slot == slot) {
			vp = refs[i].vp;
			break;
		}
	}
	lck_mtx_unlock(&ydk_dsc_mtx);
	return vp;
}

static int
dsc_read(struct vnode *vp, void *buf, int len, off_t off)
{
	int resid = 0;
	int e = vn_rdwr(UIO_READ, vp, (caddr_t)buf, len, off, UIO_SYSSPACE, 0, vfs_context_ucred(vfs_context_current()),
	    &resid, current_proc());
	if (e == 0 && resid != 0) {
		e = EIO;
	}
	return e;
}

static void
dsc_thread(void *arg, wait_result_t wr)
{
	(void)arg;
	(void)wr;
	uint8_t *buf = kalloc_data(YDK_DSCFILL_MAX, Z_WAITOK);
	struct ydk_dscfill_req *req = kalloc_data(sizeof(*req), Z_WAITOK | Z_ZERO);
	if (buf == NULL || req == NULL) {
		printf("ydk: dscfill: メモリが無い\n");
		return;
	}
	for (;;) {
		int32_t seq = *box;
		unsigned nread = 0, free0 = vm_page_free_count, ext0 = vm_page_pageable_external_count;
		uint32_t cmp0 = c_segment_pages_compressed;
		while (ydk_host->code_ingest(YDK_INGEST_DSC_NEXT, ydk_host_addr((unsigned long long)(uintptr_t)req), 0, 0, 0) == 1) {
			uint32_t len = req->len <= YDK_DSCFILL_MAX ? req->len : YDK_DSCFILL_MAX;
			struct vnode *vp = vp_of(req->slot);
			int e = vp == NULL ? ENOENT : vnode_getwithref(vp);
			if (e == 0) {
				e = dsc_read(vp, buf, (int)len, (off_t)req->off);
				vnode_put(vp);
			}
			if (e == 0) {
				extern void ydk_band_mark_file(uint32_t slot, uint64_t off, uint64_t len);
				ydk_band_mark_file(req->slot, req->off, len); /* band_ydk.c: 読み終えた band のページに揃った印 */
			}
			ydk_host->code_ingest(YDK_INGEST_DSC_DATA, req->slot, req->off, ydk_host_addr((unsigned long long)(uintptr_t)buf),
			    e == 0 ? len : 0);
			nread++;
		}
		if (nread) {
			printf("ydk: dscfill: %u 個読んだ。空きページ %u → %u、ファイル裏のページ %u → %u、圧縮したページ %u → %u\n", nread,
			    free0, vm_page_free_count, ext0, vm_page_pageable_external_count, cmp0, c_segment_pages_compressed);
		}
		consumer_seen = seq;
		assert_wait((event_t)&ydk_dsc_event_chan, THREAD_UNINT);
		if (*box != consumer_seen) {
			clear_wait(current_thread(), THREAD_AWAKENED);
			continue;
		}
		thread_block(THREAD_CONTINUE_NULL);
	}
}

/* ingest_ydk.c から: 知っているファイルの署名の時。vp は iocount を持っている */
void
ydk_dscfill_ref(struct vnode *vp, const void *head, off_t size)
{
	if (disabled || ydk_host->version < 20 || ydk_host->code_ingest == NULL || vp == NULL) {
		return;
	}
	/* 先に mailbox を聞く。0 (使わないホスト、古いホスト) なら以後は何も呼ばない */
	if (box == NULL) {
		int64_t b = ydk_host->code_ingest(YDK_INGEST_DSC_BOX, 0, 0, 0, 0);
		if (b <= 0) {
			disabled = 1;
			return;
		}
		box = (volatile int32_t *)(uintptr_t)b;
	}
	int64_t slot = ydk_host->code_ingest(YDK_INGEST_DSC_REF, ydk_host_addr((unsigned long long)(uintptr_t)head),
	    (uint64_t)size, 0, 0);
	if (slot < 0) {
		return;
	}
	int start = 0;
	lck_mtx_lock(&ydk_dsc_mtx);
	int have = 0;
	for (int i = 0; i < nrefs; i++) {
		have |= refs[i].slot == (uint32_t)slot;
	}
	if (!have && nrefs < DSC_MAXREF && vnode_ref(vp) == 0) {
		refs[nrefs].vp = vp;
		refs[nrefs].slot = (uint32_t)slot;
		nrefs++;
		extern void ydk_band_file(struct vnode *vp, uint32_t slot);
		ydk_band_file(vp, (uint32_t)slot); /* band_ydk.c (起動の引数 ydk_band=1): このファイルの page-in を band に */
	}
	if (!thread_started) {
		thread_started = 1;
		start = 1;
	}
	lck_mtx_unlock(&ydk_dsc_mtx);
	if (start) {
		/*
		 * band (起動の引数 ydk_band=1) では読むスレッドを 4 本にする (12-11: 1 本で 1 粒 0.55 ms、前の起動の 3 万粒に約 16 秒かかり、
		 * 起動の初めの fault に間に合わなかった)。ホストは頼みを同時に 8 つまで渡す (src/ydkd-xnu/dscfill.c の INFLIGHT)
		 */
		extern int ydk_band_enabled(void);
		int nth = ydk_band_enabled() ? 4 : 1;
		for (int i = 0; i < nth; i++) {
			thread_t th;
			if (kernel_thread_start(dsc_thread, NULL, &th) == KERN_SUCCESS) {
				thread_deallocate(th);
			} else {
				printf("ydk: dscfill: スレッドを作れない\n");
			}
		}
	}
}

/* idle_ydk.c から: ホストが頼みを溜めたか (割り込みとして配るか) */
int
ydk_dscfill_pending(void)
{
	return box != NULL && *box != intr_seen;
}

/* idle_ydk.c から (割り込みの文脈): 読むスレッドを起こす */
void
ydk_dscfill_intr(void)
{
	intr_seen = *box;
	thread_wakeup((event_t)&ydk_dsc_event_chan);
}
