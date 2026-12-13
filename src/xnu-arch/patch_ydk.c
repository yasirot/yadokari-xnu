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
 */
#include <stdint.h>
#include <stddef.h>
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

void ydk_code_page_patch(uint32_t pn, uint64_t fileoff, uint64_t filesize, struct vnode *vp);
void
ydk_code_page_patch(uint32_t pn, uint64_t fileoff, uint64_t filesize, struct vnode *vp)
{
	extern int ydk_hostfs_vnode(struct vnode *vp);
	if (ydk_host->page_patch == NULL) {
		return;
	}
	if (vp != NULL && ydk_hostfs_vnode(vp)) {
		return; /* hostFS のファイルは書き換えない (Windows のファイルに書き戻されうる。macf_ydk.c が実行の形の写しを断る) */
	}
	int32_t r = ydk_host->page_patch(YDK_PHYSMAP_BASE + ((uint64_t)pn << 12), fileoff, filesize);
	if (r >= 0) {
		extern volatile int ydk_band_active;
		extern void ydk_band_rewritten(uint64_t pa);
		if (ydk_band_active != 0) {
			ydk_band_rewritten((uint64_t)pn << 12); /* band_ydk.c: このページは書き換え済み (実行してよい中身) */
		}
	}
	if (r == -2 && vp) {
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
