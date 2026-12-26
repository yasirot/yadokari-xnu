/*
 * SPDX-License-Identifier: MIT
 *
 * yadokari-xnu の arch 層: 再起動しても消えない NVRAM の口 (IONVRAMController。パッチ 0020 が IODTNVRAM に渡す)。
 *
 * 本物の Intel Mac では AppleEFINVRAM が EFI の NVRAM を IONVRAMController として registerNVRAMController し、
 * IODTNVRAM (IONVRAMCHRPHandler) は変数が変わるたびに NVRAM の像を丸ごと select → eraseBank → write → sync する。
 * ここでは像の置き場を devtree.c の nvram-proxy-data の像 (ydkd-xnu --nvram のファイルから読んだもの) にし、sync で
 * ホストに渡してファイルに書かせる。--nvram が無ければ書かず、今までどおり再起動で消える。
 * IONVRAMController は x86_64 では kext に出していない (Private.arm*.exports だけ) ので、kext ではなくここに置く
 */
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOLib.h>
#include <IOKit/nvram/IONVRAMController.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>

extern "C" {
uint8_t *ydk_nvram_image(uint32_t *len); /* devtree.c */
int ydk_nvram_save(void);                 /* devtree.c。0 か -1 (--nvram が無ければ 1) */
uint32_t ydk_smbios_value(const char *key, char *dst, uint32_t room); /* devtree.c (機種の情報。値は記録に出さない) */
}
/* パッチ 0020 が C++ の名前で宣言して呼ぶ (関数の中では extern "C" と書けない) */
IONVRAMController *ydk_nvram_controller(void);

/*
 * IONVRAMController の土台 (iokit/Families/IONVRAM/IONVRAMController.cpp と同じ働き)。x86_64 のカーネルはこの
 * family を作らない (arm だけ) ので、ここに置く
 */
OSDefineMetaClassAndAbstractStructors(IONVRAMController, IOService);

/*
 * Apple Secure Boot の NVRAM の変数 (GUID 94B73556-2197-4702-82A8-3E1337DAFBFB)。本物の Intel Mac では boot.efi が置く。
 * x86 の libimage4 は「Cryptex1 boot [x86 host]」のチップの値 (ECID、production status) をここから読み、無いと検証が
 * ENOENT になる (macOS の更新の update brain が「MSU 53 Splat global ticket failed to verify」で止まった)。
 * CHRP の NVRAM の像は Apple の GUID 以外の変数の GUID を書き残さないので、起動のたびにここで置く。
 * 値: ECID は global ticket (nonce なし) の検証では照らし合わされない見込みなので決まった値。production は 1
 */
static void
ydk_nvram_secureboot_vars(void *arg, wait_result_t wr)
{
	(void)arg;
	(void)wr;
	/* IODTNVRAM (/options の節を置き換える) が出て、NVRAM の形 (CHRP) を読み終えるのを待つ。早すぎると、ただの節に置いてしまう */
	OSDictionary *m = IOService::serviceMatching("IODTNVRAM");
	IOService *opt = m ? IOService::waitForMatchingService(m, 60ULL * 1000 * 1000 * 1000) : NULL;
	OSSafeReleaseNULL(m);
	if (opt == NULL) {
		IOLog("ydk: NVRAM: IODTNVRAM が 60 秒で出ないので Secure Boot の変数を置けない\n");
		thread_terminate(current_thread());
		return;
	}
	IOSleep(2000); /* 呼んだ側の registerNVRAMController (NVRAM の形を作る) が済むのを待つ */
	static const char guid[] = "94B73556-2197-4702-82A8-3E1337DAFBFB:";
	static const uint64_t ecid = 0x0000594b44000001ULL; /* "YDK" と 1 */
	static const uint8_t one = 1, zero = 0;
	/*
	 * チップの値は、T2 の無い Mac と仮想マシン向けの global manifest (apticket.x86legacyap.im4m。macOS 26.7.3 の更新の
	 * Firmware/Manifests/Cryptex1Boot) の MANP に合わせる: BORD 0xF0、CHIP 0x8012、CEPO 1、SDOM 1、CPRO 真、
	 * pave / vnum "25.7.342.0.0,0"。整数は 4 バイトで読まれる
	 */
	static const uint32_t board = 0xF0, chip = 0x8012, epoch = 1, sdom = 1;
	static const char longver[] = "25.7.342.0.0,0";
	/* libimage4 (x86) が読む名前の全部 (真偽の値は 4 バイトまで読んで 0 か否かを見る) */
	struct {
		const char *name;
		const void *val;
		unsigned len;
	} vars[] = {
		{ "ApECID", &ecid, sizeof(ecid) },
		{ "ApProductionStatus", &one, 1 },
		{ "ApSecurityMode", &one, 1 },
		{ "EffectiveProductionStatus", &one, 1 },
		{ "EffectiveSecurityMode", &one, 1 },
		{ "InternalUseOnlyUnit", &zero, 1 },
		{ "ApBoardID", &board, sizeof(board) },
		{ "ApChipID", &chip, sizeof(chip) },
		{ "CertificateEpoch", &epoch, sizeof(epoch) },
		{ "ApSecurityDomain", &sdom, sizeof(sdom) },
		{ "ApLongOSVersion", longver, sizeof(longver) - 1 },
	};
	for (unsigned i = 0; i < sizeof(vars) / sizeof(vars[0]); i++) {
		char key[96];
		snprintf(key, sizeof(key), "%s%s", guid, vars[i].name);
		const OSSymbol *k = OSSymbol::withCString(key);
		OSData *d = OSData::withBytes(vars[i].val, vars[i].len);
		bool ok = k != NULL && d != NULL && opt->setProperty(k, d);
		if (!ok) {
			IOLog("ydk: NVRAM: %s を置けない\n", key);
		}
		OSSafeReleaseNULL(k);
		OSSafeReleaseNULL(d);
	}
	IOLog("ydk: NVRAM: Apple Secure Boot の変数 (ApECID など) を置いた\n");
	/*
	 * MLB (ロジックボードのシリアル) と ROM (GUID 4D1EDE05-38C7-4A6A-9CC6-4BCCA8B38C14)。本物の Intel Mac ではファームウェアが
	 * 置き、Apple のサービス (Apple Account、iMessage など) が端末を見分けるのに読む。機種の情報 (ydkd-xnu --smbios) に
	 * mlb と rom があれば置く (tools/mac/smbios-collect.sh --with-mlb-rom)。CHRP の像に GUID が残らないので、上と同じく
	 * 起動のたびに。値は記録に出さない (internal/design/smbios.md)
	 */
	{
		static const char apple[] = "4D1EDE05-38C7-4A6A-9CC6-4BCCA8B38C14:";
		char mlb[64], romhex[80], key[96];
		uint8_t rom[32];
		int put = 0;
		uint32_t ml = ydk_smbios_value("mlb", mlb, sizeof(mlb));
		uint32_t rl = ydk_smbios_value("rom", romhex, sizeof(romhex));
		if (ml > 1) {
			snprintf(key, sizeof(key), "%sMLB", apple);
			const OSSymbol *k = OSSymbol::withCString(key);
			OSData *d = OSData::withBytes(mlb, ml - 1); /* 本物の Mac と同じく終わりの 0 は付けない */
			put += k != NULL && d != NULL && opt->setProperty(k, d);
			OSSafeReleaseNULL(k);
			OSSafeReleaseNULL(d);
		}
		unsigned rn = 0;
		for (uint32_t i = 0; i + 1 < rl - (rl ? 1 : 0) && rn < sizeof(rom); i += 2) {
			int hi = romhex[i] >= 'a' ? romhex[i] - 'a' + 10 : romhex[i] >= 'A' ? romhex[i] - 'A' + 10 : romhex[i] - '0';
			int lo = romhex[i + 1] >= 'a' ? romhex[i + 1] - 'a' + 10 : romhex[i + 1] >= 'A' ? romhex[i + 1] - 'A' + 10 : romhex[i + 1] - '0';
			if (hi < 0 || hi > 15 || lo < 0 || lo > 15) {
				rn = 0;
				break;
			}
			rom[rn++] = (uint8_t)(hi << 4 | lo);
		}
		if (rn > 0) {
			snprintf(key, sizeof(key), "%sROM", apple);
			const OSSymbol *k = OSSymbol::withCString(key);
			OSData *d = OSData::withBytes(rom, rn);
			put += k != NULL && d != NULL && opt->setProperty(k, d);
			OSSafeReleaseNULL(k);
			OSSafeReleaseNULL(d);
		}
		memset(mlb, 0, sizeof(mlb));
		memset(romhex, 0, sizeof(romhex));
		memset(rom, 0, sizeof(rom));
		if (ml > 1 || rl > 1) {
			IOLog("ydk: NVRAM: MLB と ROM を置いた (%d 個。値は出さない)\n", put);
		}
	}
	opt->release();
	/*
	 * ydk_a64=1 の時だけ最小の BootPolicy IOService を登録する (2026-12-21):
	 * arm64e mobileactivationd が libbootpolicy (bootpolicy_get_oic) を呼んだ際、BootPolicy 不在だと
	 * status 2 (errorCode -9) で brk #1 クラッシュする。応答マジック 0x42507268 + status 0x12 (18 = 非対応) を
	 * 返すことで errorCode -14 (OIC なし通常起動パス) へ進む。x86_64 起動時は登録しない
	 */
	{
		int a64 = 0;
		if (PE_parse_boot_argn("ydk_a64", &a64, sizeof(a64)) && a64) {
			void ydk_bootpolicy_register(void);
			void ydk_aesaccel_register(void);
			ydk_bootpolicy_register();
			ydk_aesaccel_register();
		}
	}
	thread_terminate(current_thread());
}

void
IONVRAMController::registerService(IOOptionBits options)
{
	IOService::registerService(options);
	getPlatform()->registerNVRAMController(this);
}

void
IONVRAMController::sync(void)
{
}

IOReturn
IONVRAMController::select(uint32_t bank)
{
	return kIOReturnUnsupported;
}

IOReturn
IONVRAMController::eraseBank(void)
{
	return kIOReturnUnsupported;
}

class YdkNVRAMController : public IONVRAMController
{
	OSDeclareDefaultStructors(YdkNVRAMController);

public:
	virtual IOReturn select(uint32_t bank) APPLE_KEXT_OVERRIDE;
	virtual IOReturn eraseBank(void) APPLE_KEXT_OVERRIDE;
	virtual IOReturn read(IOByteCount offset, UInt8 *buffer, IOByteCount length) APPLE_KEXT_OVERRIDE;
	virtual IOReturn write(IOByteCount offset, UInt8 *buffer, IOByteCount length) APPLE_KEXT_OVERRIDE;
	virtual void sync(void) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(YdkNVRAMController, IONVRAMController);

IOReturn
YdkNVRAMController::select(uint32_t bank)
{
	return bank == 0 ? kIOReturnSuccess : kIOReturnBadArgument; /* nvram-bank-count は 1 */
}

IOReturn
YdkNVRAMController::eraseBank(void)
{
	return kIOReturnSuccess; /* 続く write が像を丸ごと書く */
}

IOReturn
YdkNVRAMController::read(IOByteCount offset, UInt8 *buffer, IOByteCount length)
{
	uint32_t len = 0;
	uint8_t *img = ydk_nvram_image(&len);
	if (img == NULL || offset > len || length > len - offset) {
		return kIOReturnBadArgument;
	}
	memcpy(buffer, img + offset, length);
	return kIOReturnSuccess;
}

IOReturn
YdkNVRAMController::write(IOByteCount offset, UInt8 *buffer, IOByteCount length)
{
	uint32_t len = 0;
	uint8_t *img = ydk_nvram_image(&len);
	if (img == NULL || offset > len || length > len - offset) {
		return kIOReturnBadArgument;
	}
	memcpy(img + offset, buffer, length);
	return kIOReturnSuccess;
}

void
YdkNVRAMController::sync(void)
{
	if (ydk_nvram_save() < 0) {
		IOLog("ydk: NVRAM をホストのファイルに書けない\n");
	}
}

/* パッチ 0020 が IOPlatformExpert::start から呼ぶ。作れなければ NULL (NVRAM はメモリの中だけのまま) */
IONVRAMController *
ydk_nvram_controller(void)
{
	YdkNVRAMController *c = OSTypeAlloc(YdkNVRAMController);
	if (c != NULL && !c->init()) {
		c->release();
		c = NULL;
	}
	/* 呼んだ側 (パッチ 0020) が registerNVRAMController した後に、Apple Secure Boot の変数を置く (別のスレッドで待って) */
	thread_t th;
	if (kernel_thread_start(ydk_nvram_secureboot_vars, NULL, &th) == KERN_SUCCESS) {
		thread_deallocate(th);
	}
	return c;
}

class BootPolicyUserClient : public IOUserClient
{
	OSDeclareDefaultStructors(BootPolicyUserClient);

public:
	virtual IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args,
	    IOExternalMethodDispatch *dispatch, OSObject *target, void *reference) APPLE_KEXT_OVERRIDE;
	virtual IOReturn clientClose(void) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(BootPolicyUserClient, IOUserClient);

IOReturn
BootPolicyUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments *args,
    IOExternalMethodDispatch *dispatch, OSObject *target, void *reference)
{
	(void)dispatch;
	(void)target;
	(void)reference;
	if (selector != 0 || args == NULL) {
		return kIOReturnBadArgument;
	}
	uint32_t out[8] = { 0x42507268u, 0x12u, 0, 0, 0, 0, 0, 0 }; /* "BPrh", status 18 (非対応) */
	if (args->structureOutput != NULL && args->structureOutputSize >= sizeof(out)) {
		memset(args->structureOutput, 0, args->structureOutputSize);
		memcpy(args->structureOutput, out, sizeof(out));
		return kIOReturnSuccess;
	}
	if (args->structureOutputDescriptor != NULL && args->structureOutputDescriptor->getLength() >= sizeof(out)) {
		IOMemoryDescriptor *md = args->structureOutputDescriptor;
		if (md->prepare(kIODirectionIn) != kIOReturnSuccess) {
			return kIOReturnVMError;
		}
		md->writeBytes(0, out, sizeof(out));
		md->complete(kIODirectionIn);
		return kIOReturnSuccess;
	}
	return kIOReturnBadArgument;
}

IOReturn
BootPolicyUserClient::clientClose(void)
{
	terminate();
	return kIOReturnSuccess;
}

class BootPolicy : public IOService
{
	OSDeclareDefaultStructors(BootPolicy);

public:
	virtual IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type,
	    OSDictionary *properties, IOUserClient **handler) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(BootPolicy, IOService);

IOReturn
BootPolicy::newUserClient(task_t owningTask, void *securityID, UInt32 type,
    OSDictionary *properties, IOUserClient **handler)
{
	(void)securityID;
	(void)type;
	(void)properties;
	BootPolicyUserClient *uc = OSTypeAlloc(BootPolicyUserClient);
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

void
ydk_bootpolicy_register(void)
{
	BootPolicy *bp = OSTypeAlloc(BootPolicy);
	if (bp == NULL) {
		return;
	}
	if (bp->init() && bp->attach(IOService::getPlatform())) {
		bp->setProperty("IOUserClientClass", "BootPolicyUserClient");
		bp->registerService();
		IOLog("ydk: BootPolicy: arm64 向け最小スタブを登録した\n");
	}
	bp->release();
}
