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
