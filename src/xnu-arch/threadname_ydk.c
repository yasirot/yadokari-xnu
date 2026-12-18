/*
 * SPDX-License-Identifier: MIT
 *
 * yadokari-xnu の arch 層: struct uthread (BSD の見出し) の中の位置を、osfmk の見出しでコンパイルするファイル
 * (threaddump.c) に教える。uthread は BSD_KERNEL_PRIVATE の中にしか無いので、このファイルは bsd のフラグで
 * コンパイルする (tools/wsl/xnu-arch-build.sh の FLAGS_FROM)
 */
#include <stddef.h>
#include <stdint.h>
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/kernel.h>
#include <sys/proc_internal.h>
#include <mach/machine.h>
#include <mach/mach_types.h>
#include <sys/user.h>
#include <sys/vnode.h>
#include <sys/uio.h>
#include <sys/kauth.h>

/*
 * exec したプロセスか (p_flag の P_EXEC。kern_exec.c が exec で立て、fork の子は受け継がない。kern_fork.c の forkproc)。
 * replay_ydk.c のファイルのページの先置きが、exec の後の初めての走りと fork の子を分けるため
 */
int ydk_proc_did_exec(void *p);
int
ydk_proc_did_exec(void *p)
{
	return p != NULL && (((struct proc *)p)->p_flag & P_EXEC) != 0;
}

/*
 * ファイルの頭 len バイト (user_ydk.c の ydk_a64_exec_ok が、arm64 だけの実行ファイルか見分けるため)。読めれば 0
 */
int ydk_vnode_read_head(void *vp, void *buf, int len);
int
ydk_vnode_read_head(void *vp, void *buf, int len)
{
	int resid = 0;
	int e = vn_rdwr(UIO_READ, (struct vnode *)vp, (caddr_t)buf, len, 0, UIO_SYSSPACE, 0, vfs_context_ucred(vfs_context_current()),
	    &resid, current_proc());
	return e == 0 && resid == 0 ? 0 : -1;
}
/* 親の pid (p_ppid。replay_ydk.c の fork の子の先置きの鍵) */
int ydk_proc_ppid(void *p);
int
ydk_proc_ppid(void *p)
{
	return p != NULL ? (int)((struct proc *)p)->p_ppid : -1;
}

/* スレッドの名前 (pthread_setname_np。bsd_getthreadname が読む) の欄の位置 */
uint64_t ydk_uthread_name_offset(void);
uint64_t
ydk_uthread_name_offset(void)
{
	return offsetof(struct uthread, pth_name);
}
