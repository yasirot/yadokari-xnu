/*
 * SPDX-License-Identifier: MIT
 *
 * yadokari-xnu の arch 層: pthread の kext の関数の表 (bsd/sys/pthread_shims.h の pthread_functions_s)。
 *
 * 本物の Mac では pthread.kext (libpthread の kern/) が pthread_kext_register で表を渡す。ここには kext が無いので、
 * 最小の表を arch 層が作って boot.c から登録する。XNU の中から必ず呼ばれる所 (pthread_init、プロセスごとの
 * psynch のハッシュの作成と削除) は何もしない。スレッドを作る syscall (bsdthread_*) と psynch の syscall は
 * ENOTSUP を返す (1 本のスレッドで動くプロセスは使わない)。本物の kext のソース (libpthread、APSL) を入れる
 * までの間に合わせ。
 */
/* 見出しの順は bsd/pthread/pthread_shims.c と同じ (sys/eventvar.h などが前の見出しの型を要る) */
#include <stdatomic.h>
#include <kern/debug.h>
#include <kern/mach_param.h>
#include <kern/sched_prim.h>
#include <kern/task.h>
#include <kern/thread.h>
#include <kern/affinity.h>
#include <kern/zalloc.h>
#include <kern/policy_internal.h>
#include <kern/sync_sema.h>
#include <kern/cpu_data.h>
#include <machine/machine_routines.h>
#include <mach/task.h>
#include <mach/thread_act.h>
#include <sys/param.h>
#include <sys/eventvar.h>
#include <sys/pthread_shims.h>
#include <pthread/workqueue_internal.h>
#include <sys/errno.h>

static void
ydk_pthread_init(void)
{
}

static void
ydk_pth_proc_hash(proc_t p)
{
	(void)p;
}

static int
ydk_bsdthread_create(struct proc *p, user_addr_t f, user_addr_t a, user_addr_t s, user_addr_t pt, uint32_t fl,
    user_addr_t *r)
{
	(void)p; (void)f; (void)a; (void)s; (void)pt; (void)fl; (void)r;
	return ENOTSUP;
}

static int
ydk_bsdthread_register(struct proc *p, user_addr_t ts, user_addr_t wq, int sz, user_addr_t d, user_addr_t tc,
    uint64_t dq, int32_t *r)
{
	(void)p; (void)ts; (void)wq; (void)sz; (void)d; (void)tc; (void)dq; (void)r;
	return ENOTSUP;
}

static int
ydk_bsdthread_register2(struct proc *p, user_addr_t ts, user_addr_t wq, uint32_t fl, user_addr_t sh, user_addr_t tc,
    uint32_t dq, uint32_t tsd, int32_t *r)
{
	(void)p; (void)ts; (void)wq; (void)fl; (void)sh; (void)tc; (void)dq; (void)tsd; (void)r;
	return ENOTSUP;
}

static int
ydk_bsdthread_terminate(struct proc *p, user_addr_t st, size_t sz, uint32_t kp, uint32_t sem, int32_t *r)
{
	(void)p; (void)st; (void)sz; (void)kp; (void)sem; (void)r;
	return ENOTSUP;
}

static int
ydk_thread_selfid(struct proc *p, uint64_t *retval)
{
	(void)p;
	*retval = thread_tid(current_thread());
	return 0;
}

static int
ydk_psynch_mutex(proc_t p, user_addr_t m, uint32_t mg, uint32_t ug, uint64_t tid, uint32_t fl, uint32_t *r)
{
	(void)p; (void)m; (void)mg; (void)ug; (void)tid; (void)fl; (void)r;
	return ENOTSUP;
}

static int
ydk_psynch_cvbroad(proc_t p, user_addr_t cv, uint64_t a, uint64_t b, uint32_t fl, user_addr_t m, uint64_t mg,
    uint64_t tid, uint32_t *r)
{
	(void)p; (void)cv; (void)a; (void)b; (void)fl; (void)m; (void)mg; (void)tid; (void)r;
	return ENOTSUP;
}

static int
ydk_psynch_cvsignal(proc_t p, user_addr_t cv, uint64_t a, uint32_t b, int tp, user_addr_t m, uint64_t mg, uint64_t tid,
    uint32_t fl, uint32_t *r)
{
	(void)p; (void)cv; (void)a; (void)b; (void)tp; (void)m; (void)mg; (void)tid; (void)fl; (void)r;
	return ENOTSUP;
}

static int
ydk_psynch_cvwait(proc_t p, user_addr_t cv, uint64_t a, uint32_t b, user_addr_t m, uint64_t mg, uint32_t fl,
    int64_t sec, uint32_t nsec, uint32_t *r)
{
	(void)p; (void)cv; (void)a; (void)b; (void)m; (void)mg; (void)fl; (void)sec; (void)nsec; (void)r;
	return ENOTSUP;
}

static int
ydk_psynch_cvclrprepost(proc_t p, user_addr_t cv, uint32_t a, uint32_t b, uint32_t c, uint32_t d, uint32_t e,
    uint32_t fl, int *r)
{
	(void)p; (void)cv; (void)a; (void)b; (void)c; (void)d; (void)e; (void)fl; (void)r;
	return ENOTSUP;
}

static int
ydk_psynch_rw(proc_t p, user_addr_t rw, uint32_t a, uint32_t b, uint32_t c, int fl, uint32_t *r)
{
	(void)p; (void)rw; (void)a; (void)b; (void)c; (void)fl; (void)r;
	return ENOTSUP;
}

static void
ydk_pthread_find_owner(thread_t thread, struct stackshot_thread_waitinfo *w)
{
	(void)thread;
	(void)w;
}

static void *
ydk_pthread_get_thread_kwq(thread_t thread)
{
	(void)thread;
	return NULL;
}

static const struct pthread_functions_s ydk_pthread_functions = {
	.version = PTHREAD_FUNCTIONS_TABLE_VERSION,
	.pthread_init = ydk_pthread_init,
	.pth_proc_hashinit = ydk_pth_proc_hash,
	.pth_proc_hashdelete = ydk_pth_proc_hash,
	.bsdthread_create = ydk_bsdthread_create,
	.bsdthread_register = ydk_bsdthread_register,
	.bsdthread_terminate = ydk_bsdthread_terminate,
	.thread_selfid = ydk_thread_selfid,
	.psynch_mutexwait = ydk_psynch_mutex,
	.psynch_mutexdrop = ydk_psynch_mutex,
	.psynch_cvbroad = ydk_psynch_cvbroad,
	.psynch_cvsignal = ydk_psynch_cvsignal,
	.psynch_cvwait = ydk_psynch_cvwait,
	.psynch_cvclrprepost = ydk_psynch_cvclrprepost,
	.psynch_rw_longrdlock = ydk_psynch_rw,
	.psynch_rw_rdlock = ydk_psynch_rw,
	.psynch_rw_unlock = ydk_psynch_rw,
	.psynch_rw_wrlock = ydk_psynch_rw,
	.psynch_rw_yieldwrlock = ydk_psynch_rw,
	.bsdthread_register2 = ydk_bsdthread_register2,
	.pthread_find_owner = ydk_pthread_find_owner,
	.pthread_get_thread_kwq = ydk_pthread_get_thread_kwq,
};

static pthread_callbacks_t ydk_pthread_callbacks;

/*
 * 本物の pthread の kext (libpthread の kern/。tools/wsl/libpthread/build.sh が WinPass 付きでコンパイルし、
 * xnu-arch-build.sh が静的にリンクする) の入口。kext の読み込みができるまでは、ここから kext の start を呼ぶ。
 * 上の間に合わせの表 (ydk_pthread_functions) は YDK_PTHREAD_STUB=1 のときだけ使う (libpthread を入れずに試す)
 */
#if defined(YDK_PTHREAD_STUB)
void ydk_pthread_register(void);
void
ydk_pthread_register(void)
{
	pthread_kext_register(&ydk_pthread_functions, &ydk_pthread_callbacks);
}
#elif defined(YDK_PTHREAD_STATIC)
/* libpthread の kern/ を dylib に静的にリンクしたとき (xnu-arch-build.sh の YDK_PTHREAD=static) */
extern kern_return_t pthread_start(void *ki, void *d);
void ydk_pthread_register(void);
void
ydk_pthread_register(void)
{
	(void)pthread_start(NULL, NULL);
}
#else
/*
 * 既定: pthread は本物の kext (com.apple.kec.pthread、起動時の kext)。カーネルが起動の早い所で
 * AppleKernelExternalComponent の kext を読み込み、その開始の関数 (pthread_start) が pthread_kext_register を呼ぶ
 */
void ydk_pthread_register(void);
void
ydk_pthread_register(void)
{
}
#endif
