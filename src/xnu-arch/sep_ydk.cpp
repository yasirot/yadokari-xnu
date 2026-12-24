/*
 * SPDX-License-Identifier: MIT
 *
 * yadokari-xnu の arch 層: seputil (macOS 27 の com.apple.prngseedd) が頼む「カーネルの乱数に種を足す」仕事の口。
 *
 * seputil --daemonize-reseed は、(1) IODeviceTree:/arm-io/sep があるか、(2) AppleSEPManager を開けるか、を見てから、
 * (3) その user client の selector 94 (入力なし、scalar の出力 1 つ。0 以外なら成功) を呼ぶ。Secure Enclave が無いと (1) で
 * "No SEP present on this device" と言って終わり、launchd に頼まれた定期の仕事が済まないので約 10 秒ごとに起こされ続ける。
 *
 * ここの口は (3) だけを本当にする: CPU の rdrand の 64 バイトを write_random でカーネルの乱数 (cckprng) に足す。ほかの selector は
 * 全部断る。鍵も機器の証明も持たない。Secure Enclave があると言うのは seputil だけに対してで、(1) と (2) はほかのプロセスには今までどおり
 * 「無い」と答える (libMobileGestalt なども同じ 2 つを見る。あると答えると、Touch ID や keybag の部品が動き出しうる)。
 * seputil でも、乱数の仕事の引数 (--daemonize-reseed か --reseed-xnu-prng) が無い時は「無い」と答える: launchd は起動の初めにも seputil を
 * 別の仕事で 1 回走らせ、あると答えると先へ進んで失敗し (exit 5)、起動が panic で止まる (2026-12-24)。
 * クラスの名前が YdkSEPManager なのは、KDK の AppleSEPManager.kext が library として載っていて、同じ名前のクラスを持つため。
 *
 * 呼ぶのはパッチ 0066 (IOUserClient.cpp)。arm64 のプロセスだけ。起動の引数 ydk_a64_sep=0 で切る
 */
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <pexpert/pexpert.h>

extern "C" {
bool ydk_a64_self(void);
struct proc *current_proc(void);
void proc_selfname(char *buf, int size);
int csproc_get_platform_binary(struct proc *p);
int write_random(void *buffer, u_int numbytes);
bool ydk_proc_has_arg(const char *arg); /* a64k_sysctl_ydk.c */
/* パッチ 0066 が呼ぶ。IOUserClient.cpp の extern "C" の中で宣言されるので C の名前になる */
IORegistryEntry *ydk_sep_from_path(const char *path);
void ydk_sep_matching(OSDictionary *dict);
}

static bool
sep_wanted(void)
{
	static int on = -1;
	if (on < 0) {
		int v = 1;
		(void)PE_parse_boot_argn("ydk_a64_sep", &v, sizeof(v));
		on = v != 0;
	}
	if (!on || !ydk_a64_self()) {
		return false;
	}
	char name[32] = "";
	proc_selfname(name, sizeof(name));
	return strcmp(name, "seputil") == 0 && csproc_get_platform_binary(current_proc()) != 0 &&
	    (ydk_proc_has_arg("--daemonize-reseed") || ydk_proc_has_arg("--reseed-xnu-prng"));
}

class YdkSEPUserClient : public IOUserClient
{
	OSDeclareDefaultStructors(YdkSEPUserClient);

public:
	virtual IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args,
	    IOExternalMethodDispatch *dispatch, OSObject *target, void *reference) APPLE_KEXT_OVERRIDE;
	virtual IOReturn clientClose(void) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(YdkSEPUserClient, IOUserClient);

IOReturn
YdkSEPUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments *args,
    IOExternalMethodDispatch *dispatch, OSObject *target, void *reference)
{
	(void)dispatch;
	(void)target;
	(void)reference;
	if (selector != 94) {
		IOLog("ydk_sep: selector %u は無い\n", selector);
		return kIOReturnUnsupported;
	}
	if (args == NULL || args->scalarOutput == NULL || args->scalarOutputCount < 1) {
		return kIOReturnBadArgument;
	}
	uint64_t seed[8];
	for (unsigned i = 0; i < 8; i++) {
		unsigned char ok = 0;
		for (int t = 0; t < 1000 && !ok; t++) {
			__asm__ volatile ("rdrand %0; setc %1" : "=r"(seed[i]), "=qm"(ok));
		}
		if (!ok) {
			return kIOReturnNotReady;
		}
	}
	(void)write_random(seed, sizeof(seed));
	memset_s(seed, sizeof(seed), 0, sizeof(seed));
	args->scalarOutput[0] = 1;
	args->scalarOutputCount = 1;
	static bool said;
	if (!said) {
		said = true;
		IOLog("ydk_sep: seputil に頼まれて、カーネルの乱数に種を足した (この後は記録しない)\n");
	}
	return kIOReturnSuccess;
}

IOReturn
YdkSEPUserClient::clientClose(void)
{
	terminate();
	return kIOReturnSuccess;
}

class YdkSEPManager : public IOService
{
	OSDeclareDefaultStructors(YdkSEPManager);

public:
	virtual IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type,
	    OSDictionary *properties, IOUserClient **handler) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(YdkSEPManager, IOService);

IOReturn
YdkSEPManager::newUserClient(task_t owningTask, void *securityID, UInt32 type,
    OSDictionary *properties, IOUserClient **handler)
{
	(void)properties;
	if (!sep_wanted() || IOUserClient::clientHasPrivilege(securityID, kIOClientPrivilegeAdministrator) != kIOReturnSuccess) {
		return kIOReturnNotPrivileged;
	}
	YdkSEPUserClient *uc = OSTypeAlloc(YdkSEPUserClient);
	if (uc == NULL) {
		return kIOReturnNoMemory;
	}
	if (!uc->initWithTask(owningTask, securityID, type) || !uc->attach(this) || !uc->start(this)) {
		uc->release();
		return kIOReturnError;
	}
	*handler = uc;
	return kIOReturnSuccess;
}

/* 1 つだけ作る (初めて seputil が来た時。居続ける) */
static YdkSEPManager *
sep_nub(void)
{
	static YdkSEPManager *volatile the;
	if (the != NULL) {
		return the;
	}
	YdkSEPManager *m = OSTypeAlloc(YdkSEPManager);
	if (m == NULL) {
		return NULL;
	}
	if (!m->init() || !m->attach(IOService::getPlatform())) {
		m->release();
		return NULL;
	}
	if (!OSCompareAndSwapPtr(NULL, m, (void *volatile *)&the)) {
		m->detach(IOService::getPlatform()); /* ほかの seputil が先に作った */
		m->release();
		return the;
	}
	m->setProperty("IOUserClientClass", "YdkSEPUserClient");
	m->registerService();
	return m;
}

/* path の引きが外れた時に聞かれる。答えは 1 つ retain したもの (IORegistryEntry::fromPath と同じ) か NULL */
IORegistryEntry *
ydk_sep_from_path(const char *path)
{
	if (path == NULL || strcmp(path, "IODeviceTree:/arm-io/sep") != 0 || !sep_wanted()) {
		return NULL;
	}
	IORegistryEntry *e = sep_nub();
	if (e != NULL) {
		e->retain();
	}
	return e;
}

/* 通知の matching の IOProviderClass が AppleSEPManager なら、ここの窓口に替える */
void
ydk_sep_matching(OSDictionary *dict)
{
	OSString *c = OSDynamicCast(OSString, dict->getObject(gIOProviderClassKey));
	if (c == NULL || !c->isEqualTo("AppleSEPManager") || !sep_wanted() || sep_nub() == NULL) {
		return;
	}
	OSString *n = OSString::withCString("YdkSEPManager");
	if (n != NULL) {
		dict->setObject(gIOProviderClassKey, n);
		n->release();
	}
}