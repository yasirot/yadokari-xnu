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
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <pexpert/pexpert.h>

extern "C" {
bool ydk_a64_self(void);
bool ydk_ios_on(void);
struct proc *current_proc(void);
void proc_selfname(char *buf, int size);
int csproc_get_platform_binary(struct proc *p);
int write_random(void *buffer, u_int numbytes);
bool ydk_proc_has_arg(const char *arg); /* a64k_sysctl_ydk.c */
/* パッチ 0066 が呼ぶ。IOUserClient.cpp の extern "C" の中で宣言されるので C の名前になる */
IORegistryEntry *ydk_sep_from_path(const char *path);
void ydk_sep_matching(OSDictionary *dict);
/* パッチ 0073 が呼ぶ (IOTaskRegistryCompatibilityMatching / callExternalMethod)。ydk_ios=1 のときだけ動く */
void ydk_ios_matching(OSDictionary *dict);
IOReturn ydk_ios_external_method(IOUserClient *uc, uint32_t selector, IOExternalMethodArguments *args, IOReturn ret);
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

/* ydk_ios=1: ReimsGraphics の display 0 (IOMobileFramebuffer) を内蔵画面 (external なし) に切り替える */
static void
ydk_ios_fix_display_internal(void)
{
	static int done;
	if (__atomic_load_n(&done, __ATOMIC_ACQUIRE) != 0) {
		return;
	}
	OSDictionary *m = IOService::serviceMatching("IOMobileFramebuffer");
	if (m == NULL) {
		return;
	}
	OSIterator *it = IOService::getMatchingServices(m);
	m->release();
	if (it == NULL) {
		return;
	}
	int fixed = 0;
	while (IOService *svc = OSDynamicCast(IOService, it->getNextObject())) {
		const char *cls = svc->getMetaClass()->getClassName();
		if (svc->getProperty("external") != NULL) {
			svc->removeProperty("external");
			fixed++;
			IOLog("ydk_ios: removed external from %s (%s)\n", svc->getName(), cls);
		}
		IORegistryEntry *prov = svc->getParentEntry(gIOServicePlane);
		if (prov != NULL && prov->getProperty("external") != NULL) {
			prov->removeProperty("external");
			fixed++;
			IOLog("ydk_ios: removed external from provider %s\n", prov->getName());
		}
		const IORegistryPlane *dtp = IORegistryEntry::getPlane("IODeviceTree");
		IORegistryEntry *dt = dtp != NULL ? svc->getParentEntry(dtp) : NULL;
		if (dt != NULL && dt->getProperty("external") != NULL) {
			dt->removeProperty("external");
			fixed++;
			IOLog("ydk_ios: removed external from DT %s\n", dt->getName());
		}
	}
	it->release();
	if (fixed > 0 && __atomic_exchange_n(&done, 1, __ATOMIC_RELEASE) == 0) {
		IOLog("ydk_ios: marked %d IOMobileFramebuffer display(s) as internal (removed external property)\n", fixed);
	}
}

/* ydk_ios=1: iOS のフレームワークが探すサービス名を macOS kext のクラス名へ読み替える */
void
ydk_ios_matching(OSDictionary *dict)
{
	if (!ydk_ios_on() || dict == NULL) {
		return;
	}
	OSString *c = OSDynamicCast(OSString, dict->getObject(gIOProviderClassKey));
	OSString *nm = OSDynamicCast(OSString, dict->getObject(gIONameMatchKey));
	if (c != NULL && c->isEqualTo("IOMobileFramebuffer")) {
		ydk_ios_fix_display_internal();
	}
	if ((c != NULL && c->isEqualTo("IOCoreSurfaceRoot")) ||
	    (nm != NULL && nm->isEqualTo("IOCoreSurfaceRoot"))) {
		if (nm != NULL && nm->isEqualTo("IOCoreSurfaceRoot")) {
			dict->removeObject(gIONameMatchKey);
		}
		OSString *n = OSString::withCString("IOSurfaceRoot");
		if (n != NULL) {
			dict->setObject(gIOProviderClassKey, n);
			n->release();
		}
		static int logged;
		if (__atomic_add_fetch(&logged, 1, __ATOMIC_RELAXED) <= 10) {
			char name[32] = "";
			proc_selfname(name, sizeof(name));
			IOLog("ydk_ios: matching IOCoreSurfaceRoot -> IOSurfaceRoot (%s)\n", name);
		}
		return;
	}
	if (c != NULL && (c->isEqualTo("IOAcceleratorES") || c->isEqualTo("AGXAccelerator"))) {
		char orig[32] = "";
		if (c->getCStringNoCopy() != NULL) {
			strlcpy(orig, c->getCStringNoCopy(), sizeof(orig));
		}
		OSString *n = OSString::withCString("RgfxAccelerator");
		if (n != NULL) {
			dict->setObject(gIOProviderClassKey, n);
			n->release();
		}
		static int acc_logged;
		if (__atomic_add_fetch(&acc_logged, 1, __ATOMIC_RELAXED) <= 20) {
			char name[32] = "";
			proc_selfname(name, sizeof(name));
			IOLog("ydk_ios: matching %s -> RgfxAccelerator (%s)\n", orig, name);
		}
		return;
	}
	/* backboardd / SpringBoard / PreBoard の IOKit matching (ゲームコントローラ以外) を少し記録する */
	char name[32] = "";
	proc_selfname(name, sizeof(name));
	if (strcmp(name, "backboardd") == 0 || strcmp(name, "SpringBoard") == 0 || strcmp(name, "PreBoard") == 0) {
		if (dict->getObject("IOPropertyMatch") == NULL &&
		    dict->getObject("GameControllerSupport") == NULL) {
			static int ui_logged;
			if (__atomic_add_fetch(&ui_logged, 1, __ATOMIC_RELAXED) <= 50) {
				OSSerialize *s = OSSerialize::withCapacity(256);
				if (s != NULL && dict->serialize(s)) {
					IOLog("ydk_ios: %s match %.300s\n", name, s->text());
				}
				OSSafeReleaseNULL(s);
			}
		}
	}
}

/*
 * ydk_ios=1: SEP / systembag.kb が無い環境では AppleKeyStore の lock_state 系 (sel 7 / 17) が
 * kIOReturnNotFound (0xe00002f0) を返し、iOS 全体が「初回ロック解除前 (BFU)」と誤認して
 * PreBoard ("Press home to upgrade") と com.apple.datamigrator で止まる。
 * lockstate = no_passcode (0x2) | unlocked_since_boot (0x4) = 0x6 を返してロック解除済みとして進める。
 */
IOReturn
ydk_ios_external_method(IOUserClient *uc, uint32_t selector, IOExternalMethodArguments *args, IOReturn ret)
{
	if (!ydk_ios_on() || ret == kIOReturnSuccess || uc == NULL || args == NULL) {
		return ret;
	}
	if (strcmp(uc->getMetaClass()->getClassName(), "AppleKeyStoreUserClient") != 0) {
		return ret;
	}
	static int aks_logged;
	static int sb_aks_logged;
	char name[32] = "";
	proc_selfname(name, sizeof(name));
	bool is_sb = (strcmp(name, "SpringBoard") == 0);
	if (__atomic_add_fetch(&aks_logged, 1, __ATOMIC_RELAXED) <= 20 ||
	    (is_sb && __atomic_add_fetch(&sb_aks_logged, 1, __ATOMIC_RELAXED) <= 15)) {
		IOLog("ydk_ios: AKS fail sel=%u ret=%#x (%s) inS=%u outS=%u inSt=%u outSt=%u desc=%d/%llu\n",
		    selector, (unsigned)ret, name,
		    args->scalarInputCount, args->scalarOutputCount,
		    args->structureInputSize, args->structureOutputSize,
		    args->structureOutputDescriptor != NULL ? 1 : 0,
		    (unsigned long long)args->structureOutputDescriptorSize);
	}
	if (selector == 7 &&
	    args->scalarOutput != NULL && args->scalarOutputCount >= 1 &&
	    args->structureOutputSize == 0) {
		args->scalarOutput[0] = 0x4; /* unlocked (bit0=0), no_passcode (bit1=0), unlocked_since_boot (bit2=1) */
		for (uint32_t i = 1; i < args->scalarOutputCount; i++) {
			args->scalarOutput[i] = 0;
		}
		return kIOReturnSuccess;
	}
	if (selector == 14 &&
	    args->scalarOutput != NULL && args->scalarOutputCount >= 1 &&
	    args->structureOutputSize == 0) {
		args->scalarOutput[0] = 0;
		return kIOReturnSuccess;
	}
	if (selector == 17 || selector == 35) {
		/*
		 * AppleKeyStore::get_device_state (sel 17 / 35) が返す DER 辞書:
		 * SET { SEQ(UTF8 "ss", INT 4), SEQ(UTF8 "sls", INT 0), SEQ(UTF8 "mua", INT 11), ... }
		 * ss=0x4 (bit0=locked=0, bit1=has_passcode=0, bit2=unlocked_since_boot=1), sls=0 (unlocked), mua=11
		 */
		static const uint8_t aks_unlocked_der[158] = {
			0x31, 0x81, 0x9b, 0x30, 0x07, 0x0c, 0x02, 0x62, 0x68, 0x02, 0x01, 0x00,
			0x30, 0x07, 0x0c, 0x02, 0x6c, 0x74, 0x02, 0x01, 0x00, 0x30, 0x07, 0x0c,
			0x02, 0x73, 0x62, 0x02, 0x01, 0x00, 0x30, 0x07, 0x0c, 0x02, 0x73, 0x73,
			0x02, 0x01, 0x04, 0x30, 0x08, 0x0c, 0x03, 0x63, 0x78, 0x77, 0x02, 0x01,
			0x00, 0x30, 0x08, 0x0c, 0x03, 0x6d, 0x75, 0x61, 0x02, 0x01, 0x0b, 0x30,
			0x08, 0x0c, 0x03, 0x73, 0x61, 0x73, 0x02, 0x01, 0x00, 0x30, 0x08, 0x0c,
			0x03, 0x73, 0x66, 0x61, 0x02, 0x01, 0x00, 0x30, 0x08, 0x0c, 0x03, 0x73,
			0x67, 0x73, 0x02, 0x01, 0x00, 0x30, 0x08, 0x0c, 0x03, 0x73, 0x6c, 0x73,
			0x02, 0x01, 0x00, 0x30, 0x08, 0x0c, 0x03, 0x73, 0x6d, 0x73, 0x02, 0x01,
			0x00, 0x30, 0x09, 0x0c, 0x04, 0x73, 0x67, 0x70, 0x65, 0x02, 0x01, 0x00,
			0x30, 0x09, 0x0c, 0x04, 0x73, 0x72, 0x63, 0x64, 0x02, 0x01, 0x00, 0x30,
			0x19, 0x0c, 0x05, 0x75, 0x75, 0x75, 0x69, 0x64, 0x04, 0x10, 0x00, 0x00,
			0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
			0x00, 0x00,
		};
		if (args->structureOutputDescriptor != NULL) {
			if (args->structureOutputDescriptorSize >= sizeof(aks_unlocked_der) &&
			    args->structureOutputDescriptor->prepare(kIODirectionIn) == kIOReturnSuccess) {
				args->structureOutputDescriptor->writeBytes(0, aks_unlocked_der, sizeof(aks_unlocked_der));
				args->structureOutputDescriptor->complete(kIODirectionIn);
				args->structureOutputDescriptorSize = sizeof(aks_unlocked_der);
				return kIOReturnSuccess;
			}
		} else if (args->structureOutput != NULL &&
		    args->structureOutputSize >= sizeof(aks_unlocked_der)) {
			memcpy(args->structureOutput, aks_unlocked_der, sizeof(aks_unlocked_der));
			args->structureOutputSize = sizeof(aks_unlocked_der);
			return kIOReturnSuccess;
		}
	}
	if (selector == 31) {
		/*
		 * AppleKeyStore::get_configuration (sel 31) が返す DER 辞書:
		 * SET { cf=0, gp=0, epp=0, etp=0, mua=11 }
		 */
		static const uint8_t aks_config_der[50] = {
			0x31, 0x30,
			0x30, 0x07, 0x0c, 0x02, 0x63, 0x66, 0x02, 0x01, 0x00,
			0x30, 0x07, 0x0c, 0x02, 0x67, 0x70, 0x02, 0x01, 0x00,
			0x30, 0x08, 0x0c, 0x03, 0x65, 0x70, 0x70, 0x02, 0x01, 0x00,
			0x30, 0x08, 0x0c, 0x03, 0x65, 0x74, 0x70, 0x02, 0x01, 0x00,
			0x30, 0x08, 0x0c, 0x03, 0x6d, 0x75, 0x61, 0x02, 0x01, 0x0b,
		};
		if (args->structureOutputDescriptor != NULL) {
			if (args->structureOutputDescriptorSize >= sizeof(aks_config_der) &&
			    args->structureOutputDescriptor->prepare(kIODirectionIn) == kIOReturnSuccess) {
				args->structureOutputDescriptor->writeBytes(0, aks_config_der, sizeof(aks_config_der));
				args->structureOutputDescriptor->complete(kIODirectionIn);
				args->structureOutputDescriptorSize = sizeof(aks_config_der);
				return kIOReturnSuccess;
			}
		} else if (args->structureOutput != NULL &&
		    args->structureOutputSize >= sizeof(aks_config_der)) {
			memcpy(args->structureOutput, aks_config_der, sizeof(aks_config_der));
			args->structureOutputSize = sizeof(aks_config_der);
			return kIOReturnSuccess;
		}
	}
	return ret;
}