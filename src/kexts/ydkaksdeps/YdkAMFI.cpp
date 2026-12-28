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
 * - iOS の libmis (起動の引数 ydk_ios=1 の時だけ): installd がシステムアプリを確かめる時の TrustCacheOnly の指定で、この
 *   サービスを IOServiceOpen (type 0) し、selector 6 (scalar 1 個 = 1、struct = cdhash 20 バイト) で trust cache を引く。
 *   0 が「ある」、kIOReturnNotFound が「無い」(libmis は 0xe8008027 にする)。開けないと 0xe8008001 になり、全部のアプリの
 *   インストールが失敗していた。trust cache は読み込んでいないので、AMFI call 95 (macf_ydk.c) と同じく、いつも「ある」と答える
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
	IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type,
	    OSDictionary *properties, IOUserClient **handler) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(AppleMobileFileIntegrity, IOService);

/* iOS の libmis の trust cache の問い (ydk_ios=1 の時だけ。上の説明) */
class YdkAMFIUserClient : public IOUserClient {
	OSDeclareDefaultStructors(YdkAMFIUserClient);
public:
	IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args,
	    IOExternalMethodDispatch *dispatch, OSObject *target, void *reference) APPLE_KEXT_OVERRIDE;
	IOReturn clientClose(void) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(YdkAMFIUserClient, IOUserClient);

IOReturn
YdkAMFIUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments *args,
    IOExternalMethodDispatch *dispatch, OSObject *target, void *reference)
{
	(void)dispatch;
	(void)target;
	(void)reference;
	if (selector != 6) {
		IOLog("YdkAMFI: user client selector %u is not supported\n", selector);
		return kIOReturnUnsupported;
	}
	if (args == NULL || args->scalarInputCount != 1 || args->structureInput == NULL || args->structureInputSize != 20) {
		return kIOReturnBadArgument;
	}
	static SInt32 logged;
	if (logged < 16 && OSIncrementAtomic(&logged) < 16) {
		const uint8_t *h = (const uint8_t *)args->structureInput;
		char name[32] = "";
		proc_selfname(name, sizeof(name));
		IOLog("YdkAMFI: %s cdhash %02x%02x%02x%02x... in trust cache (selector 6) -> yes\n", name, h[0], h[1], h[2], h[3]);
	}
	return kIOReturnSuccess;
}

IOReturn
YdkAMFIUserClient::clientClose(void)
{
	terminate();
	return kIOReturnSuccess;
}

IOReturn
AppleMobileFileIntegrity::newUserClient(task_t owningTask, void *securityID, UInt32 type,
    OSDictionary *properties, IOUserClient **handler)
{
	int ios = 0;
	if (!PE_parse_boot_argn("ydk_ios", &ios, sizeof(ios)) || ios == 0 || type != 0) {
		return IOService::newUserClient(owningTask, securityID, type, properties, handler);
	}
	YdkAMFIUserClient *uc = OSTypeAlloc(YdkAMFIUserClient);
	if (uc == NULL) {
		return kIOReturnNoMemory;
	}
	if (!uc->initWithTask(owningTask, securityID, type)) {
		uc->release();
		return kIOReturnError;
	}
	if (!uc->attach(this)) {
		uc->release();
		return kIOReturnError;
	}
	if (!uc->start(this)) {
		uc->detach(this);
		uc->release();
		return kIOReturnError;
	}
	*handler = uc;
	return kIOReturnSuccess;
}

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
