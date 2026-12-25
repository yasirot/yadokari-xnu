/*
 * SPDX-License-Identifier: MIT
 *
 * yadokari-xnu の arch 層: arm64 の kext を外す口 kern.ydk_a64k_unload (書くだけ、root だけ。値は bundle id)。
 * kext_request の Unload は kernelmanagerd が要る (パッチ 0018 で無い扱い) ので、yadokari-xnu の kextload -u がこちらを使う。
 * 外せるのは a64k_ydk.c が読み込んだ arm64 の kext (外枠に包んだもの) だけ。ydk_a64=1 の時だけ置く
 */
#include <sys/param.h>
#include <sys/types.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include <sys/sysctl.h>
#include <sys/proc_internal.h>
#include <kern/startup.h>
#include <libkern/OSKextLibPrivate.h>
#include <kern/kalloc.h>
#include <security/mac_policy.h>
#include <ydk_xnu/window.h>

extern bool ydk_a64_on(void);
extern int ydk_a64k_tag(const char *name, uint32_t *tag);
/* OSKext::removeKextWithLoadTag(tag, terminateServicesAndRemovePersonalitiesFlag)。C の OSKextUnloadKextWithLoadTag は IOService を
 * 終わらせない (false) ので、C++ の方を true で呼ぶ (kextunload と同じく、その kext のサービスを終わらせてから外す) */
extern OSReturn ydk_oskext_remove_tag(uint32_t tag, bool terminate) __asm__("__ZN6OSKext21removeKextWithLoadTagEjb");

/*
 * 今のプロセスが、この引数 (丸ごと同じ文字列) を付けて起こされたか。sep_ydk.cpp が使う (struct proc を見るので BSD 側のここに置く)。
 * 引数の文字列は、ユーザーのスタックの上の端の p_argslen バイトにある (sysctl の KERN_PROCARGS2 と同じ所)。頭の 1 KB だけを見る
 */
bool ydk_proc_has_arg(const char *arg);
bool
ydk_proc_has_arg(const char *arg)
{
	struct proc *p = current_proc();
	size_t len = p->p_argslen, want = strlen(arg) + 1;
	if (p->user_stack == 0 || len == 0 || len > p->user_stack) {
		return false;
	}
	user_addr_t from = p->user_stack - len;
	len = len < 1024 ? len : 1024;
	char *b = kalloc_data(len, Z_WAITOK);
	bool hit = false;
	if (b != NULL && copyin(from, b, len) == 0) {
		for (size_t i = 1; i + want <= len && !hit; i++) {
			hit = b[i - 1] == 0 && memcmp(b + i, arg, want) == 0;
		}
	}
	kfree_data(b, len);
	return hit;
}

static int
sysctl_ydk_a64k_unload SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	char id[128] = {0};
	if (req->newptr == USER_ADDR_NULL) {
		return EINVAL;
	}
	int error = sysctl_io_string(req, id, sizeof id, 0, NULL);
	if (error) {
		return error;
	}
	id[sizeof id - 1] = 0;
	uint32_t tag = 0;
	if (!ydk_a64k_tag(id, &tag)) {
		return ENOENT;
	}
	OSReturn r = ydk_oskext_remove_tag(tag, true);
	kprintf("ydk_a64k: %s (読み込みの番号 %u) を外す: %#x\n", id, tag, r);
	return r == 0 ? 0 : EBUSY;
}

SYSCTL_PROC(_kern, OID_AUTO, ydk_a64k_unload, CTLTYPE_STRING | CTLFLAG_WR | CTLFLAG_LOCKED | CTLFLAG_NOAUTO, 0, 0,
    sysctl_ydk_a64k_unload, "A", "yadokari-xnu: unload an arm64 kext");

/* 測りを出して 0 に戻す (ydk_a64k_stat=1 の時だけ。a64k_ydk.c) */
extern int ydk_a64k_stat_dump(void);
static int
sysctl_ydk_a64k_stat SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	int v = req->oldptr != USER_ADDR_NULL ? ydk_a64k_stat_dump() : 0;
	return SYSCTL_OUT(req, &v, sizeof v);
}
SYSCTL_PROC(_kern, OID_AUTO, ydk_a64k_stat, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_NOAUTO, 0, 0,
    sysctl_ydk_a64k_stat, "I", "yadokari-xnu: arm64 kext statistics");

/*
 * arm64 の kext の mac_policy_register (a64k_ydk.c の a64k_shims が結ぶ): フックの表を写し、arm64 の関数を直通の入口にしてから
 * 登録する (フックは何度も呼ばれるので、実行のフォルトで入ると高くつく)
 */
extern uint64_t ydk_a64k_thunk_for(uint64_t fn);
extern int ydk_a64k_mac_policy_register(struct mac_policy_conf *mpc, mac_policy_handle_t *handlep, void *xd);
int
ydk_a64k_mac_policy_register(struct mac_policy_conf *mpc, mac_policy_handle_t *handlep, void *xd)
{
	const uint64_t *o = (const uint64_t *)(uintptr_t)ydk_host_addr((uint64_t)(uintptr_t)mpc->mpc_ops);
	size_t n = sizeof(struct mac_policy_ops) / 8;
	uint64_t *s = kalloc_data(n * 8, Z_WAITOK);
	unsigned k = 0;
	if (s != NULL) {
		for (size_t i = 0; i < n; i++) {
			s[i] = ydk_a64k_thunk_for(o[i]);
			k += s[i] != o[i];
		}
		mpc->mpc_ops = (struct mac_policy_ops *)(void *)s;
		kprintf("ydk_a64k: MAC の方針 %s のフック %u 個に直通の入口を付けた\n", mpc->mpc_name, k);
	}
	return mac_policy_register(mpc, handlep, xd);
}

/* 調べるため: プログラムの CPU 時間の数え方 (user_ydk.c の ydk_utime) を、起こしたまま切り替える。起動の引数 ydk_utime_dev=1 の時だけ置く */
extern int ydk_utime_mode;
static int
sysctl_ydk_utime SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	return sysctl_handle_int(oidp, &ydk_utime_mode, 0, req);
}
SYSCTL_PROC(_kern, OID_AUTO, ydk_utime, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED | CTLFLAG_NOAUTO, 0, 0,
    sysctl_ydk_utime, "I", "yadokari-xnu: user time accounting mode");

static void
ydk_a64k_sysctl_init(void)
{
	int dev = 0;
	if (ydk_a64_on() && PE_parse_boot_argn("ydk_utime_dev", &dev, sizeof(dev)) && dev != 0) {
		sysctl_register_oid_early(&sysctl__kern_ydk_utime);
	}
	if (ydk_a64_on()) {
		sysctl_register_oid_early(&sysctl__kern_ydk_a64k_unload);
		sysctl_register_oid_early(&sysctl__kern_ydk_a64k_stat);
	}
}
/* NOAUTO の sysctl は SYSCTL の段の MIDDLE で登録する決まり (clip_ydk.c と同じ) */
STARTUP(SYSCTL, STARTUP_RANK_MIDDLE, ydk_a64k_sysctl_init);
