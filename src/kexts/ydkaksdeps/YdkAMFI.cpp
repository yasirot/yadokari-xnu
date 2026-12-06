/*
 * SPDX-License-Identifier: MIT
 *
 * yadokari-xnu の AMFI の代わりの library kext (com.apple.driver.AppleMobileFileIntegrity の名前と版)。
 *
 * 本物の AMFI の kext は読み込まない (arch 層 src/xnu-arch/amfi_ydk.c が MAC の policy として代わりをする)。
 * KDK の出来合いの kext のうち、x86_64 でこの bundle に依存して記号を引くもの:
 * - AppleKeyStore.kext: AppleMobileFileIntegrity::AMFIEntitlementGetBool (static。呼んだプロセスの cred で、その
 *   プロセスが bool の権限を持つかを問う。0 が成功で、*value が答え)。XNU の IOCurrentTaskHasEntitlement で答える
 *   (arch 層の entitlements_ydk.cpp が署名の権限の辞書で答える)。AppleKeyStore は proc_self の cred を渡すので、
 *   今のタスクに問うのと同じ
 * - IOAcceleratorFamily2.kext (Metal の段 0。internal/design/metal-stage0.md): AppleMobileFileIntegrity の metaClass と
 *   AppleMobileFileIntegrity::copyEntitlements(proc*)。IOAccelShared2::copyEntitlements は、名前
 *   "AppleMobileFileIntegrity" のサービスを最大 10 秒待って見つけ (waitForMatchingService)、metaClass で型を確かめ、
 *   その実体の copyEntitlements(proc) を呼ぶ (実体のメソッド。KDK の 26 の逆アセンブルで確かめた)。だから
 *   IOService の子のクラスにして、実体を IOResources の上に出す (Info.plist の personality)。実体を出すのは
 *   起動の引数 ydk_gpu=1 (Metal の門) の時だけ。門が無い起動は前と同じく、AMFI の名前のサービスを出さない
 *   (ほかのものが見つけて振る舞いを変えないように)。辞書は XNU の IOUserClient::copyClientEntitlements (arch 層が
 *   AMFI の口に渡した権限の辞書) で答える。proc から task を引く proc_task は Private の KPI で引けないので、
 *   渡された proc が今のプロセスの時だけ答え、ほかは NULL (権限なし) にする
 */
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOLib.h>
#include <kern/task.h>
#include <sys/errno.h>
#include <sys/proc.h>

struct ucred;
/* 本物は Private の KPI (config/Private.exports)。ここでは com.apple.kpi.libkern に載せてある (tools/wsl/mkkexts.py)。C の名前 */
extern "C" bool IOCurrentTaskHasEntitlement(const char *entitlement);
/* com.apple.kpi.bsd に載っている (config/BSDKernel.exports) が、公開の見出しには宣言が無い */
extern "C" proc_t current_proc(void);

class AppleMobileFileIntegrity : public IOService {
	OSDeclareDefaultStructors(AppleMobileFileIntegrity);
public:
	static int AMFIEntitlementGetBool(struct ucred *cred, const char *entitlement, bool *value);
	OSDictionary *copyEntitlements(proc_t p);
	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(AppleMobileFileIntegrity, IOService);

int
AppleMobileFileIntegrity::AMFIEntitlementGetBool(struct ucred *cred, const char *entitlement, bool *value)
{
	(void)cred;
	if (entitlement == NULL || value == NULL) {
		return EINVAL;
	}
	*value = IOCurrentTaskHasEntitlement(entitlement);
	return 0;
}

OSDictionary *
AppleMobileFileIntegrity::copyEntitlements(proc_t p)
{
	if (p == NULL || p != current_proc()) {
		static bool logged;
		if (!logged) {
			logged = true;
			IOLog("YdkAMFI: copyEntitlements for another process (pid %d): answered none\n", p ? proc_pid(p) : -1);
		}
		return NULL;
	}
	return IOUserClient::copyClientEntitlements(current_task());
}

bool
AppleMobileFileIntegrity::start(IOService *provider)
{
	int gpu = 0;
	if (!PE_parse_boot_argn("ydk_gpu", &gpu, sizeof(gpu)) || gpu == 0) {
		return false; /* Metal の門が無い起動ではサービスを出さない */
	}
	if (!IOService::start(provider)) {
		return false;
	}
	registerService();
	IOLog("YdkAMFI: published the AppleMobileFileIntegrity service (ydk_gpu=%d)\n", gpu);
	return true;
}
