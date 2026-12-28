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
#include <sys/vnode_internal.h>
#include <sys/mount_internal.h>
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

/*
 * 今のプロセスが起こされた時の環境変数 NAME の値を out に写す (macf_ydk.c が iOS のコンテナのパスを知るのに使う)。上と同じ所を、
 * 64 KB まで見る。無ければ false
 */
bool ydk_self_env(const char *name, char *out, size_t cap);
bool
ydk_self_env(const char *name, char *out, size_t cap)
{
	struct proc *p = current_proc();
	size_t len = p->p_argslen, nl = strlen(name);
	if (p->user_stack == 0 || len == 0 || len > p->user_stack || len > 65536 || cap == 0) {
		return false;
	}
	char *b = kalloc_data(len, Z_WAITOK);
	if (b == NULL) {
		return false;
	}
	bool hit = false;
	if (copyin(p->user_stack - len, b, len) == 0) {
		b[len - 1] = 0;
		for (size_t i = 1; i + nl + 1 < len && !hit; i++) {
			if (b[i - 1] == 0 && b[i + nl] == '=' && memcmp(b + i, name, nl) == 0) {
				hit = strlcpy(out, b + i + nl + 1, cap) < cap;
				break;
			}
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

/*
 * iOS (ydk_ios=1): macOS 26 の apfs.kext は vfs.generic.apfs.edt_fstab を出さないため、
 * iOS の libignition (dyld) と /sbin/mount -P 1 / -P 2 (libsystem_info の getfsent) が
 * Preboot / xART / Data (/private/var) 等のマウント先を引けず ENOENT になる。
 * DeviceTree.d93ap.im4p の /filesystems/fstab と同じ 7 ボリューム (236 バイト/件) を返す
 * sysctl を、apfs.kext が vfs.generic.apfs を登録した後に動的にぶら下げる。
 */
extern bool ydk_ios_on(void);
extern struct sysctl_oid_list sysctl__vfs_generic_children;

struct ydk_apfs_edt_fstab_entry {
	char     fs_spec[32];
	char     fs_file[64];
	char     fs_vfstype[32];
	char     fs_mntops[64];
	char     fs_type[32];
	uint32_t fs_freq;
	uint32_t fs_passno;
	uint32_t vol_role;
};
_Static_assert(sizeof(struct ydk_apfs_edt_fstab_entry) == 236, "edt_fstab entry must be 236 bytes");

static int
sysctl_ydk_ios_edt_fstab SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	static const struct {
		uint32_t    slice;
		const char *file;
		const char *mntops;
		const char *type;
		uint32_t    passno;
		uint32_t    role;
	} defs[7] = {
		{ 1, "/",                                   "ro",                        "ro", 1, 0x0001 },
		{ 2, "/private/preboot",                    "ro,nosuid,nodev,nobrowse",  "ro", 1, 0x0010 },
		{ 5, "/private/xarts",                      "rw,nosuid,nodev,nobrowse",  "rw", 1, 0x0100 },
		{ 3, "/private/var",                        "rw,nosuid,nodev",           "rw", 2, 0x0040 },
		{ 6, "/private/var/wireless/baseband_data", "rw,nosuid,nodev,nobrowse",  "rw", 2, 0x0080 },
		{ 7, "/private/var/MobileSoftwareUpdate",   "rw,nosuid,nodev,nobrowse",  "rw", 2, 0x00c0 },
		{ 8, "/private/var/hardware",               "rw,nosuid,nodev,nobrowse",  "rw", 2, 0x0140 },
	};
	char pfx[24] = "/dev/disk1s";
	if (rootvnode != NULL && rootvnode->v_mount != NULL) {
		const char *from = rootvnode->v_mount->mnt_vfsstat.f_mntfromname;
		if (strncmp(from, "/dev/disk", 9) == 0) {
			const char *s = NULL;
			for (const char *q = from + 9; *q != '\0'; q++) {
				if (*q == 's') {
					s = q;
				}
			}
			if (s != NULL && (size_t)(s - from + 1) < sizeof(pfx)) {
				size_t n = (size_t)(s - from + 1);
				memcpy(pfx, from, n);
				pfx[n] = '\0';
			}
		}
	}
	struct ydk_apfs_edt_fstab_entry entries[7];
	bzero(entries, sizeof(entries));
	for (int i = 0; i < 7; i++) {
		snprintf(entries[i].fs_spec, sizeof(entries[i].fs_spec), "%s%u", pfx, defs[i].slice);
		strlcpy(entries[i].fs_file, defs[i].file, sizeof(entries[i].fs_file));
		strlcpy(entries[i].fs_vfstype, "apfs", sizeof(entries[i].fs_vfstype));
		strlcpy(entries[i].fs_mntops, defs[i].mntops, sizeof(entries[i].fs_mntops));
		strlcpy(entries[i].fs_type, defs[i].type, sizeof(entries[i].fs_type));
		entries[i].fs_freq = 0;
		entries[i].fs_passno = defs[i].passno;
		entries[i].vol_role = defs[i].role;
	}
	return SYSCTL_OUT(req, entries, sizeof(entries));
}

static struct sysctl_oid ydk_ios_edt_fstab_oid = {
	.oid_parent  = NULL,
	.oid_number  = OID_AUTO,
	.oid_kind    = CTLTYPE_OPAQUE | CTLFLAG_RD | CTLFLAG_ANYBODY | CTLFLAG_LOCKED | CTLFLAG_OID2,
	.oid_arg1    = NULL,
	.oid_arg2    = 0,
	.oid_name    = "edt_fstab",
	.oid_handler = sysctl_ydk_ios_edt_fstab,
	.oid_fmt     = "S",
	.oid_descr   = "yadokari-xnu iOS EDT fstab",
	.oid_version = SYSCTL_OID_VERSION,
	.oid_refcnt  = 0,
};

static struct sysctl_oid *
ydk_find_oid_in_list(struct sysctl_oid_list *lst, const char *name)
{
	struct sysctl_oid *p;
	if (lst == NULL) {
		return NULL;
	}
	SLIST_FOREACH(p, lst, oid_link) {
		if (p->oid_number == OID_MUTABLE_ANCHOR && p->oid_arg1 != NULL) {
			struct sysctl_oid *q = ydk_find_oid_in_list((struct sysctl_oid_list *)p->oid_arg1, name);
			if (q != NULL) {
				return q;
			}
		} else if (p->oid_name != NULL && strcmp(p->oid_name, name) == 0) {
			return p;
		}
	}
	return NULL;
}

void ydk_ios_register_edt_fstab(void);
void
ydk_ios_register_edt_fstab(void)
{
	static volatile int done = 0;
	if (!ydk_ios_on() || __atomic_load_n(&done, __ATOMIC_ACQUIRE) != 0) {
		return;
	}
	struct sysctl_oid *apfs = ydk_find_oid_in_list(&sysctl__vfs_generic_children, "apfs");
	if (apfs == NULL || (apfs->oid_kind & CTLTYPE) != CTLTYPE_NODE || apfs->oid_arg1 == NULL) {
		return;
	}
	int expect = 0;
	if (!__atomic_compare_exchange_n(&done, &expect, 1, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
		return;
	}
	ydk_ios_edt_fstab_oid.oid_parent = (struct sysctl_oid_list *)apfs->oid_arg1;
	sysctl_register_oid(&ydk_ios_edt_fstab_oid);
	kprintf("ydk_ios: registered vfs.generic.apfs.edt_fstab (7 entries)\n");
}
