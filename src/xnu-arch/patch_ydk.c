/*
 * SPDX-License-Identifier: MIT
 *
 * yadokari-xnu の arch 層: コードのページの書き換え (パッチ 0009 の口)。
 *
 * ユーザーのプロセスは Windows の上で動くので、syscall の命令と %gs の読み書きを書き換えて動かす。ディスクの
 * イメージ (--disk) の上のファイルは、ホストを通らずにカーネル (HFS+ など) が読むので、署名されたコードのページが
 * ユーザーの番地に初めて置かれる時に、XNU (vm_page_validate_cs_mapped_slow) がここを呼ぶ。ホストは前もって
 * イメージの中の Mach-O と共有キャッシュを調べ、元の中身のハッシュから書き換えを引ける表を作っている
 * (host ops 版 16 の page_patch。ydkd-xnu の --patchdir)。ページは physmap (ホストの番地) のまま渡す
 *
 * 書き換えはページキャッシュの上でするので、ファイルを読むものと書き出すものには元の中身を見せる (host ops 版 44 の page_orig、
 * パッチ 0046、todo の codesign)。read / write とカーネルの vn_rdwr は uiomove64 の物理番地の道を通り、ディスクへの書き出しは
 * ydkdisk の kext の中継のバッファを通るので、その 2 か所で写しの上で元に戻す。実行中のプロセスが使うページはそのまま。mmap で読むものには今も
 * 書き換えた後の中身が見える
 */
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <mach/vm_param.h>
#include <kern/kalloc.h>
#include <vm/pmap.h>
#include <ydk_xnu/host.h>
#include <ydk_xnu/window.h>

extern const struct ydk_host_ops *ydk_host;

/* fileoff はページのファイルの中の位置、filesize はファイルの大きさ (同じ中身のページ、たとえばトランポリンを置く 0 の
 * 詰め物を見分ける) */
struct vnode;
extern int vn_getpath(struct vnode *vp, char *pathbuf, int *len);
extern int printf(const char *fmt, ...);

/*
 * 表に無いのに syscall の形があるページ (ホストが -2 を返す) は、ファイルの名前を出す (--patchdir の取り出しから
 * 漏れたファイル。書き換えずに走ると Windows の syscall になり、わけの分からない壊れ方をする)。同じものは一度だけ
 */
#define YDK_MISS_LOG 64
static uint64_t ydk_miss_seen[YDK_MISS_LOG];
static unsigned ydk_nmiss;

/* 書き換えた物理ページの印 (ホストが持つ)。パッチ 0046 がページの解放で下ろす */
volatile uint8_t *ydk_rw_map;

bool ydk_page_is_rewritten(uint64_t pa);
bool
ydk_page_is_rewritten(uint64_t pa)
{
	uint64_t pn = pa >> PAGE_SHIFT;
	return ydk_rw_map != NULL && pn < (ydk_host->phys_size >> PAGE_SHIFT) && ((ydk_rw_map[pn >> 3] >> (pn & 7)) & 1);
}

/* パッチ 0046 (uiomove64) から: 書き換えたページの [pa, pa + n) を読む側へ写す。n はページの中に収まる。元に戻した写しから写す */
struct uio;
extern int uiomove64(uint64_t cp, int n, struct uio *uio);
int ydk_uiomove_orig(uint64_t pa, int n, struct uio *uio);
int
ydk_uiomove_orig(uint64_t pa, int n, struct uio *uio)
{
	uint32_t lo = (uint32_t)(pa & PAGE_MASK);
	/* 2 ページ取って、ページの境にそろえた 1 ページを使う (物理番地で渡すので、ページをまたがないように) */
	uint8_t *mem = kalloc_data(2 * PAGE_SIZE, Z_WAITOK | Z_NOFAIL);
	uint8_t *pg = (uint8_t *)(((uintptr_t)mem + PAGE_MASK) & ~(uintptr_t)PAGE_MASK);
	(void)ydk_host->page_orig(pa & ~(uint64_t)PAGE_MASK, ydk_host_addr((unsigned long long)(uintptr_t)pg), lo, lo + (uint32_t)n);
	int r = uiomove64((uint64_t)kvtophys((vm_offset_t)pg) + lo, n, uio);
	kfree_data(mem, 2 * PAGE_SIZE);
	return r;
}

/* パッチ 0046 (uiomove64) から: 書き換えたページの [pa, pa + n) にこれから書く。掛かる書き換えをページの上で元に戻す */
void ydk_write_prepare(uint64_t pa, int n);
void
ydk_write_prepare(uint64_t pa, int n)
{
	uint32_t lo = (uint32_t)(pa & PAGE_MASK);
	(void)pmap_disconnect((ppnum_t)(pa >> PAGE_SHIFT)); /* 実行しているプロセスから外してから (次のフォルトで置き直す) */
	(void)ydk_host->page_orig(pa & ~(uint64_t)PAGE_MASK, 0, lo, lo + (uint32_t)n);
}

/*
 * ディスクの kext (src/kexts/ydkdisk) から: 書き出す中身 (物理番地 pa から n バイト) を中継のバッファ buf に写した後に呼ぶ。実行のために
 * 書き換えたページがあれば、その分を元の中身で写し直す。戻した所の数を返す
 */
int ydk_disk_orig(uint64_t pa, uint64_t n, void *buf);
int
ydk_disk_orig(uint64_t pa, uint64_t n, void *buf)
{
	int r = 0;
	for (uint64_t done = 0; done < n;) {
		uint32_t lo = (uint32_t)((pa + done) & PAGE_MASK);
		uint32_t k = (uint32_t)(n - done < PAGE_SIZE - lo ? n - done : PAGE_SIZE - lo);
		if (__improbable(ydk_page_is_rewritten(pa + done))) {
			/* page_orig は「ページの頭」の番地を取り、触るのは lo から先だけ */
			r += ydk_host->page_orig((pa + done) & ~(uint64_t)PAGE_MASK,
			    ydk_host_addr((unsigned long long)((uintptr_t)buf + done)) - lo, lo, lo + k);
		}
		done += k;
	}
	return r;
}
void ydk_code_page_patch(uint32_t pn, uint64_t fileoff, uint64_t filesize, struct vnode *vp);
void
ydk_code_page_patch(uint32_t pn, uint64_t fileoff, uint64_t filesize, struct vnode *vp)
{
	extern int ydk_hostfs_vnode(struct vnode *vp);
	if (ydk_host->page_patch == NULL) {
		return;
	}
	/*
	 * 今のプロセスが arm64 でも、x86_64 のコードのページは書き換える。arm64 の launchd が posix_spawn で起こす x86_64 の子の
	 * exec の中では、子の dyld のページが親 (arm64) の名で確かめられる。前はここで飛ばしていたので、そのページが書き換えの
	 * ないまま置かれ、子の syscall (dyld の pread) が Windows へ行った (2026-12-18、internal/design/arm64.md の launchd の段)。
	 * 書き換えの表はホストが x86_64 のコードを読んで作ったもので、中身 (ハッシュ) の合うページにしか当たらない。arm64 の
	 * コードのページ (fat の arm64 の部分を含む) は表に無いので、今までどおり書き換わらない (同じ 16 KB のほかのページの署名を
	 * 守る。パッチ 0049)。表に無い syscall の形の知らせは、arm64 のプロセスの時は出さない (arm64 の命令の並びに偶然ある)
	 */
	extern bool ydk_a64_self(void);
	bool a64 = ydk_a64_self();
	if (vp != NULL && ydk_hostfs_vnode(vp)) {
		return; /* hostFS のファイルは書き換えない (Windows のファイルに書き戻されうる。macf_ydk.c が実行の形の写しを断る) */
	}
	if (ydk_rw_map == NULL) {
		ydk_rw_map = ydk_host->rw_map; /* 印はこの下の page_patch の中でしか立たない */
	}
	int32_t r = ydk_host->page_patch(YDK_PHYSMAP_BASE + ((uint64_t)pn << 12), fileoff, filesize);
	if (r >= 0) {
		extern volatile int ydk_band_active;
		extern void ydk_band_rewritten(uint64_t pa);
		if (ydk_band_active != 0) {
			ydk_band_rewritten((uint64_t)pn << 12); /* band_ydk.c: このページは書き換え済み (実行してよい中身) */
		}
	}
	if (r == -2 && vp && !a64) {
		uint64_t key = filesize ^ (fileoff << 20);
		for (unsigned i = 0; i < ydk_nmiss && i < YDK_MISS_LOG; i++) {
			if (ydk_miss_seen[i] == key) {
				return;
			}
		}
		if (ydk_nmiss < YDK_MISS_LOG) {
			ydk_miss_seen[ydk_nmiss] = key;
		}
		ydk_nmiss++;
		char path[1024];
		int len = sizeof(path);
		if (vn_getpath(vp, path, &len) != 0) {
			path[0] = 0;
		}
		printf("ydk: 書き換えの表に無い syscall のページ: %s +%#llx (--patchdir の取り出しに入っていない?)\n", path,
		    (unsigned long long)fileoff);
	}
}
