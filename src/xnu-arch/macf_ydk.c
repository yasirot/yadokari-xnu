/*
 * SPDX-License-Identifier: MIT
 *
 * yadokari-xnu の arch 層: コード署名の印を付ける MAC の方針 (AMFI の MAC の方針の代わり)。
 *
 * 本物の Mac では AMFI (AppleMobileFileIntegrity) の kext が MAC の方針として mpo_vnode_check_signature を持ち、
 * 形の正しい署名 (ubc_cs_blob_add が CS_VALID にしたもの) に CS_SIGNED を付け、プラットフォームのバイナリなら
 * CS_PLATFORM_BINARY も付ける。XNU 自身は CS_SIGNED を付けない。ここには AMFI が無いので、印が付かず、
 * 実行の時の process_signature が「外から付ける署名」の道 (taskgated に聞く) に入る。launchd が task access の
 * ポートを taskgated にした後 (Recovery の通常の起動) は、xpcproxy の posix_spawn が全部 taskgated の返事を待ち、
 * taskgated 自身の起動も同じ所で待って止まった。
 *
 * ここでは AMFI の印付けだけをまねる: CS_VALID の署名に CS_SIGNED を付け、CodeDirectory の platform の欄 (Apple が
 * プラットフォームのバイナリに入れる。0 でなければプラットフォーム) を見て CS_PLATFORM_BINARY を付ける。証明書の
 * 鎖と信頼のキャッシュは調べない (ここで動かすのは利用者の持つ Apple の正規のファイルで、コードのページは syscall の
 * 書き換えのため元と違う)。internal/design/x1-plan.md の Recovery の項。
 */
#include <sys/param.h>
#include <sys/types.h>
#include <sys/systm.h>
#include <kern/kalloc.h>
#include <sys/vnode.h>
#include <sys/stat.h>
#include <sys/codesign.h>
#include <sys/ubc_internal.h>
#include <sys/file_internal.h>
#include <sys/mman.h>
#include <kern/startup.h>
#include <kern/mach_filter.h>
#include <sys/sysctl.h>
#include <security/mac_policy.h>
#include <sys/proc_internal.h>
#include <sys/kauth.h>
#include <sys/priv.h>
#include <mach/task_info.h>
#include <libkern/crypto/sha2.h>

extern void kprintf(const char *fmt, ...) __printflike(1, 2);
extern void proc_selfname(char *buf, int size);
extern int proc_selfpid(void);
extern int proc_pid(struct proc *p);
extern uint64_t proc_uniqueid(struct proc *p);
extern struct proc *proc_find(int pid);
extern int proc_rele(struct proc *p);
extern int proc_issetugid(struct proc *p);
extern int proc_pidversion(struct proc *p);
#include <kern/locks.h>
#include <pexpert/pexpert.h>

/*
 * 本物の AMFI のモード (起動の引数 ydk_realamfi=1。internal/todo/plan-real-amfi.md の段 2)。本物の kext
 * (AppleMobileFileIntegrity) は tools/start-macos.ps1 -RealAmfi が起動時の kext として渡し、XNU が「security
 * extension」として早く読み込む。このモードでは代役の AMFI の役 (署名の印、権限の辞書、"AMFI" の方針、amfi_ydk.c の
 * 表) を外し、コードのファイルの取り込み (ydk_code_ingest) と特権の許し (Sandbox の代役の役に近い) だけを残す
 */
int ydk_real_amfi(void);
int
ydk_real_amfi(void)
{
	static int v = -1;
	if (v < 0) {
		int x = 0;
		v = (PE_parse_boot_argn("ydk_realamfi", &x, sizeof(x)) && x != 0) ? 1 : 0;
	}
	return v;
}

/*
 * 本物の Sandbox のモード (起動の引数 ydk_realsbx=1。internal/todo/plan-real-amfi.md の段 6)。本物の Sandbox.kext は本物の AMFI
 * に依存する (代役の YdkAMFI の bundle では結べない) ので、本物の AMFI のモードの時だけ効く。play.ps1 の -RealSandbox が
 * 両方を付けて、download\work\kdk26-sbx (Sandbox と AppleMatch) を渡す
 */
int ydk_real_sandbox(void);
int
ydk_real_sandbox(void)
{
	static int v = -1;
	if (v < 0) {
		int x = 0;
		v = (ydk_real_amfi() && PE_parse_boot_argn("ydk_realsbx", &x, sizeof(x)) && x != 0) ? 1 : 0;
	}
	return v;
}

static unsigned ydk_cs_marked, ydk_cs_platform;
extern void *ydk_ent_from_blob(const void *blob, size_t len);
extern int csblob_get_entitlements(struct cs_blob *csblob, void **out_start, size_t *out_length);

/* 起動の引数 ydk_dyld_env=1 (小さな環境での確かめ用) か。ydk_a64=1 の時だけ */
static bool
ydk_dyld_env(void)
{
	extern bool ydk_a64_on(void);
	uint32_t v = 0;
	return ydk_a64_on() && PE_parse_boot_argn("ydk_dyld_env", &v, sizeof(v)) && v != 0;
}
static int
ydk_vnode_check_signature(struct vnode *vp, struct label *label, cpu_type_t cpu_type, struct cs_blob *cs_blob,
    unsigned int *cs_flags, unsigned int *signer_type, int flags, unsigned int platform, char **fatal_failure_desc,
    size_t *fatal_failure_desc_len)
{
	(void)label, (void)cpu_type, (void)signer_type, (void)platform;
	(void)fatal_failure_desc, (void)fatal_failure_desc_len;
	static int cslog = -1;
	if (cslog < 0 && !PE_parse_boot_argn("ydk_cslog", &cslog, sizeof(cslog))) {
		cslog = 0;
	}
	if (cslog && vp != NULL) {
		extern int vn_getpath(struct vnode *vp, char *pathbuf, int *len);
		char path[512];
		int len = sizeof(path);
		if (vn_getpath(vp, path, &len) != 0) {
			path[0] = 0;
		}
		kprintf("ydk_cslog: %s cpu %#x off %#llx flags %#x\n", path, cpu_type,
		    cs_blob ? (unsigned long long)cs_blob->csb_base_offset : 0ull, cs_flags ? *cs_flags : 0);
	}
	/* 書き換えの表に無いファイルは、コードのページを置く前にホストに取り込ませる (ingest_ydk.c)。できなければ走らせない */
	extern int ydk_code_ingest(struct vnode *vp);
	if (ydk_code_ingest(vp) != 0) {
		return EPERM;
	}
	/* hostFS (hostfs_ydk.c): 共有があれば、loginwindow の exec を合図に /Volumes に付ける (3 秒後。ここでは付けない) */
	{
		extern int ydk_hostfs_wanted(void);
		extern void ydk_hostfs_kick(void);
		if (vp != NULL && ydk_hostfs_wanted()) {
			const char *vname = vnode_getname(vp);
			if (vname != NULL) {
				if (strcmp(vname, "loginwindow") == 0) {
					ydk_hostfs_kick();
				}
				vnode_putname(vname);
			}
		}
	}
	if (ydk_real_amfi()) {
		/*
		 * 台本 (boot-check.ps1、guest-cmds.ps1) はデスクトップに来たかを「ydk_amfi: <pid> Dock 」の行で見る。ふつうは代役の
		 * "AMFI" (call 102) が出すが、このモードでは登録しないので、ここで主な本体の受け付けを同じ形で出す
		 */
		if (vp != NULL && cpu_type != 0) {
			const char *vname = vnode_getname(vp);
			if (vname != NULL) {
				if (strcmp(vname, "Dock") == 0 || strcmp(vname, "Finder") == 0 || strcmp(vname, "loginwindow") == 0) {
					kprintf("ydk_amfi: %d %s exec (ydk_cs, real AMFI mode)\n", proc_selfpid(), vname);
				}
				vnode_putname(vname);
			}
		}
		return 0; /* 印と権限は本物の AMFI が付ける */
	}
	if (cs_flags == NULL || (*cs_flags & CS_VALID) == 0) {
		return 0;
	}
	*cs_flags |= CS_SIGNED;
	ydk_cs_marked++;
	/* 権限を辞書にして置く (entitlements_ydk.cpp、amfi_ydk.c が引く。本物では AMFI がここで OSEntitlements を置く) */
	if (cs_blob != NULL && cs_blob->csb_entitlements == NULL) {
		void *start = NULL;
		size_t len = 0;
		if (csblob_get_entitlements(cs_blob, &start, &len) == 0 && start != NULL) {
			cs_blob->csb_entitlements = ydk_ent_from_blob(start, len); /* 作った参照をそのまま渡す */
		}
	}
	/* iOS シミュレーターの dyld_sim: 本物の AMFI は Apple の署名を見て platform binary にする。署名の platform の欄は 0 なので、確かめ用の ydk_dyld_env=1 (下の ydk_amfi_dyld_policy) の時だけまねる */
	if ((flags & MAC_VNODE_CHECK_DYLD_SIM) && ydk_dyld_env()) {
		*cs_flags |= CS_PLATFORM_BINARY;
	}
	extern bool ydk_ios_on(void);
	if (ydk_ios_on()) {
		extern void ydk_ios_register_edt_fstab(void);
		ydk_ios_register_edt_fstab();
	}
	if ((cs_blob != NULL && cs_blob->csb_cd != NULL && cs_blob->csb_cd->platform != 0) || ydk_ios_on()) {
		*cs_flags |= CS_PLATFORM_BINARY;
		if (cs_blob != NULL) {
			cs_blob->csb_platform_binary = 1;
		}
		ydk_cs_platform++;
	}
	/*
	 * 本物の AMFI と同じく、SIP の権限 (entitlement) を cs_flags の印にする。apfs.kext などは entitlement ではなく
	 * cs_entitlement_flags() のこの印を見る (_is_altlink_entitled は CS_INSTALLER。無いと macOS の更新の update brain が
	 * /System/Cryptexes/OS に com.apple.fs.altlink を置けず EPERM で、payload の展開が「1 entries failed」で止まった)
	 */
	if (cs_blob != NULL && cs_blob->csb_entitlements != NULL) {
		extern int ydk_ent_bool(void *ent, const char *name);
		void *ent = cs_blob->csb_entitlements;
		if (ydk_ent_bool(ent, "com.apple.rootless.install") || ydk_ent_bool(ent, "com.apple.rootless.install.heritable")) {
			*cs_flags |= CS_INSTALLER;
		}
		if (ydk_ent_bool(ent, "com.apple.rootless.datavault.controller")) {
			*cs_flags |= CS_DATAVAULT_CONTROLLER;
		}
		if (ydk_ent_bool(ent, "com.apple.rootless.restricted-nvram-variables") ||
		    ydk_ent_bool(ent, "com.apple.rootless.restricted-nvram-variables.heritable")) {
			*cs_flags |= CS_NVRAM_UNRESTRICTED;
		}
	}
	return 0;
}

/*
 * 特権 (priv_check_cred) を許す。root でないプロセスの特権は MAC の方針が許さないと得られない (bsd/kern/kern_priv.c)。
 * 本物の Mac では AMFI や Sandbox の kext が、プロセスの権限 (entitlement) を見て許す (WindowServer は _windowserver で
 * 動き、com.apple.private.kernel.work-interval で PRIV_WORK_INTERVAL を得る。無いと work_interval_ctl が EPERM で、
 * NULL のハンドルを使って落ちた)。対応の分かっているものは権限を見る。表に無い特権は、Apple のプラットフォームの
 * バイナリ (Recovery の中はすべて) なら許し、特権の番号ごとに 1 回記録する (表を詰めるため)
 */
struct proc;
extern struct proc *current_proc(void);
extern boolean_t IOCurrentTaskHasEntitlement(const char *entitlement);
extern const void *amfi; /* libkern/amfi/amfi.c の表 (代役は amfi_ydk.c、本物のモードでは本物の kext が置く) */

/*
 * 今のプロセスが真の bool の権限を持つか。XNU の汎用の問い (amfi の表を引く) なので、代役の辞書でも本物の AMFI の
 * OSEntitlements でも同じに動く (前は csb_entitlements を代役の辞書として直に読んでいた)。表がまだ無い時は持たない
 */
static int
ydk_cur_has_ent(const char *name)
{
	return amfi != NULL && IOCurrentTaskHasEntitlement(name);
}

static const struct {
	int priv;
	const char *ent;
} ydk_priv_ents[] = {
	{1008 /* PRIV_WORK_INTERVAL */, "com.apple.private.kernel.work-interval"},
};

/*
 * iOS (ydk_ios=1) の時の特権。本物の Sandbox.kext と同じく、対応する権限 (entitlement) を持つ時だけ許す。
 * 10004 が無いと、mobile で動く terminusd は NECP の session を作れず、-[NRDPolicySessionManager initManager] の
 * 確かめ (session の priority が Control1 か) で abort する。起動のたびに 3 回落ちた。
 * 下の「プラットフォームのバイナリなら許す」道は、XNU の exec が CS_PLATFORM_BINARY を p_csflags に写さないので
 * (kern_exec.c の ip_csflags の mask) 効いていない。iOS では全部をプラットフォームとしているので、生き返らせると
 * 権限の無いプロセスにも全部の特権を許すことになる。直さず、ここに 1 件ずつ足す。
 * 何を聞かれてどう答えたかは、プロセスの名前と番号ごとに 1 回だけ出す (足りないものを次に足すため)
 */
static const struct {
	int priv;
	const char *ent;
} ydk_ios_priv_ents[] = {
	{PRIV_NET_PRIVILEGED_SOCKET_DELEGATE, "com.apple.private.network.socket-delegate"}, /* mDNSResponder、nsurlsessiond、trustd が、頼んだアプリの代わりに通信する */
	{PRIV_NET_INTERFACE_CONTROL, "com.apple.private.network.interface-control"},
	{PRIV_NET_PRIVILEGED_NETWORK_STATISTICS, "com.apple.private.network.statistics"}, /* symptomsd */
	{PRIV_NET_PRIVILEGED_NECP_POLICIES, "com.apple.private.necp.policies"},
	{PRIV_NET_PRIVILEGED_NECP_MATCH, "com.apple.private.necp.match"},
	{PRIV_NET_RESTRICTED_AWDL, "com.apple.private.network.awdl.restricted"},
	{PRIV_NET_PRIVILEGED_NECP_DROP_ALL_BYPASS, "com.apple.private.necp.drop_all_bypass"},
	{PRIV_NET_RESTRICTED_MANAGEMENT_DATA, "com.apple.private.network.management.data"},
	{PRIV_NETINET_RESERVEDPORT, "com.apple.private.network.reserved-port"},
	{PRIV_SKYWALK_REGISTER_USER_PIPE, "com.apple.private.skywalk.register-user-pipe"},
	{PRIV_SKYWALK_REGISTER_KERNEL_PIPE, "com.apple.private.skywalk.register-kernel-pipe"},
	{PRIV_SKYWALK_REGISTER_NET_IF, "com.apple.private.skywalk.register-net-if"},
	{PRIV_SKYWALK_OBSERVE_ALL, "com.apple.private.skywalk.observe-all"},
	{PRIV_SKYWALK_OBSERVE_STATS, "com.apple.private.skywalk.observe-stats"},
};

static int
ydk_ios_priv_grant(int priv)
{
	int e = EPERM;
	for (size_t i = 0; i < sizeof(ydk_ios_priv_ents) / sizeof(ydk_ios_priv_ents[0]); i++) {
		if (ydk_ios_priv_ents[i].priv == priv) {
			e = ydk_cur_has_ent(ydk_ios_priv_ents[i].ent) ? 0 : EPERM;
			break;
		}
	}
	static uint32_t seen[96];
	static volatile SInt32 nseen;
	char name[32] = "";
	proc_selfname(name, sizeof(name));
	uint32_t h = 2166136261u ^ (uint32_t)priv;
	for (const char *c = name; *c != 0; c++) {
		h = (h * 16777619u) ^ (uint8_t)*c;
	}
	h = (h << 1) | (e == 0);
	const SInt32 max = (SInt32)(sizeof(seen) / sizeof(seen[0]));
	SInt32 n = nseen;
	for (SInt32 i = 0; i < n && i < max; i++) {
		if (seen[i] == h) {
			return e;
		}
	}
	if (n < max && (n = OSIncrementAtomic(&nseen)) < max) {
		seen[n] = h;
		kprintf("ydk_priv: iOS: %d %s の特権 %d を%s\n", proc_selfpid(), name, priv, e == 0 ? "許す" : "断る");
	}
	return e;
}

static int
ydk_priv_grant(kauth_cred_t cred, int priv)
{
	(void)cred;
	struct proc *p = current_proc();
	/*
	 * PRIV_WORK_INTERVAL は権限が無くても許す。AppKit (+0x14f2b81) が性能の調整役 (performance regulator) の work interval を
	 * 作り、失敗すると「Failed to create performance regulator work interval (error 1)」で abort する。AppKit のアプリは
	 * 皆この道を通りうるので、本物の Mac でも権限なしで通るはず [推測]。設定アシスタントは
	 * com.apple.private.kernel.work-interval を持たず、ここで止まった (install-stage3.md の 7.5)。スケジューラへの手がかり
	 * なので、許しても守りは変わらない。権限の無いプロセスに許した時は名前を 1 回だけ出す
	 */
	if (priv == 1008 /* PRIV_WORK_INTERVAL */) {
		if (!ydk_cur_has_ent("com.apple.private.kernel.work-interval")) {
			static uint32_t wi_logged;
			if (wi_logged++ < 16) {
				char name[32] = "";
				proc_selfname(name, sizeof(name));
				kprintf("ydk_priv: %s に PRIV_WORK_INTERVAL を許す (権限なし)\n", name);
			}
		}
		return 0;
	}
	extern bool ydk_ios_on(void);
	if (ydk_ios_on()) {
		return ydk_ios_priv_grant(priv);
	}
	for (size_t i = 0; i < sizeof(ydk_priv_ents) / sizeof(ydk_priv_ents[0]); i++) {
		if (ydk_priv_ents[i].priv == priv) {
			return ydk_cur_has_ent(ydk_priv_ents[i].ent) ? 0 : EPERM;
		}
	}
	if (p == NULL || (proc_getcsflags(p) & CS_PLATFORM_BINARY) == 0) {
		return EPERM;
	}
	static uint64_t logged[4]; /* 特権の番号の下 8 ビットで 1 回だけ */
	unsigned k = (unsigned)priv & 0xff;
	if (!(logged[k / 64] & (1ull << (k % 64)))) {
		logged[k / 64] |= 1ull << (k % 64);
		char name[32] = "";
		proc_selfname(name, sizeof(name));
		kprintf("ydk_priv: %s に特権 %d を許す (プラットフォームのバイナリ、対応の表に無い)\n", name, priv);
	}
	return 0;
}

/*
 * hostFS (hostfs_ydk.c) のファイルを実行の形で写させない (PROT_EXEC を断り、最大の保護からも外して後の mprotect でも
 * 付けられなくする)。実行の形のページはパッチ 0009 が書き換えるので、それが書ける mount のファイルに書き戻される道を
 * 閉じる (plan-hostfs.md の段 4 の関門まで)。noexec の mount でも XNU の mmap は PROT_EXEC を断らない
 */
static int
ydk_file_check_mmap(kauth_cred_t cred, struct fileglob *fg, struct label *label, int prot, int flags, uint64_t file_pos,
    int *maxprot)
{
	extern int ydk_hostfs_vnode(struct vnode *vp);
	(void)cred;
	(void)label;
	(void)flags;
	(void)file_pos;
	if (fg == NULL || FILEGLOB_DTYPE(fg) != DTYPE_VNODE) {
		return 0;
	}
	struct vnode *vp = (struct vnode *)fg_get_data(fg);
	if (vp == NULL || !ydk_hostfs_vnode(vp)) {
		return 0;
	}
	extern bool ydk_a64_dsc_vnode(struct vnode *vp);
	if (ydk_a64_dsc_vnode(vp)) {
		return 0; /* arm64e の共有キャッシュ (書き換えないので、ホストのファイルは変わらない) */
	}
	if (prot & PROT_EXEC) {
		static volatile SInt32 nlog;
		if (OSIncrementAtomic(&nlog) < 16) {
			char name[32] = "";
			proc_selfname(name, sizeof(name));
			kprintf("hostfs: %s の実行の形の写し (prot %d) を断った\n", name, prot);
		}
		return EPERM;
	}
	*maxprot &= ~PROT_EXEC;
	return 0;
}

/*
 * GPU の bundle (Reims の Metal のドライバー) の実行の形の写しを、本物の Sandbox だけが断った時に通すか (パッチ 0042 が
 * security/mac_file.c の mac_file_check_mmap から呼ぶ。Sandbox だけが断り、ほかの方針は許し、PROT_EXEC の時だけ)。
 *
 * WebKit の GPU プロセスの Sandbox の決まりは /Library/GPUBundles を読むのは許すが、実行の形で写すのは許さない。本物の Mac
 * の Reims では RgfxGate (Graft の上の kext) が mac_file_check_mmap を差し替えて通す (ref/reims-vgpu の
 * guest/rgfxgate/src/RgfxGateHooks.cpp の wrapMmap)。yadokari は RgfxGate を使わないので、本物の Sandbox のモード (12-05 から
 * 既定) では GPU プロセスが bundle を読み込めず、Metal の装置が 0 個になり、Safari の WebGL (ANGLE の Metal) の
 * eglInitialize が失敗していた (12-05 の 04:42 から 12-13 まで、GPU プロセスが Reims の装置を開いた起動は 0 回)。
 *
 * 見分けは実行ファイルのパスの完全一致と、検められたコード署名 (cs blob) があること。Reims の cdhash は使えない (bundle は
 * こちらの鍵で署名し直している。AMFITrustedKeys)。AMFI の library validation は別の方針の答えとしてそのまま効く。
 * 起動の引数 ydk_gpusbx=0 で通さない (前の形)
 */
int ydk_mmap_sandbox_exempt(struct fileglob *fg, uint64_t offset, int sbx_error);
int
ydk_mmap_sandbox_exempt(struct fileglob *fg, uint64_t offset, int sbx_error)
{
	static const char *const paths[] = {
		"/Library/GPUBundles/reims-graphics.bundle/Contents/MacOS/reims-graphics",
		"/System/Volumes/Data/Library/GPUBundles/reims-graphics.bundle/Contents/MacOS/reims-graphics",
		"/Library/GPUBundles/reims-graphics.bundle/reims-graphics",
		"/System/Library/Extensions/reims-graphics.bundle/reims-graphics",
		"/System/Library/Extensions/reims-graphics.bundle/Contents/MacOS/reims-graphics",
	};
	static int on = -1;
	if (on < 0) {
		int x = 1;
		(void)PE_parse_boot_argn("ydk_gpusbx", &x, sizeof(x));
		on = x != 0 ? 1 : 0;
	}
	if (!on || fg == NULL || FILEGLOB_DTYPE(fg) != DTYPE_VNODE) {
		return 0;
	}
	struct vnode *vp = (struct vnode *)fg_get_data(fg);
	if (vp == NULL || vnode_vtype(vp) != VREG) {
		return 0;
	}
	char path[160];
	int len = (int)sizeof(path);
	if (vn_getpath(vp, path, &len) != 0) {
		return 0;
	}
	int match = 0;
	for (size_t i = 0; i < sizeof(paths) / sizeof(paths[0]); i++) {
		if (strcmp(path, paths[i]) == 0) {
			match = 1;
		}
	}
	if (!match) {
		return 0;
	}
	size_t cdlen = 0;
	const uint8_t *cd = csfg_get_cdhash(fg, offset, &cdlen);
	static volatile SInt32 nlog;
	char name[32] = "";
	if (OSIncrementAtomic(&nlog) < 16) {
		proc_selfname(name, sizeof(name));
	}
	if (cd == NULL || cdlen == 0) {
		if (name[0]) {
			kprintf("ydk_sbx: GPU の bundle の実行の写しを通さない (署名が無い。Sandbox の誤り %d): %d %s\n", sbx_error,
			    proc_selfpid(), name);
		}
		return 0;
	}
	if (name[0]) {
		kprintf("ydk_sbx: GPU の bundle の実行の写しを通した (Sandbox だけが断った。誤り %d): %d %s\n", sbx_error,
		    proc_selfpid(), name);
	}
	return 1;
}

static struct mac_policy_ops ydk_macf_ops = {
	.mpo_vnode_check_signature = ydk_vnode_check_signature,
	.mpo_priv_grant = ydk_priv_grant,
	.mpo_file_check_mmap = ydk_file_check_mmap,
};

static struct mac_policy_conf ydk_macf_conf = {
	.mpc_name = "ydk_cs",
	.mpc_fullname = "yadokari-xnu code signing marks (stands in for AMFI)",
	.mpc_labelnames = NULL,
	.mpc_labelname_count = 0,
	.mpc_ops = &ydk_macf_ops,
	.mpc_loadtime_flags = 0,
	.mpc_field_off = NULL,
	.mpc_runtime_flags = 0,
};

static mac_policy_handle_t ydk_macf_handle;

/*
 * Sandbox.kext の代わり (名前だけ)。本物の Mac では Sandbox.kext が MAC の方針 "Sandbox" を登録し、libsystem_sandbox は
 * __mac_syscall("Sandbox", 番号, 引数) で問い合わせる。launchd は Mach のサービスを探す問い合わせのたびに
 * sandbox_check_by_audit_token で「探してよいか」を聞き、方針が無くて失敗すると断る (「denied lookup ... error = 159:
 * Sandbox restriction」)。Recovery の通常の起動で notifyd、opendirectoryd などを誰も探せず、デーモンが次々に終わった。
 * 本物の Sandbox.kext は本物の AMFI の kext を要る (コードのページの書き換えとぶつかる) ので、まずは方針の名前だけを
 * 置き、どの問い合わせにも 0 (許す) と答える。例外は、拡張の発行 (5) の token と、プロファイルを当てた (0) プロセス
 * について「入ったか」の問い合わせに入ったと答えること (下)。起動の引数 ydk_sbx=1 で番号を出す (本物に替えるとき、
 * 何が呼ばれているかを知るため)
 */
static int ydk_sbx_log = -1;

/*
 * 5 は拡張 (sandbox extension) の発行。libsystem_sandbox の _sandbox_extension_issue は {class, type, path, flags,
 * 出力の buf (0x3ff0 バイト), pid, pidversion} を渡し、buf に入った token を返す。何も書かないと空の token になり、
 * secinitd の返事の CONTAINER_ROOT_EXTENSION が空で、サンドボックスに入るアプリ (FSKit の msdos / exfat など) が
 * libsecinit の「invalid container extension」で落ちる。方針は何も止めないので、本物と同じ形の token を作って返す
 * (使う側の consume (6) は 0 を返して handle 0 になる)
 */
#define YDK_SBX_TOKEN_MAX 0x3ff0

static void
ydk_sbx_issue(user_addr_t arg)
{
	uint64_t a[7];
	if (copyin(arg, a, sizeof(a)) != 0 || a[4] == 0) {
		return;
	}
	char cls[128] = "", path[MAXPATHLEN] = "";
	size_t n = 0;
	if (a[0] && copyinstr((user_addr_t)a[0], cls, sizeof(cls), &n) != 0) {
		cls[0] = 0;
	}
	if (a[2] && copyinstr((user_addr_t)a[2], path, sizeof(path), &n) != 0) {
		path[0] = 0;
	}
	char *tok = kalloc_data(YDK_SBX_TOKEN_MAX, Z_WAITOK | Z_ZERO);
	if (tok == NULL) {
		return;
	}
	/* 本物の token: HMAC;flags;...;class;...;path。HMAC は確かめる者がいないので 0 */
	int len = snprintf(tok, YDK_SBX_TOKEN_MAX,
	    "0000000000000000000000000000000000000000000000000000000000000000;00;%08x;00000000;00000000;000000000000001a;%s;01;"
	    "01000000;0000000000000000;01;%s", (unsigned)a[3], cls, path);
	if (len > 0) {
		(void)copyout(tok, (user_addr_t)a[4], MIN((size_t)len + 1, YDK_SBX_TOKEN_MAX));
	}
	kfree_data(tok, YDK_SBX_TOKEN_MAX);
}

/*
 * サンドボックスに入ったプロセスの印。0 はプロファイルを自分に当てる (sandbox_init、libsecinit の App Sandbox)。
 * 方針は何も止めないが、「入ったか」の問い合わせ (2 で操作が NULL。sandbox_check(pid, NULL, 0)) には本物と同じく
 * 入ったと答える。libxpc の _xpc_objc_main は、Info.plist の XPCService に _SandboxProfile のあるサービス (FSKit の
 * msdos / exfat の appex) で自分が入ったかを確かめ、入っていないと「XPC service requested sandbox, but is not
 * sandboxed!」で止まる (ud2、SIGILL)。fskitd はディスクを調べ終わらず /dev/rdisk1 を開いたままにし、ディスクの
 * 丸ごとの消去が -69877 になった。1 (名前の付いた組み込みのプロファイル、デーモンの約 50 個が使う) は、印を付けると
 * 問い合わせる側の道が変わる範囲が広いので、まだ印を付けない。プロセスは pid と uniqueid (pid の使い回しで取り違え
 * ないため) で覚え、終わる時に消す
 */
#define YDK_SBX_MAX 2040 /* user_ydk.c の MAX_UPMAP と同じ (前は 256。あふれると印が付かず「not sandboxed」に戻る) */
static LCK_GRP_DECLARE(ydk_sbx_lck_grp, "ydk_sbx");
static LCK_SPIN_DECLARE(ydk_sbx_lock, &ydk_sbx_lck_grp);
static struct {
	int pid;
	uint32_t bits; /* YDK_SBX_IN: call 0 で自分に当てた (「入ったか」に入ったと答える)。YDK_SBX_APPLY1: call 1 で当てた */
	uint64_t uniqueid;
} ydk_sbx_procs[YDK_SBX_MAX];
#define YDK_SBX_IN 1u
#define YDK_SBX_APPLY1 2u

static void
ydk_sbx_mark(struct proc *p, uint32_t bit)
{
	int pid = proc_pid(p);
	uint64_t uid = proc_uniqueid(p);
	int freei = -1;
	lck_spin_lock(&ydk_sbx_lock);
	for (int i = 0; i < YDK_SBX_MAX; i++) {
		if (ydk_sbx_procs[i].pid == pid && ydk_sbx_procs[i].uniqueid == uid) {
			ydk_sbx_procs[i].bits |= bit;
			freei = -2;
			break;
		}
		if (freei == -1 && ydk_sbx_procs[i].pid == 0) {
			freei = i;
		}
	}
	if (freei >= 0) {
		ydk_sbx_procs[freei].pid = pid;
		ydk_sbx_procs[freei].bits = bit;
		ydk_sbx_procs[freei].uniqueid = uid;
	}
	lck_spin_unlock(&ydk_sbx_lock);
	if (freei == -1) {
		kprintf("ydk_sbx: サンドボックスの印の表があふれた (pid %d)\n", pid);
	}
}

static bool
ydk_sbx_marked_bits(int pid, uint32_t bit)
{
	if (pid <= 0) {
		return false;
	}
	struct proc *t = proc_find(pid);
	if (t == NULL) {
		return false;
	}
	uint64_t uid = proc_uniqueid(t);
	proc_rele(t);
	bool r = false;
	lck_spin_lock(&ydk_sbx_lock);
	for (int i = 0; i < YDK_SBX_MAX; i++) {
		if (ydk_sbx_procs[i].pid == pid && ydk_sbx_procs[i].uniqueid == uid) {
			r = (ydk_sbx_procs[i].bits & bit) != 0;
			break;
		}
	}
	lck_spin_unlock(&ydk_sbx_lock);
	return r;
}

/*
 * コンテナのパス。libsystem_sandbox の sandbox_set_container_path_for_audit_token は call 0x42 {pid, pidversion, path}、
 * sandbox_set_container_path_for_signing_id は call 0xd {signing id, path, 0, -1} で置き、
 * sandbox_container_path_for_pid / _for_audit_token は call 4 {pid, pidversion, buf, len, 印 (1 なら pidversion も比べる)}
 * で問う [読んだ。macOS 26 の x86_64h の共有キャッシュ]。前は call 4 に何も書かず、ExtensionFoundation の
 * -[EXPKService checkEnvironment:] が「plugin has invalid sandbox or container: error 0 path ?」(buf が「?」のまま) を
 * 投げ、拡張 (音声合成の AU、Spotlight の拡張など) が XPC の最初のメッセージで落ち続けた (install-stage3.md の 7.5)。
 * 置かれたパスを覚えて call 4 で返す。
 * 覚えていないプロセスには、本物と同じく ENOTSUP を返す (12-05 まではここも 0 で何も書かず、dirhelper がそれを「コンテナの
 * パスは空」と読んで、すべてのプロセスの Darwin のディレクトリ (confstr の _CS_DARWIN_USER_TEMP_DIR など) の頼みを
 * ENOENT で返していた。cloudd は短いパスを contacts.sb の (substring _darwin 0 54) に渡してサンドボックスに入れず、
 * 起動のたびに abort していた。decisions-2026-12-04.md の「サンドボックスの代役のコンテナの問い」)。本物の Mac
 * (macOS 15.7.4) で call 4 を直に呼んで確かめた [測った]: コンテナの無い自分と、同じユーザーのほかのプロセスは
 * -1 / errno 45 (ENOTSUP)、無い pid は errno 3 (ESRCH)、buf はどれも書かない
 */
#define YDK_SBX_CPATH_MAX 2040 /* 同じ。あふれるとコンテナのパスを返せない */
static struct ydk_sbx_cpath {
	int pid, pidversion; /* pid が 0 なら署名の ID で引く欄 (signing_id) */
	char *signing_id;
	char *path;
} ydk_sbx_cpaths[YDK_SBX_CPATH_MAX];
static LCK_MTX_DECLARE(ydk_sbx_cpath_mtx, &ydk_sbx_lck_grp);
static uint32_t ydk_sbx_cpath_logged[3];

static void
ydk_sbx_cpath_log(int kind, const char *what, int pid, const char *s1, const char *s2)
{
	/*
	 * 種類 (0 置いた、1 返した、2 知らなかった) ごとに最初の 64 回だけ出す (0x42 / 0xd が実際に呼ばれるか、call 4 に何を
	 * 返したかを見るため)。ydk_sbx=1 なら全部
	 */
	if (ydk_sbx_cpath_logged[kind]++ < 64 || ydk_sbx_log > 0) {
		char name[32] = "";
		proc_selfname(name, sizeof(name));
		kprintf("ydk_sbx: container %s: by %d %s, pid %d %s %s\n", what, proc_selfpid(), name, pid, s1 ? s1 : "",
		    s2 ? s2 : "");
	}
}

static char *
ydk_sbx_strdup_user(user_addr_t a)
{
	if (a == 0) {
		return NULL;
	}
	char *buf = kalloc_data(MAXPATHLEN, Z_WAITOK | Z_ZERO);
	size_t n = 0;
	if (buf != NULL && copyinstr(a, buf, MAXPATHLEN, &n) != 0) {
		kfree_data(buf, MAXPATHLEN);
		return NULL;
	}
	return buf;
}

static void
ydk_sbx_cpath_free(struct ydk_sbx_cpath *e)
{
	if (e->path) {
		kfree_data(e->path, MAXPATHLEN);
	}
	if (e->signing_id) {
		kfree_data(e->signing_id, MAXPATHLEN);
	}
	e->path = e->signing_id = NULL;
	e->pid = e->pidversion = 0;
}

/* call 0 (pid で)、0x42 (pid で)、0xd (署名の ID で): パスを覚える (同じ鍵の欄は置き換える) */
static void
ydk_sbx_cpath_set(const char *what, int pid, int pidversion, user_addr_t uid, user_addr_t upath)
{
	char *path = ydk_sbx_strdup_user(upath);
	char *sid = pid ? NULL : ydk_sbx_strdup_user(uid);
	if (path == NULL || (pid == 0 && sid == NULL)) {
		if (path) {
			kfree_data(path, MAXPATHLEN);
		}
		if (sid) {
			kfree_data(sid, MAXPATHLEN);
		}
		return;
	}
	ydk_sbx_cpath_log(0, what, pid, sid, path);
	lck_mtx_lock(&ydk_sbx_cpath_mtx);
	struct ydk_sbx_cpath *slot = NULL;
	for (int i = 0; i < YDK_SBX_CPATH_MAX; i++) {
		struct ydk_sbx_cpath *e = &ydk_sbx_cpaths[i];
		bool same = pid ? (e->pid == pid) : (e->pid == 0 && e->signing_id && strcmp(e->signing_id, sid) == 0);
		if (same) {
			ydk_sbx_cpath_free(e);
			slot = e;
			break;
		}
		if (slot == NULL && e->path == NULL) {
			slot = e;
		}
	}
	if (slot != NULL) {
		slot->pid = pid;
		slot->pidversion = pidversion;
		slot->signing_id = sid;
		slot->path = path;
		sid = path = NULL;
	}
	lck_mtx_unlock(&ydk_sbx_cpath_mtx);
	if (path) {
		kprintf("ydk_sbx: コンテナのパスの表があふれた\n");
		kfree_data(path, MAXPATHLEN);
	}
	if (sid) {
		kfree_data(sid, MAXPATHLEN);
	}
}

/*
 * iOS (ydk_ios=1 の時だけ)。iOS の本物の Sandbox.kext は、exec の時に権限と置き場を見て sandbox に入れ、コンテナのパスも自分で
 * containermanagerd に聞いて持つ (macOS の libsecinit のように、プロセスが call 0 で当てに来ることは無い)。代役は exec で何もしないので、
 *   - PlugInKit の checkEnvironment: が「plugin has invalid sandbox or container: error %d path %s」を投げ、拡張 (KonaSynthesizer と
 *     *AUSP、Mail とメモの Intents、Spotlight の拡張など) が起きるたびに abort した (call 4 がコンテナを知らない)
 *   - BlastDoor が「BlastDoor cannot run unsandboxed.」で止まった (call 2 で操作が NULL)
 * [どちらもクラッシュの記録の番地を逆アセンブルして読んだ]。自分について聞いた時だけ答える (cfprefsd などがほかのプロセスについて聞く
 * 道は変えない)。起動の引数 ydk_ios_sbx=0 で切る
 */
static bool
ydk_ios_sbx_on(void)
{
	extern bool ydk_ios_on(void);
	static int on = -1;
	if (on < 0) {
		int v = 1;
		(void)PE_parse_boot_argn("ydk_ios_sbx", &v, sizeof(v));
		on = v != 0 && ydk_ios_on();
	}
	return on > 0;
}

/*
 * 今のプロセスが、本物なら sandbox に入っているか (署名の権限と実行ファイルの置き場で見る)。0 入っていない、1 自分の profile だけの
 * デーモンや XPC サービス (コンテナは無い)、2 コンテナを持つアプリと拡張
 */
static int
ydk_ios_sbx_self_in(void)
{
	extern struct cs_blob *csproc_get_blob(struct proc *p);
	extern void *csblob_os_entitlements_get(struct cs_blob *csblob);
	extern int ydk_ent_bool(void *ent, const char *name);
	extern void *ydk_ent_copy(void *ent, const char *name);
	extern void osobject_release(void *object);
	extern int vn_getpath(struct vnode *vp, char *pathbuf, int *len);
	struct proc *p = current_proc();
	struct cs_blob *b = csproc_get_blob(p);
	void *ent = b != NULL ? csblob_os_entitlements_get(b) : NULL;
	if (ent != NULL) {
		if (ydk_ent_bool(ent, "com.apple.private.security.no-sandbox")) {
			return 0;
		}
		if (ydk_ent_bool(ent, "com.apple.security.app-sandbox") ||
		    ydk_ent_bool(ent, "com.apple.private.security.container-required")) {
			return 2;
		}
		void *prof = ydk_ent_copy(ent, "com.apple.private.sandbox.profile:embedded");
		if (prof != NULL) {
			osobject_release(prof);
			return 1;
		}
	}
	/* インストールしたアプリとその拡張 */
	static const char apps[] = "/private/var/containers/Bundle/Application/";
	bool in = false;
	char *path = kalloc_data(MAXPATHLEN, Z_WAITOK | Z_ZERO);
	int len = MAXPATHLEN;
	if (path != NULL && p->p_textvp != NULL && vn_getpath(p->p_textvp, path, &len) == 0) {
		in = strncmp(path, apps, sizeof(apps) - 1) == 0;
	}
	if (path != NULL) {
		kfree_data(path, MAXPATHLEN);
	}
	return in ? 2 : 0;
}

/*
 * 今のプロセスのコンテナのパス (out は MAXPATHLEN)。RunningBoard は containermanagerd にコンテナを作らせ、そのパスを HOME と
 * CFFIXED_USER_HOME で渡す [RunningBoard の文字列から推測] ので、コンテナの置き場を指す時だけそれを使う。でたらめなパスは返さない
 */
static bool
ydk_ios_self_container(char *out)
{
	extern bool ydk_self_env(const char *name, char *out, size_t cap);
	static const char *const names[] = { "CFFIXED_USER_HOME", "HOME" };
	static uint32_t missed;
	char *v = kalloc_data(MAXPATHLEN, Z_WAITOK | Z_ZERO);
	if (v == NULL) {
		return false;
	}
	bool ok = false;
	for (int i = 0; i < 2 && !ok; i++) {
		if (!ydk_self_env(names[i], v, MAXPATHLEN)) {
			continue;
		}
		const char *t = strncmp(v, "/private/var/", 13) == 0 ? v + 8 : v;
		if (strncmp(t, "/var/mobile/Containers/Data/", 28) == 0 || strncmp(t, "/var/containers/Data/", 21) == 0) {
			ok = snprintf(out, MAXPATHLEN, "/private%s", t) < MAXPATHLEN;
		}
	}
	if (!ok && missed++ < 32) {
		char name[32] = "";
		proc_selfname(name, sizeof(name));
		kprintf("ydk_sbx: iOS のコンテナが環境変数から分からない: %d %s HOME=%s\n", proc_selfpid(), name, v);
	}
	kfree_data(v, MAXPATHLEN);
	return ok;
}

/*
 * call 4: 覚えたパスがあれば buf に書いて 0。覚えていなければ ENOTSUP、pid のプロセスが無ければ ESRCH (上の注の、本物の
 * Mac で測った答え)。引数がおかしい時と pidversion が合わない時は、測っていないので前のまま 0
 */
static int
ydk_sbx_cpath_get(user_addr_t arg)
{
	uint64_t a[5];
	if (copyin(arg, a, sizeof(a)) != 0 || a[2] == 0 || a[3] == 0) {
		return 0;
	}
	int pid = (int)a[0];
	struct proc *p = proc_find(pid);
	if (p == NULL) {
		return ESRCH;
	}
	int pv = proc_pidversion(p);
	/* 署名の ID は proc の署名の中を指すので、proc_rele の前に写す */
	char idbuf[256];
	const char *ident = NULL;
	const char *cid = cs_identity_get(p);
	if (cid != NULL) {
		strlcpy(idbuf, cid, sizeof(idbuf));
		ident = idbuf;
	}
	proc_rele(p);
	if (a[4] == 1 && (int)a[1] != pv) {
		return 0;
	}
	char *out = kalloc_data(MAXPATHLEN, Z_WAITOK | Z_ZERO);
	if (out == NULL) {
		return 0;
	}
	lck_mtx_lock(&ydk_sbx_cpath_mtx);
	for (int pass = 0; pass < 2 && out[0] == 0; pass++) {
		for (int i = 0; i < YDK_SBX_CPATH_MAX; i++) {
			struct ydk_sbx_cpath *e = &ydk_sbx_cpaths[i];
			if (e->path == NULL) {
				continue;
			}
			if (pass == 0 ? (e->pid == pid && e->pidversion == pv) :
			    (e->pid == 0 && ident != NULL && strcmp(e->signing_id, ident) == 0)) {
				strlcpy(out, e->path, MAXPATHLEN);
				break;
			}
		}
	}
	lck_mtx_unlock(&ydk_sbx_cpath_mtx);
	int err = 0;
	if (out[0] == 0 && ydk_ios_sbx_on() && pid == proc_selfpid() && ydk_ios_sbx_self_in() == 2 && ydk_ios_self_container(out)) {
		static uint32_t said;
		if (said++ < 64) {
			kprintf("ydk_sbx: iOS container (self): %d %s %s\n", pid, ident ? ident : "", out);
		}
	}
	if (out[0] != 0) {
		size_t len = strlen(out) + 1;
		if (len <= a[3]) {
			(void)copyout(out, (user_addr_t)a[2], len);
		}
		ydk_sbx_cpath_log(1, "get", pid, ident, out);
	} else {
		ydk_sbx_cpath_log(2, "get (unknown; ENOTSUP)", pid, ident, NULL);
		err = ENOTSUP;
	}
	kfree_data(out, MAXPATHLEN);
	return err;
}

extern int proc_exitstatus(struct proc *p);
extern void proc_name(int pid, char *buf, int size);

static void
ydk_sbx_proc_exit(struct proc *p)
{
	int pid = proc_pid(p);
	/*
	 * プロセスが終わるたびに 1 行 (同じデーモンが何度も起動し直す訳を見るため。install-stage3.md の 7.5)。
	 * 終わり方は wait の形 (下 7 ビットがシグナル、0 なら 8〜15 ビットが exit の値)
	 */
	{
		/* 終わる途中のプロセスは pid で引けない (proc_name が空になった) ので、proc から名前を取る */
		extern const char *proc_best_name(struct proc *p);
		char nm[32] = "";
		const char *bn = proc_best_name(p);
		if (bn != NULL) {
			strlcpy(nm, bn, sizeof(nm));
		}
		int st = proc_exitstatus(p);
		if ((st & 0x7f) != 0) {
			kprintf("ydk_exit: pid %d %s signal %d\n", pid, nm, st & 0x7f);
			int sg = st & 0x7f;
			if (sg >= 4 && sg <= 11 && sg != 9) {
				extern void ydk_a64_crash_log(int pid);
				ydk_a64_crash_log(pid);
			}
		} else {
			kprintf("ydk_exit: pid %d %s exit %d\n", pid, nm, (st >> 8) & 0xff);
			/* ARM のユーザーランド: Data が付いたら、デーモンが起きる前に arm64e の共有キャッシュの置き場を付ける (hostfs_ydk.c) */
			extern bool ydk_a64_on(void);
			extern void ydk_hostfs_a64_early(void);
			if (ydk_a64_on() && strcmp(nm, "apfs_boot_util") == 0) {
				ydk_hostfs_a64_early();
			}
		}
	}
	lck_spin_lock(&ydk_sbx_lock);
	for (int i = 0; i < YDK_SBX_MAX; i++) {
		if (ydk_sbx_procs[i].pid == pid) {
			ydk_sbx_procs[i].pid = 0;
			ydk_sbx_procs[i].uniqueid = 0;
		}
	}
	lck_spin_unlock(&ydk_sbx_lock);
	/* pid で覚えたコンテナのパスを外す (署名の ID のものは残す) */
	lck_mtx_lock(&ydk_sbx_cpath_mtx);
	for (int i = 0; i < YDK_SBX_CPATH_MAX; i++) {
		if (ydk_sbx_cpaths[i].pid == pid && ydk_sbx_cpaths[i].path != NULL) {
			ydk_sbx_cpath_free(&ydk_sbx_cpaths[i]);
		}
	}
	lck_mtx_unlock(&ydk_sbx_cpath_mtx);
}

/*
 * 2 は確かめ (sandbox_check)。引数は {uint64_t *出力, pid, 操作の名前, フィルターの種類, フィルターの値, 印, ...}。
 * 出力に 0 でない値を書くと sandbox_check は 1 を返す (操作があれば「断る」、操作が NULL なら「入っている」)。
 * 操作のある問い合わせには何も書かない (許す)
 */
static void
ydk_sbx_check(user_addr_t arg)
{
	uint64_t a[3];
	if (copyin(arg, a, sizeof(a)) != 0 || a[0] == 0 || a[2] != 0) {
		return;
	}
	if (ydk_sbx_marked_bits((int)a[1], YDK_SBX_IN) ||
	    (ydk_ios_sbx_on() && (int)a[1] == proc_selfpid() && ydk_ios_sbx_self_in() != 0)) {
		uint64_t one = 1;
		(void)copyout(&one, (user_addr_t)a[0], sizeof(one));
	}
}

static int
ydk_sbx_syscall(struct proc *p, int call, user_addr_t arg)
{
	int ret = 0; /* call 4 の答えだけ返す。ほかの call は前のまま 0 */
	if (call == 1 && p != NULL) {
		ydk_sbx_mark(p, YDK_SBX_APPLY1); /* 「入ったか」の答えは変えない。データボールトの一覧だけに使う (下) */
	}
	if (call == 0 && p != NULL) {
		ydk_sbx_mark(p, YDK_SBX_IN);
		/*
		 * libsecinit の __libsecinit_appsandbox は call 0 に {プロファイル, 長さ, コンテナのパス, パスの長さ + 1} を渡す
		 * [読んだ]。コンテナのパスは secinitd の返事の CONTAINER_ROOT_PATH。覚えて call 4 で返す (本物の Sandbox.kext も
		 * プロセスのコンテナとして持つと見ている [推測])
		 */
		uint64_t a[4];
		if (arg && copyin(arg, a, sizeof(a)) == 0 && a[2] != 0) {
			ydk_sbx_cpath_set("set (apply)", proc_pid(p), proc_pidversion(p), 0, (user_addr_t)a[2]);
		}
	}
	if (call == 2 && arg) {
		ydk_sbx_check(arg);
	}
	if (call == 5 && arg) {
		ydk_sbx_issue(arg);
	}
	if (call == 4 && arg) {
		ret = ydk_sbx_cpath_get(arg);
	}
	if (call == 0x41 && ydk_ios_sbx_on()) {
		/*
		 * sandbox_enable_state_flag。0 を返せば成功と見る [libsystem_sandbox を逆アセンブルして読んだ]。BlastDoor は call 2 の
		 * 確かめを通った後に "blastdoor-post-launch" で呼ぶので、この行が出れば通っている
		 */
		static uint32_t flagged;
		if (flagged++ < 32) {
			char name[32] = "";
			proc_selfname(name, sizeof(name));
			kprintf("ydk_sbx: iOS state flag (call 0x41): %d %s\n", proc_selfpid(), name);
		}
	}
	if (call == 0x42 && arg) {
		uint64_t a[3];
		if (copyin(arg, a, sizeof(a)) == 0 && (int)a[0] > 0) {
			ydk_sbx_cpath_set("set (audit token)", (int)a[0], (int)a[1], 0, (user_addr_t)a[2]);
		}
	}
	if (call == 0xd && arg) {
		uint64_t a[2];
		if (copyin(arg, a, sizeof(a)) == 0) {
			ydk_sbx_cpath_set("set (signing id)", 0, 0, (user_addr_t)a[0], (user_addr_t)a[1]);
		}
	}
	if (ydk_sbx_log < 0) {
		int v = 0;
		ydk_sbx_log = PE_parse_boot_argn("ydk_sbx", &v, sizeof(v)) ? v : 0;
	}
	if (ydk_sbx_log) {
		char name[32] = "";
		proc_selfname(name, sizeof(name));
		kprintf("ydk_sbx: %d %s call %d arg %#llx\n", proc_selfpid(), name, call, (unsigned long long)arg);
		/* ydk_sbx=2: 引数の構造体 (先頭の 8 語) と、その中のユーザーの文字列を出す (拡張の発行などの形を知るため) */
		uint64_t w[8];
		if (ydk_sbx_log >= 2 && call != 2 && call != 4 && arg && copyin(arg, w, sizeof(w)) == 0) {
			for (int i = 0; i < 8; i++) {
				char s[72];
				size_t n = 0;
				s[0] = 0;
				if (w[i] >= 0x1000 && w[i] < 0x800000000000ULL && copyinstr((user_addr_t)w[i], s, 64, &n) != 0) {
					s[0] = 0;
				}
				kprintf("ydk_sbx:   [%d] %#llx \"%s\"\n", i, (unsigned long long)w[i], s);
			}
		}
	}
	return ret;
}

/*
 * データボールト (UF_DATAVAULT の付いたディレクトリ)。本物は Sandbox.kext が守り、XNU は印を受け継ぐだけ。代役は何も止めて
 * いなかったので、ショートカットの siriactionsd (WorkflowKit の WFSandboxEnter) がサンドボックスに入った後に自分のデータ
 * ボールト (com.apple.siriactionsd.ShortcutsSandboxCache) を一覧できてしまい (contentsOfDirectoryAtURL: が
 * NSFileReadNoPermissionError = 257 で失敗するのを確かめる)、「sandbox not properly applied」で exit(1) し続けた。アプリを
 * 閉じる時は、AppKit のサービスメニューがショートカットに同期で問い合わせ、約 3 秒止まっていた (decisions-2026-12-04.md)。
 * WorkflowKit はプロファイルを call 1 で当てる。call 1 で当てたプロセス (YDK_SBX_APPLY1) がデータボールトを一覧するのを
 * EPERM で断る。call 0 で当てるプロセス (routined、ScreenTimeAgent) は自分のデータボールトを普通に一覧していて、本物でも
 * 許されている見込みなので断らない (1 回目に印を区別せず断って routined を巻き込んだ)。中のファイルを名前で開くのは許したまま。
 * 断るたびに 64 回まで記録 (巻き込みを見るため)
 */
static uint32_t ydk_sbx_dv_logged;

static int
ydk_sbx_vnode_check_readdir(kauth_cred_t cred, struct vnode *dvp, struct label *dlabel)
{
	(void)cred;
	(void)dlabel;
	if (dvp == NULL || !ydk_sbx_marked_bits(proc_selfpid(), YDK_SBX_APPLY1)) {
		return 0;
	}
	struct vnode_attr va;
	VATTR_INIT(&va);
	VATTR_WANTED(&va, va_flags);
	if (vnode_getattr(dvp, &va, vfs_context_current()) != 0 || !VATTR_IS_SUPPORTED(&va, va_flags) ||
	    !(va.va_flags & UF_DATAVAULT)) {
		return 0;
	}
	/*
	 * 断るのは WorkflowKit がサンドボックスの効きの確かめに使うデータボールト (名前が .ShortcutsSandboxCache で終わる。
	 * siriactionsd、BackgroundShortcutRunner) だけ。call 1 で当てるデーモンの多く (nsurlsessiond、mobileassetd、coreduetd、
	 * AppSSODaemon、aned など) は自分のデータボールトを一覧していて、本物では許されている (2 回目にデータボールト全部を
	 * 断って巻き込んだ)
	 */
	const char *dn = vnode_getname(dvp);
	static const char suffix[] = ".ShortcutsSandboxCache";
	size_t dl = dn ? strlen(dn) : 0, sl = sizeof(suffix) - 1;
	int hit = dn && dl >= sl && strcmp(dn + dl - sl, suffix) == 0;
	if (hit && ydk_sbx_dv_logged++ < 64) {
		char pname[32] = "";
		proc_selfname(pname, sizeof(pname));
		kprintf("ydk_sbx: ショートカットのデータボールトの一覧を断った: %d %s %s\n", proc_selfpid(), pname, dn);
	}
	if (dn) {
		vnode_putname(dn);
	}
	return hit ? EPERM : 0;
}

/*
 * iOS (ydk_ios=1) だけ: audiomxd に BTAudioHALPlugin.driver を読ませない。相手の bluetoothd は止めてある (hostfs_ydk.c の ydk_ios_seed_disabled) ので、
 * 読むと com.apple.BTAudioHALPlugin.xpc へ 1 秒に約 6,500 回つなぎ直し続け、断る側の launchd と合わせて 2 コア近くを使う (2026-12-28)。
 * ydk_macf_init が iOS の時だけ登録する
 */
static int
ydk_ios_vnode_check_open(kauth_cred_t cred, struct vnode *vp, struct label *label, int acc_mode)
{
	extern int vn_getpath(struct vnode *vp, char *pathbuf, int *len);
	static const char bt[] = "/System/Library/Audio/Plug-Ins/HAL/BTAudioHALPlugin.driver";
	(void)cred;
	(void)label;
	(void)acc_mode;
	char name[32] = "";
	proc_selfname(name, sizeof(name));
	if (vp == NULL || strcmp(name, "audiomxd") != 0) {
		return 0;
	}
	char path[256];
	int len = sizeof(path);
	if (vn_getpath(vp, path, &len) != 0 || strncmp(path, bt, sizeof(bt) - 1) != 0 ||
	    (path[sizeof(bt) - 1] != 0 && path[sizeof(bt) - 1] != '/')) {
		return 0;
	}
	static volatile SInt32 nlog;
	if (OSIncrementAtomic(&nlog) < 4) {
		kprintf("ydk_ios: audiomxd に %s を読ませない (bluetoothd が無い)\n", path);
	}
	return ENOENT;
}
static struct mac_policy_ops ydk_sbx_ops = {
	.mpo_policy_syscall = ydk_sbx_syscall,
	.mpo_proc_notify_exit = ydk_sbx_proc_exit,
	.mpo_vnode_check_readdir = ydk_sbx_vnode_check_readdir,
};

static struct mac_policy_conf ydk_sbx_conf = {
	.mpc_name = "Sandbox",
	.mpc_fullname = "yadokari-xnu stand-in for Sandbox.kext (allows everything)",
	.mpc_labelnames = NULL,
	.mpc_labelname_count = 0,
	.mpc_ops = &ydk_sbx_ops,
	.mpc_loadtime_flags = 0,
	.mpc_field_off = NULL,
	.mpc_runtime_flags = 0,
};

static mac_policy_handle_t ydk_sbx_handle;

/*
 * AppleMobileFileIntegrity.kext と Quarantine.kext の方針の名前の代わり。本物の Mac にはどちらも必ずあり、libsystem
 * は __mac_syscall("AMFI", ...) と ("Quarantine", ...) を使う。方針が無いと ENOPOLICY (103) になり、cfprefsd や
 * fskitd は起動のすぐ後で終わって (exit 254 / 1) 起動と終了を繰り返した。意味の分かった番号だけに答え、ほかは
 * 番号と引数の頭を出して ENOTSUP を返す (中身を書かずに成功を返すと、呼んだ側が書かれていない出力を使う)
 *   AMFI 90: dyld の方針 (amfi_check_dyld_policy_self)。引数は {uint64_t 入力の印, uint64_t *出力の印}。下の
 *            ydk_amfi_dyld_policy の印を書く (@ のパスの展開と、実行ファイル自身の dyld の変数だけ)
 *   Quarantine 87: プロセスの隔離の情報を取る。隔離されていないプロセスと同じく ENOATTR (93) を返す
 *   Quarantine 80 / 82 / 88: ファイルとマウントの隔離の情報を取る。ENOATTR (隔離されていない。ydk_qtn_syscall)
 *   Quarantine 180 / 181 / 182: 責任者のプロセス (ARM のユーザーランドの時だけ。下の ydk_resp_get と ydk_resp_set)
 */
static void
ydk_macsc_log(const char *pol, int call, user_addr_t arg)
{
	uint64_t a[4] = {0, 0, 0, 0};
	(void)copyin(arg, a, sizeof(a));
	char name[32] = "";
	proc_selfname(name, sizeof(name));
	kprintf("ydk_macsc: %d %s %s call %d arg %#llx [%#llx %#llx %#llx %#llx]\n", proc_selfpid(), name, pol, call,
	    (unsigned long long)arg, (unsigned long long)a[0], (unsigned long long)a[1], (unsigned long long)a[2],
	    (unsigned long long)a[3]);
}

/*
 * dyld の方針の出力の印 (amfi_check_dyld_policy_self)。印の並びは BaseSystem 26.6.2 の /usr/lib/dyld の逆アセンブルで
 * 確かめた: ProcessConfig::Security::getAMFI の戻り値の bit 0 が Security+0x11 (allowAtPaths) に入り、
 * 「security policy does not allow @ path expansion」の確かめはそこを読む。入力の bit 1 は dyld が本体に
 * __RESTRICT,__restrict がある時に立てる (SyscallDelegate::amfiFlags)。
 *
 * 前は全部のプロセスに 0 を返していた。すると @executable_path、@loader_path、@rpath で指す共有キャッシュの外の
 * ライブラリが読めない (InstallAssistant が IA.bundle を dlopen できず、「このコンピュータにインストールできません」の
 * 警告になった。internal/design/install.md)。本物の Mac の AMFI は、制限されたプロセス (setuid / setgid、
 * __RESTRICT の区画) でなければ @ のパスを許す (Apple の app も @rpath の framework を使う)。
 * bit 7 は実行ファイル自身の LC_DYLD_ENVIRONMENT。後から入れた版の Safari は、これで自分の framework (StagedFrameworks) を選ぶ。許さないと
 * 共有キャッシュの古い SafariCore を読み、SafariBookmarksSyncAgent などが「Symbol missing」で落ち続けた (2026-12-17)。
 * ydk_a64=1 の時だけ (ほかの起動の動きは変えない)。許すのは @ のパスとこれだけ。外から渡す環境変数 (DYLD_*) の差し替えや表示、別の共有キャッシュ、fallback のパス、interpose は
 * 今までどおり許さない (SIP の効いたプラットフォームのバイナリと同じ。全部のプロセスの動きを一度に変えないため)
 * 起動の引数 ydk_dyld_env=1 (小さな環境での確かめ用。ydk_a64=1 の時だけ) では、それも許す: iOS シミュレーターのプログラムは、DYLD_ROOT_PATH が
 * 無いと dyld が始めない
 */
#define YDK_AMFI_DYLD_INPUT_RESTRICT_SEG        (1ULL << 1)
#define YDK_AMFI_DYLD_OUTPUT_ALLOW_AT_PATH      (1ULL << 0)
#define YDK_AMFI_DYLD_OUTPUT_ALLOW_EMBEDDED_VARS (1ULL << 7)
#define YDK_AMFI_DYLD_OUTPUT_ALLOW_ENV_VARS     (0x1eULL) /* パス (bit 1)、別の共有キャッシュ (2)、fallback のパス (3)、表示 (4) */

static uint64_t
ydk_amfi_dyld_policy(struct proc *p, uint64_t in)
{
	if (proc_issetugid(p) || (in & YDK_AMFI_DYLD_INPUT_RESTRICT_SEG)) {
		return 0;
	}
	extern bool ydk_a64_on(void);
	if (!ydk_a64_on()) {
		return YDK_AMFI_DYLD_OUTPUT_ALLOW_AT_PATH;
	}
	return YDK_AMFI_DYLD_OUTPUT_ALLOW_AT_PATH | YDK_AMFI_DYLD_OUTPUT_ALLOW_EMBEDDED_VARS | (ydk_dyld_env() ? YDK_AMFI_DYLD_OUTPUT_ALLOW_ENV_VARS : 0);
}

/*
 * AMFI 102: プロセス (audit token) が軽いコードの要件 (LWCR。起動の制約やピアの要件) を満たすか。libxpc の
 * _amfi_launch_constraint_matches_process が {audit_token (0x20), LWCR の番地, uint32 長さ, 結果の番地, uint32 結果の
 * 大きさ 0x404} を渡す。結果は {uint32 code; char message[0x400]} で、code 0 (AICMR_MATCH) が一致 [読んだ]。
 * 呼んだ側は「戻り値が 0 かつ code が 0」を一致とし、_xpc_token_satisfies_lwcr は「一致 == (code == 0)」でなければ
 * os_crash する。前は ENOTSUP を返して結果を書かず (呼んだ側が 0 で埋めた code が残る)、一致せずに code が 0 という
 * 食い違いで AirPlayXPCHelper (xpc_connection_set_peer_platform_identity_requirement) が 10 秒ごとに落ちた。その
 * 返事を待つ coreaudiod、さらに音を鳴らす設定アシスタントの主のスレッドが止まり、虹色のくるくるになった
 * (install-stage3.md の 7.5)。ほかの代わり (Sandbox) と同じく、ここでも満たすと答える
 */
static int
ydk_amfi_lwcr(user_addr_t arg)
{
	uint64_t a[8];
	if (copyin(arg, a, sizeof(a)) != 0) {
		return EFAULT;
	}
	user_addr_t res = (user_addr_t)a[6];
	uint32_t rsz = (uint32_t)a[7];
	static uint32_t logged;
	if (logged++ < 16) {
		char name[32] = "";
		proc_selfname(name, sizeof(name));
		kprintf("ydk_amfi: %d %s lwcr (call 102) for pid %u: answer match\n", proc_selfpid(), name,
		    (unsigned)(a[2] >> 32));
	}
	if (res != 0 && rsz >= 5) {
		uint8_t r[5] = {0, 0, 0, 0, 0}; /* code 0 (AICMR_MATCH) と、空の message */
		if (copyout(r, res, sizeof(r)) != 0) {
			return EFAULT;
		}
	}
	return 0;
}

/*
 * AMFI call 95: _check_cdhash_in_trustcache (iOS の installd / libmis が
 * /private/var/staged_system_apps/*.app の署名を検証する時に呼ぶ)。
 * 引数 (0x18 バイト): { user_addr_t cdhash; uint32_t len; uint32_t pad; uint64_t out_flags; }
 * out_flags の bit 0 (1) = Static/OS TrustCache に含まれる。
 */
static int
ydk_amfi_cdhash_in_trustcache(user_addr_t arg)
{
	struct {
		uint64_t cdhash;
		uint32_t len;
		uint32_t pad;
		uint64_t flags;
	} req;
	if (arg == 0) {
		return EINVAL;
	}
	if (copyin(arg, &req, sizeof(req)) != 0) {
		return EFAULT;
	}
	if (req.len < 20 || req.len > 64) {
		return EINVAL;
	}
	uint8_t buf[64];
	if (copyin((user_addr_t)req.cdhash, buf, req.len) != 0) {
		return EFAULT;
	}
	req.flags = 1; /* bit 0: in static/OS trust cache */
	static uint32_t tc_logged;
	if (tc_logged++ < 16) {
		char name[32] = "";
		proc_selfname(name, sizeof(name));
		kprintf("ydk_amfi: %d %s cdhash_in_trustcache (call 95) len=%u -> flags=1\n",
		    proc_selfpid(), name, req.len);
	}
	if (copyout(&req, arg, sizeof(req)) != 0) {
		return EFAULT;
	}
	return 0;
}

/*
 * kern.osvariant_status (libsystem_darwin の os_variant_* が起動ごとの覚えとして読む。書くのは launchd だけ) を、iOS の installd にだけ、
 * 「can has debugger」の欄 (2 ビットの欄の 1 番) を「はい」(3) にして見せる。installd は os_variant_allows_internal_security_policies が
 * 真でないと、下の call 96 の答えを見ずに ad-hoc の署名を断る (0xe8008014)。ほかの欄と、ほかのプロセスへの答えは変えない。
 * launchd がまだ書いていない時 (小さな環境) は、ほかの欄を全部「いいえ」(2) とした値にする
 */
extern struct sysctl_oid sysctl__kern_osvariant_status;
static int (*ydk_osvariant_orig)(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req);
static int
ydk_osvariant_status(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
	char name[32] = "";
	proc_selfname(name, sizeof(name));
	if (req->newptr != 0 || strcmp(name, "installd") != 0) {
		return ydk_osvariant_orig(oidp, arg1, arg2, req);
	}
	uint64_t v = *(uint64_t *)arg1;
	v = (v != 0 ? v : 0x70000000faaaaaaaULL) | 3ULL << 2;
	return SYSCTL_OUT(req, &v, sizeof(v));
}

static void
ydk_osvariant_init(void)
{
	extern bool ydk_ios_on(void);
	if (ydk_ios_on()) {
		ydk_osvariant_orig = sysctl__kern_osvariant_status.oid_handler;
		sysctl__kern_osvariant_status.oid_handler = ydk_osvariant_status;
	}
}
STARTUP(SYSCTL, STARTUP_RANK_MIDDLE, ydk_osvariant_init);

/*
 * AMFI call 96: _get_configuration_info (lsd / installd が構成フラグ uint64_t を取る)。
 * installd にだけ 0x2 (どの署名でも許す) を返す: installd は 0x86 のどれかが立っていれば、trust cache にも profile にも無い ad-hoc の署名の
 * アプリを入れる (-[MIDaemonConfiguration codeSigningEnforcementIsDisabled])。中身の封 (CodeResources) は、立っていても確かめる。
 * ほかのプロセスには今までどおり 0
 */
static int
ydk_amfi_get_config_info(user_addr_t arg)
{
	char name[32] = "";
	proc_selfname(name, sizeof(name));
	uint64_t flags = strcmp(name, "installd") == 0 ? 0x2 : 0;
	if (arg == 0) {
		return EINVAL;
	}
	return copyout(&flags, arg, sizeof(flags));
}

static int
ydk_amfi_syscall(struct proc *p, int call, user_addr_t arg)
{
	extern bool ydk_ios_on(void);
	if (call == 90) {
		uint64_t a[2];
		if (copyin(arg, a, sizeof(a)) != 0) {
			return EFAULT;
		}
		uint64_t out = ydk_amfi_dyld_policy(p, a[0]);
		if (a[1] != 0 && copyout(&out, (user_addr_t)a[1], sizeof(out)) != 0) {
			return EFAULT;
		}
		return 0;
	}
	if (ydk_ios_on()) {
		if (call == 95) {
			return ydk_amfi_cdhash_in_trustcache(arg);
		}
		if (call == 96) {
			return ydk_amfi_get_config_info(arg);
		}
	}
	if (call == 102) {
		return ydk_amfi_lwcr(arg);
	}
	ydk_macsc_log("AMFI", call, arg);
	return ENOTSUP;
}

/*
 * 責任者 (responsible process) の問い合わせ。180 / 181 / 182 (libquarantine の responsibility_get_* / _set_*)。tccd は許しを決める前に
 * 必ず 182 で「この audit token のプロセスの責任者は誰か」を聞き、誤りが返ると、entitlement (com.apple.private.tcc.allow) も見ずに全部断る。
 * 代役が ENOTSUP を返していたので、photolibraryd は自分の写真への許しを断られ、「assetsd requires TCCPhotosService access」の例外で落ちては
 * 起き直していた (2026-12-24)。引数と答えは本物の Quarantine.kext (KDK 26 の x86_64) の _hook_policy_syscall を読んで合わせた:
 *   180 {pid, pid の出力, uniqueid の出力, 大きさの入出力, パスの出力}
 *   181 {対象の pid (0 は自分), 責任者の pid}: 0 は xpcproxy だけ、ほかは entitlement (...responsibility.set-arbitrary) が要る
 *   182 {pid, pidversion, audit token の出力, 大きさの入出力, パスの出力, 責任者の identity の欄が 20 個}: tccd は責任者を聞いた後、その
 *       responsibility_get_attribution_for_audittoken で identity も聞く。ここが誤りでも全部断る (ydk_resp_identity)
 * 本物は責任者を cred のラベルに {pid, uniqueid} で持つ。ここでは XNU の p_responsible_pid (fork で親から引き継ぐ) を使う。本物と同じく 5 段まで
 * たどり、記録が無いか、責任者がもう居なければ、そこまでで分かったプロセス (初めは自分) を答える。違うところ: uniqueid を持たないので、責任者が
 * 終わった後に pid が 1 周して使い回されると取り違える。posix_spawn の disclaim (親から引き継がない印) と 183 〜 187 は入れていない
 * (hosted path と hosted team ID は、付ける口が無いのでいつも空)。
 * ydk_a64=1 の時だけ (ほかの起動の動きは変えない)。ydk_a64_resp=0 で前の形
 */
#define YDK_RESP_ARGS 25 /* 182 の引数の欄の数 (0xc8 バイト) */

static bool
ydk_resp_on(void)
{
	extern bool ydk_a64_on(void);
	static int on = -1;
	if (on < 0) {
		int v = 1;
		(void)PE_parse_boot_argn("ydk_a64_resp", &v, sizeof(v));
		on = v != 0 && ydk_a64_on();
	}
	return on != 0;
}

/* p の責任者。参照を持って返す (呼んだ側が proc_rele)。p はもう参照を持っていること */
static struct proc *
ydk_resp_proc(struct proc *p)
{
	struct proc *cur = proc_find(proc_pid(p));
	for (int i = 0; cur != NULL && i < 5; i++) {
		int r = cur->p_responsible_pid;
		if (r <= 0 || r == proc_pid(cur)) {
			break;
		}
		struct proc *next = proc_find(r);
		if (next == NULL) {
			break;
		}
		proc_rele(cur);
		cur = next;
	}
	return cur;
}

/* ほかの利用者のプロセスのことは、特権が無ければ答えない */
static int
ydk_resp_may_ask(struct proc *t)
{
	kauth_cred_t me = kauth_cred_get();
	if (priv_check_cred(me, PRIV_GLOBAL_PROC_INFO, 0) == 0) {
		return 0;
	}
	kauth_cred_t c = kauth_cred_proc_ref(t);
	uid_t uid = kauth_cred_getuid(c);
	kauth_cred_unref(&c);
	return uid == kauth_cred_getuid(me) ? 0 : EPERM;
}

/* 文字列を 0 まで書く。usize は大きさの入出力 (番地か中身が 0 なら頼まれていない)。s が NULL なら大きさ 0 */
static int
ydk_resp_out_str(const char *s, user_addr_t usize, user_addr_t ubuf)
{
	uint64_t cap = 0, len = s != NULL ? strlen(s) + 1 : 0;
	int e = usize != 0 ? copyin(usize, &cap, sizeof(cap)) : 0;
	if (e != 0 || cap == 0) {
		return e;
	}
	if (len > cap) {
		return ENAMETOOLONG;
	}
	if (len != 0 && (e = copyout(s, ubuf, (size_t)len)) != 0) {
		return e;
	}
	return copyout(&len, usize, sizeof(len));
}

static int
ydk_resp_out(const void *v, user_addr_t to, size_t n)
{
	return to != 0 ? copyout(v, to, n) : 0;
}

/*
 * 利用者の GUID。本物と同じく、root と、opendirectoryd がまだ答えられない間は uid から作る決まった形 (FFFFEEEE-DDDD-CCCC-BBBB-AAAA<uid>)。
 * 答えられるかは、root でない cred が localaccounts (gid 61) の一員と答えが返るかで見る
 */
static void
ydk_resp_guid(kauth_cred_t c, uint8_t g[16])
{
	static bool resolver;
	uid_t uid = kauth_cred_getuid(c);
	int member = 0, e = ENOENT;
	if (uid != 0 && !resolver && kauth_cred_ismember_gid(c, 61, &member) == 0 && member) {
		resolver = true;
	}
	if (uid != 0 && resolver) {
		guid_t id;
		for (int i = 0; i < 3 && (e = kauth_cred_uid2guid(uid, &id)) == EWOULDBLOCK; i++) {
		}
		if (e == 0) {
			memcpy(g, &id, 16);
		}
	}
	if (e != 0) {
		static const uint8_t head[12] = {0xff, 0xff, 0xee, 0xee, 0xdd, 0xdd, 0xcc, 0xcc, 0xbb, 0xbb, 0xaa, 0xaa};
		uint32_t be = htonl(uid);
		memcpy(g, head, 12);
		memcpy(g + 12, &be, 4);
	}
}

static void
ydk_resp_sha_str8(SHA256_CTX *h, const char *s)
{
	size_t n = s != NULL ? strlen(s) : 0;
	uint8_t l = (uint8_t)MIN(n, 255);
	SHA256_Update(h, &l, 1);
	SHA256_Update(h, s, l);
}

static void
ydk_resp_sha_str32(SHA256_CTX *h, const char *s)
{
	uint32_t l = s != NULL ? (uint32_t)strlen(s) : 0;
	SHA256_Update(h, &l, 4);
	SHA256_Update(h, s, l);
}

/*
 * 責任者 r の identity: パス (a[3], a[4]) と、182 の a[5] から後ろ。番地が 0 の欄は書かない。欄の並びと persistent ID の作り方は
 * 本物の _hook_policy_syscall、_identity_create_from_executable_vnode、_identity_derive_persistent_id_v0 に合わせた。
 * 本物は identity を責任者を決めた時に作って持つ。ここでは聞かれるたびに、責任者の今の実行ファイルから作る。本物が
 * com.apple.installer.osinstallersetupd の権限から kTCCServiceSystemPolicyAllFiles を除くのは入れていない
 */
static int
ydk_resp_identity(struct proc *r, const uint64_t a[YDK_RESP_ARGS])
{
	extern off_t proc_getexecutableoffset(proc_t p);
	extern void *ydk_ent_serialize(void *dict, const void **bytes, size_t *len);
	extern void osobject_release(void *object);
	const char *team = NULL, *sid = NULL;
	uint64_t off = (uint64_t)proc_getexecutableoffset(r), flags = 0, plat = 0, zero = 0, fileid = 0;
	uint32_t fsid = 0, platform = proc_platform(r), sdk = proc_sdk(r);
	uint8_t has_vnode = 0;
	void *ent = NULL;
	bool wants_ident = false;
	int e = 0;
	for (int i = 5; i < YDK_RESP_ARGS; i++) {
		wants_ident |= a[i] != 0;
	}
	char *path = kalloc_data(MAXPATHLEN, Z_WAITOK | Z_ZERO);
	if (path == NULL) {
		return ENOMEM;
	}
	/* vp の参照を持つ間は、署名の blob の中の文字列 (team、sid) も使える */
	struct vnode *vp = proc_getexecutablevnode(r);
	if (vp != NULL) {
		int n = MAXPATHLEN;
		if (vn_getpath(vp, path, &n) != 0) {
			path[0] = 0;
		}
	}
	const char *spath = path[0] != 0 ? path : NULL;
	e = ydk_resp_out_str(spath, (user_addr_t)a[3], (user_addr_t)a[4]);
	if (e != 0 || !wants_ident) {
		goto out;
	}
	if (vp != NULL) {
		struct vnode_attr va;
		VATTR_INIT(&va);
		VATTR_WANTED(&va, va_fsid);
		VATTR_WANTED(&va, va_fileid);
		if (vnode_getattr(vp, &va, vfs_context_current()) == 0 && VATTR_IS_SUPPORTED(&va, va_fsid) &&
		    VATTR_IS_SUPPORTED(&va, va_fileid)) {
			fsid = va.va_fsid;
			fileid = va.va_fileid;
			has_vnode = 1;
		}
		struct cs_blob *b = csvnode_get_blob(vp, (off_t)off);
		if (b != NULL) {
			team = csblob_get_teamid(b);
			sid = csblob_get_identity(b);
			plat = csblob_get_platform_binary(b) != 0;
			flags = csblob_get_flags(b);
			ent = csblob_entitlements_dictionary_copy(b);
		}
	}
	if (flags == 0) {
		(void)proc_csflags(r, &flags);
	}
	if ((e = ydk_resp_out(&off, (user_addr_t)a[5], 8)) != 0 ||
	    (e = ydk_resp_out_str(team, (user_addr_t)a[6], (user_addr_t)a[7])) != 0 ||
	    (e = ydk_resp_out_str(sid, (user_addr_t)a[8], (user_addr_t)a[9])) != 0) {
		goto out;
	}
	uint8_t guid[16] = {0};
	if (a[10] != 0 || a[16] != 0) {
		kauth_cred_t c = kauth_cred_proc_ref(r);
		ydk_resp_guid(c, guid);
		kauth_cred_unref(&c);
	}
	if ((e = ydk_resp_out(guid, (user_addr_t)a[10], sizeof(guid))) != 0 ||
	    (e = ydk_resp_out(&plat, (user_addr_t)a[11], 8)) != 0) {
		goto out;
	}
	/* 権限: 入りきらなければ、要る大きさを書いて ERANGE (呼んだ側が広げて呼び直す) */
	uint64_t cap = 0;
	if (a[12] != 0 && (e = copyin((user_addr_t)a[12], &cap, sizeof(cap))) != 0) {
		goto out;
	}
	if (cap != 0) {
		const void *bytes = NULL;
		size_t len = 0;
		void *ser = ent != NULL ? ydk_ent_serialize(ent, &bytes, &len) : NULL;
		uint64_t need = ser != NULL ? len : 0;
		if (need > cap) {
			e = ERANGE;
		} else if (need != 0) {
			e = copyout(bytes, (user_addr_t)a[13], len);
		}
		if (ser != NULL) {
			osobject_release(ser);
		}
		int e2 = copyout(&need, (user_addr_t)a[12], sizeof(need));
		if ((e = e2 != 0 ? e2 : e) != 0) {
			goto out;
		}
	}
	if ((e = ydk_resp_out_str(NULL, (user_addr_t)a[14], 0)) != 0 || /* hosted path */
	    (e = ydk_resp_out_str(NULL, (user_addr_t)a[22], 0)) != 0) { /* hosted team ID */
		goto out;
	}
	if (a[16] != 0) {
		SHA256_CTX h;
		uint8_t id[SHA256_DIGEST_LENGTH], plat8 = (uint8_t)plat;
		SHA256_Init(&h);
		SHA256_Update(&h, &zero, 1);
		SHA256_Update(&h, guid, sizeof(guid));
		if (sid != NULL) {
			SHA256_Update(&h, "S", 1);
			ydk_resp_sha_str8(&h, team);
			ydk_resp_sha_str8(&h, sid);
			SHA256_Update(&h, &plat8, 1);
		} else if (spath != NULL) {
			SHA256_Update(&h, "U", 1);
			SHA256_Update(&h, &off, 8);
			ydk_resp_sha_str32(&h, spath);
		} else {
			uint8_t rnd[32];
			read_random(rnd, sizeof(rnd));
			SHA256_Update(&h, "R", 1);
			SHA256_Update(&h, rnd, sizeof(rnd));
		}
		ydk_resp_sha_str32(&h, NULL); /* hosted path */
		SHA256_Final(id, &h);
		if ((e = copyout(id, (user_addr_t)a[16], sizeof(id))) != 0) {
			goto out;
		}
	}
	if ((e = ydk_resp_out(&platform, (user_addr_t)a[17], 4)) == 0 && (e = ydk_resp_out(&sdk, (user_addr_t)a[18], 4)) == 0 &&
	    (e = ydk_resp_out(&flags, (user_addr_t)a[19], 8)) == 0 && (e = ydk_resp_out(&fsid, (user_addr_t)a[20], 4)) == 0 &&
	    (e = ydk_resp_out(&fileid, (user_addr_t)a[21], 8)) == 0) {
		e = ydk_resp_out(&has_vnode, (user_addr_t)a[24], 1);
	}
out:
	if (ent != NULL) {
		osobject_release(ent);
	}
	if (vp != NULL) {
		vnode_put(vp);
	}
	kfree_data(path, MAXPATHLEN);
	return e;
}
static int
ydk_resp_get(int call, user_addr_t arg)
{
	uint64_t a[YDK_RESP_ARGS] = {0};
	int e = copyin(arg, a, call == 182 ? sizeof(a) : 5 * sizeof(a[0]));
	if (e != 0) {
		return e;
	}
	if ((uint64_t)(int64_t)(int)a[0] != a[0]) {
		return ESRCH;
	}
	struct proc *t = proc_find((int)a[0]);
	if (t == NULL) {
		return ESRCH;
	}
	struct proc *r = NULL;
	if (call == 182 && (uint64_t)(int64_t)proc_pidversion(t) != a[1]) {
		e = ESRCH;
	} else if ((e = ydk_resp_may_ask(t)) == 0 && (r = ydk_resp_proc(t)) == NULL) {
		e = ESRCH;
	}
	if (e == 0 && call == 180) {
		uint64_t pid = (uint64_t)proc_pid(r), uid = proc_uniqueid(r);
		e = copyout(&pid, (user_addr_t)a[1], sizeof(pid));
		if (e == 0) {
			e = copyout(&uid, (user_addr_t)a[2], sizeof(uid));
		}
	} else if (e == 0 && a[2] != 0) {
		audit_token_t tok;
		mach_msg_type_number_t n = TASK_AUDIT_TOKEN_COUNT;
		if (task_info(proc_task(r), TASK_AUDIT_TOKEN, (task_info_t)&tok, &n) != KERN_SUCCESS) {
			e = ESRCH;
		} else {
			e = copyout(&tok, (user_addr_t)a[2], sizeof(tok));
		}
	}
	if (e == 0) {
		e = ydk_resp_identity(r, a);
	}
	if (r != NULL) {
		proc_rele(r);
	}
	proc_rele(t);
	return e;
}

static int
ydk_resp_set(user_addr_t arg)
{
	extern const char *proc_best_name(struct proc *p);
	uint64_t a[2];
	int e = copyin(arg, a, sizeof(a));
	if (e != 0) {
		return e;
	}
	struct proc *me = current_proc();
	if (a[0] == 0 ? strcmp(proc_best_name(me), "xpcproxy") != 0 :
	    !IOCurrentTaskHasEntitlement("com.apple.private.responsibility.set-arbitrary")) {
		return EPERM;
	}
	struct proc *t = proc_find(a[0] == 0 ? proc_pid(me) : (int)a[0]);
	struct proc *r = proc_find((int)a[1]);
	if (t != NULL && r != NULL) {
		proc_set_responsible_pid(t, proc_pid(r));
	} else {
		e = ESRCH;
	}
	if (r != NULL) {
		proc_rele(r);
	}
	if (t != NULL) {
		proc_rele(t);
	}
	return e;
}

static int
ydk_qtn_syscall(struct proc *p, int call, user_addr_t arg)
{
	(void)p;
	if (call >= 180 && call <= 182 && ydk_resp_on()) {
		return call == 181 ? ydk_resp_set(arg) : ydk_resp_get(call, arg);
	}
	/*
	 * 87 (libquarantine の quarantine_setprocinfo): ENOATTR では cfprefsd が終わった。
	 * 84: iconservicesagent が起動の初めに呼び、ENOTSUP だと exit(1) を繰り返した (RecoveryOS Agent が
	 * ISIconManager の初期化で iconservicesagent の返事を待ち続け、GUI が先へ進まなかった)。中身は未確認。
	 * どちらも成功を返し、引数を記録して形を調べる
	 */
	if (call == 87 || call == 84) {
		ydk_macsc_log("Quarantine", call, arg);
		return 0;
	}
	/*
	 * 80 / 82 / 88 (quarantine_getinfo_path / _fd / _mount_point): ファイルかマウントの隔離の情報を取る。どれにも
	 * 「隔離されていない」(ENOATTR) と答え、何も書かない。本物の Quarantine.kext (KDK 26 の x86_64 の
	 * _quarantine_getinfo) は、属性 com.apple.quarantine が無い時と読めない時 (EPERM、EACCES、EINVAL、ENOTSUP、
	 * EOPNOTSUPP) に ENOATTR を返し、libquarantine (qtn_file_init_with_fd など) は ENOATTR だけを「隔離されて
	 * いない」(-1) と読む。前の ENOTSUP は誤りの 45 のまま呼んだ側に渡り、Finder で dmg を開く DiskImageMounter が
	 * 82 の後に dmg を付けずに誤りの窓を出して終わった (ターミナルの hdiutil attach は通っていた)。
	 * 属性があっても隔離されていないと答えるのは、印を付ける 81 / 83 / 89 を入れていないのと揃えるため: 隔離の
	 * 印が無ければ、落とした物が Gatekeeper と XProtect (ここでは xprotectd が起動のたびに exit 1) の確かめに
	 * 回らない。decisions-2026-12-04.md の「dmg が開けない」
	 */
	if (call == 80 || call == 82 || call == 88) {
		return ENOATTR;
	}
	ydk_macsc_log("Quarantine", call, arg);
	return ENOTSUP;
}

static struct mac_policy_ops ydk_amfi_ops = {
	.mpo_policy_syscall = ydk_amfi_syscall,
};
static struct mac_policy_ops ydk_qtn_ops = {
	.mpo_policy_syscall = ydk_qtn_syscall,
};
static struct mac_policy_conf ydk_amfi_conf = {
	.mpc_name = "AMFI",
	.mpc_fullname = "yadokari-xnu stand-in for AppleMobileFileIntegrity (syscalls only)",
	.mpc_ops = &ydk_amfi_ops,
};
static struct mac_policy_conf ydk_qtn_conf = {
	.mpc_name = "Quarantine",
	.mpc_fullname = "yadokari-xnu stand-in for Quarantine (syscalls only)",
	.mpc_ops = &ydk_qtn_ops,
};
static mac_policy_handle_t ydk_amfi_handle, ydk_qtn_handle;

/*
 * security.mac.sandbox.sentinel (本物では Sandbox の kext が起動ごとに作る文字列)。Security.framework がキーチェーンの
 * ファイルを作るときに引き、無いと作ったファイルを消して「キーチェーンが無い」で失敗する (security create-keychain、
 * systemkeychain、recoveryosd の SecKeychainLogin)。ここでは決まった値にする。
 * 代役の Sandbox の時だけ登録する (CTLFLAG_NOAUTO で自動の登録を外し、下の ydk_sbx_sysctl_init で登録する)。本物の
 * Sandbox.kext も同じ名前の node (security.mac.sandbox) と sentinel を登録し、sysctl は名前のぶつかりを断らずに後ろに
 * 足すので、名前で引くと先にある代役の値が返っていた。Foundation の安全な保存は sentinel で書類の隣の一時ファイルの名前
 * (書類.sb-<sentinel>-XXXXXX) を作り、本物の Sandbox.kext は自分の sentinel が付いた名前だけを書類の extension で許すので、
 * Sandbox の中のアプリ (テキストエディットなど) が起動のボリューム以外に保存できなかった (todo の sbxsave)
 */
SYSCTL_DECL(_security_mac);
SYSCTL_NODE(_security_mac, OID_AUTO, sandbox, CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_NOAUTO, 0,
    "yadokari-xnu stand-in for Sandbox");
static char ydk_sbx_sentinel[] = ".sb-59444b30";
SYSCTL_STRING(_security_mac_sandbox, OID_AUTO, sentinel, CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_NOAUTO, ydk_sbx_sentinel, 0,
    "");

static void
ydk_sbx_sysctl_init(void)
{
	if (ydk_real_sandbox()) {
		kprintf("ydk_sbx: 本物の Sandbox のモード。security.mac.sandbox は本物の Sandbox.kext に任せる\n");
		return;
	}
	sysctl_register_oid_early(&sysctl__security_mac_sandbox);
	sysctl_register_oid_early(&sysctl__security_mac_sandbox_sentinel);
}
/* NOAUTO の sysctl は SYSCTL の段の MIDDLE で登録する決まり (bsd/sys/sysctl.h)。自動の登録 (FIRST と SECOND) の後 */
STARTUP(SYSCTL, STARTUP_RANK_MIDDLE, ydk_sbx_sysctl_init);

/*
 * Mach のメッセージの絞り込み (本物では Sandbox の kext が登録する)。登録が無いと mach_port_is_connection_for_service が
 * KERN_NOT_SUPPORTED を返し、libxpc の listener が新しい接続を全部「Bogus check-in」として捨てる (runningboardd、
 * cfprefsd、trustd。WindowServer は runningboardd との握手を繰り返して初期化を終えなかった)。
 * サービスのポートにラベルを付けないので、接続の確かめは「調べるものが無い」で通り、絞り込みも効かない。
 */
static boolean_t
ydk_filter_fetch_policy(struct task *task, void *portlabel, mach_msg_id_t msgid, mach_msg_filter_id *fpid)
{
	(void)task, (void)portlabel, (void)msgid;
	*fpid = 0;
	return TRUE;
}

static kern_return_t
ydk_filter_alloc_sblabel(mach_service_port_info_t info, void **sblabel)
{
	(void)info;
	*sblabel = NULL;
	return KERN_SUCCESS;
}

static void
ydk_filter_sblabel_noop(void *sblabel)
{
	(void)sblabel;
}

static void *
ydk_filter_derive_sblabel(void *service_port_sblabel, boolean_t *send_side_filtering)
{
	(void)service_port_sblabel;
	*send_side_filtering = FALSE;
	return NULL;
}

static kern_return_t
ydk_filter_conn_policy(void *service_port_sblabel, void *connection_port_sblabel, uint64_t *fpid)
{
	(void)service_port_sblabel, (void)connection_port_sblabel;
	*fpid = 0;
	return KERN_SUCCESS;
}

static const struct mach_msg_filter_callbacks ydk_filter_callbacks = {
	.version = MACH_MSG_FILTER_CALLBACKS_VERSION_1,
	.fetch_filter_policy = ydk_filter_fetch_policy,
	.alloc_service_port_sblabel = ydk_filter_alloc_sblabel,
	.dealloc_service_port_sblabel = ydk_filter_sblabel_noop,
	.derive_sblabel_from_service_port = ydk_filter_derive_sblabel,
	.get_connection_port_filter_policy = ydk_filter_conn_policy,
	.retain_sblabel = ydk_filter_sblabel_noop,
};

static void
ydk_macf_init(void)
{
	/*
	 * 本物の Sandbox のモード (ydk_realsbx=1。本物の AMFI が要る) では、本物の Sandbox.kext が "Sandbox" の方針と Mach の
	 * メッセージの見張りを登録する (見張りの 2 回目の登録は KERN_FAILURE で断られる)。代役のどちらも登録しない
	 */
	int realsbx = ydk_real_sandbox();
	int e;
	if (!realsbx) {
		/* mach_msg_filter_callbacks は SECURITY_READ_ONLY_LATE なので、lockdown の前 (EARLY_BOOT) に登録する */
		kern_return_t kr = mach_msg_filter_register_callback(&ydk_filter_callbacks);
		if (kr != KERN_SUCCESS) {
			kprintf("ydk_sbx: mach_msg_filter_register_callback failed: %d\n", kr);
		}
	}
	/*
	 * 特権の許し (ydk_priv_grant) は Sandbox の役 (本物の Sandbox.kext が mpo_priv_check と mpo_priv_grant を持つ)。本物の
	 * Sandbox のモードでは代役の許しを外す (ydk_realsbx_priv=1 で残す。比べるため)
	 */
	if (realsbx) {
		int keep = 0;
		if (!(PE_parse_boot_argn("ydk_realsbx_priv", &keep, sizeof(keep)) && keep != 0)) {
			ydk_macf_ops.mpo_priv_grant = NULL;
			kprintf("ydk_cs: 本物の Sandbox のモード。代役の特権の許しは外す (ydk_realsbx_priv=1 で残す)\n");
		}
		/*
		 * プロセスの終わりの 1 行 (ydk_exit) は代役の Sandbox の口が出していた。本物の Sandbox のモードでも落ち方を
		 * 見られるように ydk_cs に付ける (代役の表の片付けは空振りする)
		 */
		ydk_macf_ops.mpo_proc_notify_exit = ydk_sbx_proc_exit;
	}
	e = mac_policy_register(&ydk_macf_conf, &ydk_macf_handle, NULL);
	if (e != 0) {
		kprintf("ydk_cs: mac_policy_register failed: %d\n", e);
	}
	if (!realsbx) {
		extern bool ydk_ios_on(void);
		if (ydk_ios_on()) {
			ydk_sbx_ops.mpo_vnode_check_open = ydk_ios_vnode_check_open;
		}
		e = mac_policy_register(&ydk_sbx_conf, &ydk_sbx_handle, NULL);
		if (e != 0) {
			kprintf("ydk_sbx: mac_policy_register failed: %d\n", e);
		}
	} else {
		kprintf("ydk_sbx: 本物の Sandbox のモード (ydk_realsbx=1)。代役の Sandbox の方針と Mach の見張りは登録しない\n");
	}
	/* 本物の AMFI のモードでは本物の kext が "AMFI" を登録する (同じ名前の 2 つ目は EEXIST で断られる) */
	if (!ydk_real_amfi()) {
		e = mac_policy_register(&ydk_amfi_conf, &ydk_amfi_handle, NULL);
		if (e != 0) {
			kprintf("ydk_amfi: mac_policy_register failed: %d\n", e);
		}
	} else {
		kprintf("ydk_amfi: 本物の AMFI のモード (ydk_realamfi=1)。代役の AMFI の方針と表は登録しない\n");
	}
	/*
	 * 本物の Sandbox は本物の Quarantine.kext が起動の時に sandbox_set_responsibility_functions で渡す関数の表を使う
	 * (渡されないと、ファイルを作るたびの hook_vnode_notify_create が番地 0 を呼んで落ちた)。本物の Sandbox のモードでは
	 * 本物の Quarantine も入れるので、代役の "Quarantine" は登録しない (同じ名前の 2 つ目は EEXIST)
	 */
	if (!realsbx) {
		e = mac_policy_register(&ydk_qtn_conf, &ydk_qtn_handle, NULL);
		if (e != 0) {
			kprintf("ydk_qtn: mac_policy_register failed: %d\n", e);
		}
	} else {
		kprintf("ydk_qtn: 本物の Sandbox のモード。本物の Quarantine を使い、代役の Quarantine は登録しない\n");
	}
}
STARTUP(EARLY_BOOT, STARTUP_RANK_MIDDLE, ydk_macf_init);

/*
 * macOS 27 のカーネルで増えた KPI。27 の EndpointSecurity.kext (x86_64) が呼ぶ。cdhash と、その長さを返す。
 * このカーネルの cdhash はいつも CS_CDHASH_LEN (20 バイト。長い hash は切り詰めてある)。kext への公開は tools/wsl/mkkexts.py
 */
extern const uint8_t *csblob_get_cdhash(struct cs_blob *csblob);
const uint8_t *csblob_get_cdhash_with_length(struct cs_blob *csblob, uint8_t *len);
const uint8_t *
csblob_get_cdhash_with_length(struct cs_blob *csblob, uint8_t *len)
{
	const uint8_t *h = csblob_get_cdhash(csblob);
	if (len != NULL) {
		*len = h != NULL ? 20 : 0;
	}
	return h;
}