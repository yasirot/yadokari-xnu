/*
 * SPDX-License-Identifier: MIT
 *
 * yadokari-xnu の arch 層: AMFI (AppleMobileFileIntegrity) の kext の関数の表 (libkern/libkern/amfi/amfi.h の amfi_t)。
 *
 * 本物の Mac では AMFI の kext が amfi_interface_register で表を渡す。XNU は権限 (entitlement) を調べるとき
 * (IOTaskHasEntitlement など) にこの表を呼ぶ。ここには kext が無いので、最小の表を arch 層が作って boot.c から
 * 登録する。権限はどれも「無い」と答え (KERN_DENIED)、コード署名の文脈の調整は何もしない。信頼のキャッシュの
 * 口 (TrustCache) は空のまま (パッチ 0005 が img4 の口の無いときは信頼のキャッシュを使わない)。意味の決めにくい
 * 口 (OSEntitlements_query、CoreEntitlements) も空にして、呼ばれたら名前で分かるようにする。
 */
#include <stdint.h>
#include <mach/kern_return.h>
#include <libkern/amfi/amfi.h>
#include <string.h>

static void
ydk_ent_invalidate(void *e)
{
	(void)e;
}

/*
 * 権限: macf_ydk.c が署名を受け付けるとき、署名の XML の権限から OSDictionary を作って cs_blob の csb_entitlements に
 * 置く (entitlements_ydk.cpp)。問い合わせはそれを引く。プロセスの権限は、プロセスの実行ファイルの cs_blob のもの
 */
extern void *ydk_ent_retain(void *ent);
extern int ydk_ent_bool(void *ent, const char *name);
extern int ydk_ent_str(void *ent, const char *name, const char *value);
extern void *ydk_ent_copy(void *ent, const char *name);
struct cs_blob;
extern struct cs_blob *csproc_get_blob(proc_t p);
extern void *csblob_os_entitlements_get(struct cs_blob *csblob);

static void *
proc_ent(const proc_t p)
{
	struct cs_blob *b = csproc_get_blob(p);
	return b ? csblob_os_entitlements_get(b) : NULL;
}

/*
 * 起動の引数 ydk_entlog=1: プロセスの権限の問い合わせ (*WithProc) を 1 行ずつ出す。ydk_entlog=2 は com.apple.hid. で
 * 始まる名前だけ (HID の user client が断られていないかを見る)
 */
extern int PE_parse_boot_argn(const char *arg_string, void *arg_ptr, int max_arg);
extern void kprintf(const char *fmt, ...) __printflike(1, 2);
extern int proc_pid(proc_t p);
extern void proc_name(int pid, char *buf, int size);
static int ydk_entlog = -1;

static void
ent_log(const proc_t p, const char *what, const char *name, kern_return_t r)
{
	if (ydk_entlog < 0) {
		int v = 0;
		ydk_entlog = PE_parse_boot_argn("ydk_entlog", &v, sizeof(v)) ? v : 0;
	}
	if (!ydk_entlog || name == NULL || (ydk_entlog == 2 && strncmp(name, "com.apple.hid.", 14) != 0)) {
		return;
	}
	char pname[32] = "";
	int pid = p ? proc_pid(p) : -1;
	if (p) {
		proc_name(pid, pname, sizeof(pname));
	}
	kprintf("ydk_ent: %d %s %s %s -> %s\n", pid, pname, what, name, r == KERN_SUCCESS ? "あり" : "なし");
}

static void *
ydk_ent_asdict(void *e)
{
	return ydk_ent_retain(e); /* 置いた物がそのまま OSDictionary (呼んだ側が release する) */
}

static bool
ydk_ent_get_transmuted(void *e, const CS_GenericBlob **blob)
{
	(void)e;
	*blob = NULL;
	return false;
}

static bool
ydk_ent_get_xml(void *e, CS_GenericBlob **blob)
{
	(void)e;
	*blob = NULL;
	return false;
}

static kern_return_t
ydk_adjust(void *e, struct cs_blob *b, const CEContext_t *c)
{
	(void)e; (void)b; (void)c;
	return KERN_SUCCESS;
}

static kern_return_t
ydk_adjust_monitor(void *e, const CEQueryContext_t c, const void *m, const char *id, const uint32_t fl)
{
	(void)e; (void)c; (void)m; (void)id; (void)fl;
	return KERN_SUCCESS;
}

static kern_return_t
ydk_adjust_nomonitor(void *e, struct cs_blob *b)
{
	(void)e; (void)b;
	return KERN_SUCCESS;
}

static kern_return_t
ydk_query_bool(const void *e, const char *name)
{
	return ydk_ent_bool((void *)(uintptr_t)e, name) ? KERN_SUCCESS : KERN_DENIED;
}

static kern_return_t
ydk_query_bool_proc(const proc_t p, const char *name)
{
	kern_return_t r = ydk_query_bool(proc_ent(p), name);
	ent_log(p, "bool", name, r);
	return r;
}

static kern_return_t
ydk_query_str(const void *e, const char *name, const char *value)
{
	return ydk_ent_str((void *)(uintptr_t)e, name, value) ? KERN_SUCCESS : KERN_DENIED;
}

static kern_return_t
ydk_query_str_proc(const proc_t p, const char *name, const char *value)
{
	kern_return_t r = ydk_query_str(proc_ent(p), name, value);
	ent_log(p, "str", name, r);
	return r;
}

static kern_return_t
ydk_copy_obj(const void *e, const char *name, void **obj)
{
	*obj = ydk_ent_copy((void *)(uintptr_t)e, name);
	return *obj ? KERN_SUCCESS : KERN_DENIED;
}

static kern_return_t
ydk_copy_obj_proc(const proc_t p, const char *name, void **obj)
{
	kern_return_t r = ydk_copy_obj(proc_ent(p), name, obj);
	ent_log(p, "copy", name, r);
	return r;
}

static const amfi_t ydk_amfi = {
	.OSEntitlements_invalidate = ydk_ent_invalidate,
	.OSEntitlements_asdict = ydk_ent_asdict,
	.OSEntitlements_get_transmuted = ydk_ent_get_transmuted,
	.OSEntitlements_get_xml = ydk_ent_get_xml,
	.OSEntitlements = {
		.version = OSENTITLEMENTS_INTERFACE_VERSION,
		.adjustContext = ydk_adjust,
		.adjustContextWithMonitor = ydk_adjust_monitor,
		.adjustContextWithoutMonitor = ydk_adjust_nomonitor,
		.queryEntitlementBoolean = ydk_query_bool,
		.queryEntitlementBooleanWithProc = ydk_query_bool_proc,
		.queryEntitlementString = ydk_query_str,
		.queryEntitlementStringWithProc = ydk_query_str_proc,
		.copyEntitlementAsOSObject = ydk_copy_obj,
		.copyEntitlementAsOSObjectWithProc = ydk_copy_obj_proc,
	},
};

void ydk_amfi_register(void);
void
ydk_amfi_register(void)
{
	amfi_interface_register(&ydk_amfi);
}

/*
 * macOS 27 の amfid と macOS 26 の AppleMobileFileIntegrity.kext の間の MIG 応答の差を吸収する。
 * verify_code_directory (req 0x3e8 -> rep 0x44c) の応答で、macOS 27 の amfid は cdhash 欄を
 * 20 バイトから 64+4 バイト (+0x30 = +48 バイト) に広げているため、AMFI 26 が msgh_size 不一致で
 * MIG_TYPE_ERROR (-300 = 0xfffffed4) を返し、App Store アプリ等の署名検証が全て落ちていた。
 * mkkexts.py の Unsupported.symbolset から kext の _mach_msg_rpc_from_kernel_proper をここへ繋ぐ。
 */
extern bool ydk_a64_on(void);
extern int mach_msg_rpc_from_kernel_proper(void *msg, uint32_t send_size, uint32_t rcv_size);

int ydk_mach_msg_rpc_from_kernel_proper(void *msg, uint32_t send_size, uint32_t rcv_size);
int
ydk_mach_msg_rpc_from_kernel_proper(void *msg, uint32_t send_size, uint32_t rcv_size)
{
	uint32_t orig_id = msg != NULL ? *(const uint32_t *)((const uint8_t *)msg + 0x1c) : 0;
	int r = mach_msg_rpc_from_kernel_proper(msg, send_size, rcv_size);
	if (r != 0 || msg == NULL || !ydk_a64_on() || orig_id != 0x3e8u || rcv_size != 0x10d0u) {
		return r;
	}
	uint8_t *p = (uint8_t *)msg;
	uint32_t bits = *(const uint32_t *)(p + 0x00);
	uint32_t sz = *(const uint32_t *)(p + 0x04);
	uint32_t id = *(const uint32_t *)(p + 0x1c);
	uint32_t ndesc = *(const uint32_t *)(p + 0x20);
	if (id != 0x44cu || (bits & 0x80000000u) == 0 || ndesc != 2u || p[0x2f] != 1u || p[0x3f] != 1u) {
		return r;
	}
	uint32_t scnt = *(const uint32_t *)(p + 0x6c);
	if (scnt > 0x1000u) {
		return r;
	}
	uint32_t aligned = (scnt + 3u) & ~3u;
	uint32_t expect27 = 0xbcu + aligned;
	if (sz != expect27 || expect27 > rcv_size) {
		return r;
	}
	uint32_t ool0_sz = *(const uint32_t *)(p + 0x30);
	uint32_t ool1_sz = *(const uint32_t *)(p + 0x40);
	uint32_t ool0_cnt = *(const uint32_t *)(p + 0xb4u + aligned);
	uint32_t ool1_cnt = *(const uint32_t *)(p + 0xb8u + aligned);
	if (ool0_sz != ool0_cnt || ool1_sz != ool1_cnt) {
		return r;
	}
	/* cdhash[0..19] は先頭 20 バイトをそのまま残し、ool0_cnt / ool1_cnt (8B) と audit trailer を 0x30 バイト前へ詰める */
	uint32_t trailer_sz = 0;
	if (expect27 + 8u <= rcv_size) {
		uint32_t tsz = *(const uint32_t *)(p + expect27 + 4u);
		if (tsz >= 8u && expect27 + tsz <= rcv_size) {
			trailer_sz = tsz;
		}
	}
	memmove(p + 0x84u + aligned, p + 0xb4u + aligned, 8u + trailer_sz);
	uint32_t new_sz = 0x8cu + aligned;
	*(uint32_t *)(p + 0x04) = new_sz;
	static uint32_t logged;
	if (logged++ < 8u) {
		kprintf("ydk_amfi: verify_code_directory 応答を 27->26 形式へ変換 (%u -> %u バイト)\n", expect27, new_sz);
	}
	return r;
}
