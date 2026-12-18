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
#include <kern/startup.h>
#include <libkern/OSKextLibPrivate.h>

extern bool ydk_a64_on(void);
extern int ydk_a64k_tag(const char *name, uint32_t *tag);
/* OSKext::removeKextWithLoadTag(tag, terminateServicesAndRemovePersonalitiesFlag)。C の OSKextUnloadKextWithLoadTag は IOService を
 * 終わらせない (false) ので、C++ の方を true で呼ぶ (kextunload と同じく、その kext のサービスを終わらせてから外す) */
extern OSReturn ydk_oskext_remove_tag(uint32_t tag, bool terminate) __asm__("__ZN6OSKext21removeKextWithLoadTagEjb");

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

static void
ydk_a64k_sysctl_init(void)
{
	if (ydk_a64_on()) {
		sysctl_register_oid_early(&sysctl__kern_ydk_a64k_unload);
	}
}
/* NOAUTO の sysctl は SYSCTL の段の MIDDLE で登録する決まり (clip_ydk.c と同じ) */
STARTUP(SYSCTL, STARTUP_RANK_MIDDLE, ydk_a64k_sysctl_init);
