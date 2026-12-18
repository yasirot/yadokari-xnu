/*
 * SPDX-License-Identifier: MIT
 *
 * arm64e の kext の試験 K2: sysctl (kern.ydk_a64k_k2、整数) を登録する。読み書きのたびにカーネル (x86_64) が arm64 の
 * ハンドラを呼ぶ (実行のフォルトから変換器の入口へ。src/xnu-arch/a64k_ydk.c)。ハンドラはカーネルの sysctl_handle_int を呼ぶ
 * (x86_64 → arm64 → x86_64)。読むと 値 * 6、書くと値を覚える。stop で外す
 */
typedef unsigned long size_t;
extern void IOLog(const char *fmt, ...);

struct sysctl_oid {
	void *oid_parent;
	void *oid_link;
	int oid_number;
	int oid_kind;
	void *oid_arg1;
	int oid_arg2;
	const char *oid_name;
	int (*oid_handler)(struct sysctl_oid *oidp, void *arg1, int arg2, void *req);
	const char *oid_fmt;
	const char *oid_descr;
	int oid_version;
	int oid_refcnt;
};
extern char sysctl__kern_children[]; /* struct sysctl_oid_list (中は見ない) */
extern void sysctl_register_oid(struct sysctl_oid *oidp);
extern void sysctl_unregister_oid(struct sysctl_oid *oidp);
extern int sysctl_handle_int(struct sysctl_oid *oidp, void *arg1, int arg2, void *req);

static int k2_val = 7;
static int k2_calls;

static int k2_handler(struct sysctl_oid *oidp, void *arg1, int arg2, void *req)
{
	int v = k2_val * 6;
	int before = v;
	int e = sysctl_handle_int(oidp, &v, 0, req);
	k2_calls++;
	if (e == 0 && v != before)
		k2_val = v;
	IOLog("ydk_a64k_test: k2 handler calls=%d arg2=%d e=%d val=%d\n", k2_calls, arg2, e, k2_val);
	return e;
}

static struct sysctl_oid k2_oid = {
	sysctl__kern_children, 0, -1 /* OID_AUTO */,
	2 /* CTLTYPE_INT */ | 0x80000000 /* RD */ | 0x40000000 /* WR */ | 0x00800000 /* LOCKED */ | 0x00400000 /* OID2 */,
	0, 3, "ydk_a64k_k2", k2_handler, "I", "yadokari-xnu: arm64 kext test K2", 1 /* SYSCTL_OID_VERSION */, 0,
};

int k2_start(void *ki, void *data)
{
	sysctl_register_oid(&k2_oid);
	IOLog("ydk_a64k_test: k2 start (kern.ydk_a64k_k2 を置いた)\n");
	return 0;
}

int k2_stop(void *ki, void *data)
{
	sysctl_unregister_oid(&k2_oid);
	IOLog("ydk_a64k_test: k2 stop calls=%d\n", k2_calls);
	return 0;
}
