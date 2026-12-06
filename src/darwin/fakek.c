/*
 * SPDX-License-Identifier: MIT
 *
 * 偽のカーネル (X0)。XNU の代わりに、ydkxrun の中で syscall を直接処理する。ローダー、書き換え、ABI だけを確かめる
 * ためのもので、X1 / X2 でユーザー空間の XNU (ydkd-xnu への往復路) に差し替える (--kernel=xnu)。
 *
 * 各クラスの扱いは XNU (xnu-12377.121.6) に合わせ、偽のカーネルに無いものだけが違う。
 * - BSD (クラス 2): exit (1) と write (4) だけを持つ。write は fd 1 と 2 だけ。ほかは ENOSYS。本物の XNU は表に
 *   無い番号に ENOSYS を返すうえに SIGSYS も送る (nosys。bsd/kern/subr_xxx.c:181。プロセスが SIGSYS を無視して
 *   いなければ死ぬ)。偽のカーネルは、表にあって作っていない番号と区別できないので ENOSYS だけを返す
 * - Mach (クラス 1): task_self_trap (28) だけを持ち、決まった名前を返す。表に無い番号と kern_invalid の番号は、
 *   本物と同じく EXC_SYSCALL の例外 (BSD の側で SIGSYS。osfmk/i386/bsd_i386.c:619-660、bsd/uxkern/ux_exception.c:75)。
 *   表にあって作っていない番号も、偽のカーネルでは同じ扱いにする
 * - 機種依存 (クラス 3): 表 (osfmk/i386/machdep_call.c の machdep_call_table64、7 個) の外と kern_invalid の番号は、
 *   本物と同じく rax = KERN_INVALID_ARGUMENT でフラグを変えない (bsd_i386.c:399)。thread_set_tsd_base (3) と
 *   i386_set_ldt64 / i386_get_ldt64 (5、6) は、偽のカーネルでは ENOSYS (CF を立てる。本物には無い返し方)。
 *   thread_set_tsd_base は %gs の書き換え (X3) と一緒に作る
 * - 診断 (クラス 4): 本物は診断の syscall が無効なら EXC_SYSCALL (osfmk/x86_64/idt64.s:1931-1939)。偽のカーネルも
 *   SIGSYS にする
 */
#include <stdio.h>
#include "darwin.h"

#define CHUNK (64u << 10)

static int fk_init(char *msg, size_t msglen)
{
	return 0;
}

static void fk_write(struct ydk_sysreq *r)
{
	int fd = (int)r->args[0];
	const u8 *buf = (const u8 *)r->args[1];
	u64 n = (u64)r->args[2];
	HANDLE h = fd == 1 ? GetStdHandle(STD_OUTPUT_HANDLE) : fd == 2 ? GetStdHandle(STD_ERROR_HANDLE) : NULL;
	static u8 tmp[CHUNK];
	u64 done = 0;

	r->flags = YDK_RET_RET2; /* write は ssize_t を返すので rdx は 0 (systemcalls.c の _SYSCALL_RET_SSIZE_T) */
	r->ret2 = 0;
	if (!h || h == INVALID_HANDLE_VALUE) {
		r->err = DARWIN_EBADF;
		return;
	}
	while (done < n) {
		u32 k = n - done > CHUNK ? CHUNK : (u32)(n - done);
		if (uc_copy(tmp, buf + done, k) < 0) {
			if (done == 0) {
				r->err = DARWIN_EFAULT;
				return;
			}
			break;
		}
		DWORD w;
		if (!WriteFile(h, tmp, k, &w, NULL)) {
			if (done == 0) {
				r->err = DARWIN_EIO;
				return;
			}
			break;
		}
		done += w;
		if (w < k)
			break;
	}
	r->ret = (i64)done;
}

/* 戻らずに SIGSYS (EXC_SYSCALL の行き先) */
static void fk_sigsys(struct ydk_sysreq *r, const char *why, u32 cls, u32 num)
{
	core_vlog(1, "偽のカーネル: %s (クラス %u の %u)。EXC_SYSCALL → SIGSYS", why, cls, num);
	r->flags = YDK_RET_SIGNAL;
	r->ret = DARWIN_SIGSYS;
}

#define FAKE_TASK_SELF_PORT 0x103 /* task_self_trap が返す名前 (偽) */

static void fk_syscall(struct ydk_sysreq *r)
{
	u32 cls = (u32)((u64)r->nr >> DARWIN_CLASS_SHIFT) & 0xff;
	u32 num = (u32)r->nr & 0xffffff;

	switch (cls) {
	case DARWIN_CLASS_MACH:
		if (num == 28) { /* task_self_trap */
			r->flags = YDK_RET_NOERR;
			r->ret = FAKE_TASK_SELF_PORT;
			return;
		}
		fk_sigsys(r, "Mach のトラップが無い", cls, num);
		return;
	case DARWIN_CLASS_UNIX:
		switch (num) {
		case 1: /* exit */
			core_vlog(1, "exit(%d)", (int)r->args[0]);
			ExitProcess((UINT)r->args[0] & 0xff);
		case 4: /* write */
			fk_write(r);
			return;
		}
		core_vlog(1, "偽のカーネル: BSD の syscall %u は無い (ENOSYS。本物の XNU は SIGSYS も送る)", num);
		r->err = DARWIN_ENOSYS;
		return;
	case DARWIN_CLASS_MDEP:
		if (num == 3 || num == 5 || num == 6) {
			core_vlog(1, "偽のカーネル: 機種依存の %u は作っていない (ENOSYS)", num);
			r->err = DARWIN_ENOSYS;
			return;
		}
		/* 表の外 (7 以上) と kern_invalid (0、1、2、4) */
		r->flags = YDK_RET_NOERR;
		r->ret = DARWIN_KERN_INVALID_ARGUMENT;
		return;
	default:
		fk_sigsys(r, "診断の syscall は無効", cls, num);
		return;
	}
}

const struct ydk_kernel darwin_fake_kernel = {
	.name = "fake",
	.init = fk_init,
	.syscall = fk_syscall,
};

/* ユーザー空間の XNU (ydkd-xnu への往復路)。X1 から */
static int xnu_init(char *msg, size_t msglen)
{
	snprintf(msg, msglen, "ユーザー空間の XNU はまだ無い (X1 から)。--kernel=fake を使う");
	return -1;
}

static void xnu_syscall(struct ydk_sysreq *r)
{
	r->err = DARWIN_ENOSYS;
}

const struct ydk_kernel darwin_xnu_kernel = {
	.name = "xnu",
	.init = xnu_init,
	.syscall = xnu_syscall,
};
