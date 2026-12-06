/*
 * SPDX-License-Identifier: MIT
 *
 * yadokari-xnu の SMC の kext (com.yadokari.driver.YdkSMC)。Intel の Mac の ACPI の SMC の装置 (_HID APP0001、
 * I/O ポート 0x300〜0x31f) の nub を IOACPIPlatformDevice として出す。本物の AppleSMC.kext (KDK のもの、手を入れない)
 * がこれに合わせて起動し、ポートの手順で鍵を読み書きする。FakeSMC の FakeSMCDevice と同じ考え方。
 *
 * ポートの読み書きは arch 層の ydk_smc_io (src/xnu-arch/smc_ydk.c、host ops 版 25 の smc_io) でホストへ渡す。SMC の
 * 石 (手順と鍵の表) はホスト (src/ydkd-xnu/hostsmc.c) にあり、鍵の値は利用者がホストのファイル (ydkd-xnu の
 * --smc-keys) で渡す。この kext は値を持たない。
 *
 * IOACPIPlatformDevice の関数のうち、本物が ACPI の platform expert (_platform) を通すもの (compareName、
 * getResources、evaluate* など) は、ここには ACPI が無いので上書きする。割り込みは、AppleSMC が
 * IOInterruptEventSource を作れるように受けるだけ (起こさない。PMIO の手順は状態のポートを見て待つ)
 */
#include <IOKit/IOService.h>
#include <IOKit/IOLib.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include <IOKit/acpi/IOACPIPlatformDevice.h>

extern "C" {
int ydk_smc_present(void);
uint32_t ydk_smc_io(uint32_t port, int write, uint32_t value);
}

#define YDK_SMC_BASE 0x300
#define YDK_SMC_NPORTS 0x20
#define YDK_SMC_HID "APP0001"

class YdkSMCDevice : public IOACPIPlatformDevice {
	OSDeclareDefaultStructors(YdkSMCDevice);
	bool _wideLogged;
	uint32_t port(UInt16 offset, IOMemoryMap *map) const;
	void wide(const char *what, UInt16 offset);
public:
	bool initDevice(void);
	/* ACPI の platform expert を通す所 (ここには無い) */
	virtual bool compareName(OSString *name, OSString **matched = NULL) const APPLE_KEXT_OVERRIDE;
	virtual IOReturn getResources(void) APPLE_KEXT_OVERRIDE { return kIOReturnSuccess; }
	virtual IOReturn setPowerState(unsigned long, IOService *) APPLE_KEXT_OVERRIDE { return kIOPMAckImplied; }
	virtual UInt32 getDeviceStatus(void) const APPLE_KEXT_OVERRIDE { return 0x0f; } /* _STA: あり、使える、見える、動く */
	virtual IOReturn validateObject(const OSSymbol *) APPLE_KEXT_OVERRIDE { return kIOReturnNotFound; }
	virtual IOReturn validateObject(const char *) APPLE_KEXT_OVERRIDE { return kIOReturnNotFound; }
	virtual IOReturn evaluateObject(const OSSymbol *, OSObject **, OSObject **, IOItemCount, IOOptionBits) APPLE_KEXT_OVERRIDE
	{
		return kIOReturnUnsupported;
	}
	virtual IOReturn evaluateObject(const char *, OSObject **, OSObject **, IOItemCount, IOOptionBits) APPLE_KEXT_OVERRIDE
	{
		return kIOReturnUnsupported;
	}
	virtual IOReturn evaluateInteger(const OSSymbol *, UInt32 *, OSObject **, IOItemCount, IOOptionBits) APPLE_KEXT_OVERRIDE
	{
		return kIOReturnUnsupported;
	}
	virtual IOReturn evaluateInteger(const char *, UInt32 *, OSObject **, IOItemCount, IOOptionBits) APPLE_KEXT_OVERRIDE
	{
		return kIOReturnUnsupported;
	}
	virtual IOReturn evaluateInteger(const OSSymbol *, UInt64 *, OSObject **, IOItemCount, IOOptionBits) APPLE_KEXT_OVERRIDE
	{
		return kIOReturnUnsupported;
	}
	virtual IOReturn evaluateInteger(const char *, UInt64 *, OSObject **, IOItemCount, IOOptionBits) APPLE_KEXT_OVERRIDE
	{
		return kIOReturnUnsupported;
	}
	virtual const OSData *getACPITableData(const char *, UInt32) const APPLE_KEXT_OVERRIDE { return NULL; }
	virtual SInt32 installInterruptForFixedEvent(UInt32) APPLE_KEXT_OVERRIDE { return -1; }
	virtual SInt32 installInterruptForGPE(UInt32, void *, IOOptionBits) APPLE_KEXT_OVERRIDE { return -1; }
	virtual IOReturn acquireGlobalLock(UInt32 *, const mach_timespec_t *) APPLE_KEXT_OVERRIDE { return kIOReturnUnsupported; }
	virtual void releaseGlobalLock(UInt32) APPLE_KEXT_OVERRIDE {}
	virtual IOReturn registerAddressSpaceHandler(IOACPIAddressSpaceID, IOACPIAddressSpaceHandler, void *, IOOptionBits)
	APPLE_KEXT_OVERRIDE
	{
		return kIOReturnUnsupported;
	}
	virtual void unregisterAddressSpaceHandler(IOACPIAddressSpaceID, IOACPIAddressSpaceHandler, IOOptionBits)
	APPLE_KEXT_OVERRIDE {}
	virtual IOReturn readAddressSpace(UInt64 *, IOACPIAddressSpaceID, IOACPIAddress, UInt32, UInt32, IOOptionBits)
	APPLE_KEXT_OVERRIDE
	{
		return kIOReturnUnsupported;
	}
	virtual IOReturn writeAddressSpace(UInt64, IOACPIAddressSpaceID, IOACPIAddress, UInt32, UInt32, IOOptionBits)
	APPLE_KEXT_OVERRIDE
	{
		return kIOReturnUnsupported;
	}
	virtual bool hasSystemWakeCapability(void) const APPLE_KEXT_OVERRIDE { return false; }
	virtual IOReturn setSystemWakeCapabilityEnable(bool) APPLE_KEXT_OVERRIDE { return kIOReturnUnsupported; }
	virtual bool hasACPIPowerStateSupport(UInt32) const APPLE_KEXT_OVERRIDE { return false; }
	virtual IOReturn setACPIPowerManagementEnable(bool, UInt32, IOOptionBits) APPLE_KEXT_OVERRIDE
	{
		return kIOReturnUnsupported;
	}
	/* I/O ポート (SMC の手順) */
	virtual void ioWrite32(UInt16 offset, UInt32 value, IOMemoryMap *map = 0) APPLE_KEXT_OVERRIDE;
	virtual void ioWrite16(UInt16 offset, UInt16 value, IOMemoryMap *map = 0) APPLE_KEXT_OVERRIDE;
	virtual void ioWrite8(UInt16 offset, UInt8 value, IOMemoryMap *map = 0) APPLE_KEXT_OVERRIDE;
	virtual UInt32 ioRead32(UInt16 offset, IOMemoryMap *map = 0) APPLE_KEXT_OVERRIDE;
	virtual UInt16 ioRead16(UInt16 offset, IOMemoryMap *map = 0) APPLE_KEXT_OVERRIDE;
	virtual UInt8 ioRead8(UInt16 offset, IOMemoryMap *map = 0) APPLE_KEXT_OVERRIDE;
	/* 割り込み (受けるだけ) */
	virtual IOReturn getInterruptType(int source, int *interruptType) APPLE_KEXT_OVERRIDE;
	virtual IOReturn registerInterrupt(int source, OSObject *target, IOInterruptAction handler, void *refCon = NULL)
	APPLE_KEXT_OVERRIDE;
	virtual IOReturn unregisterInterrupt(int source) APPLE_KEXT_OVERRIDE { return source == 0 ? kIOReturnSuccess : kIOReturnNoInterrupt; }
	virtual IOReturn enableInterrupt(int source) APPLE_KEXT_OVERRIDE { return source == 0 ? kIOReturnSuccess : kIOReturnNoInterrupt; }
	virtual IOReturn disableInterrupt(int source) APPLE_KEXT_OVERRIDE { return source == 0 ? kIOReturnSuccess : kIOReturnNoInterrupt; }
	virtual IOReturn causeInterrupt(int source) APPLE_KEXT_OVERRIDE { return source == 0 ? kIOReturnSuccess : kIOReturnNoInterrupt; }
};

OSDefineMetaClassAndStructors(YdkSMCDevice, IOACPIPlatformDevice);

bool
YdkSMCDevice::initDevice(void)
{
	/* IOACPIPlatformDevice::init(platform, handle, …) は ACPI の handle と platform expert を要るので通さない */
	if (!IOService::init((OSDictionary *)NULL)) {
		return false;
	}
	setName("SMC");
	OSData *hid = OSData::withBytes(YDK_SMC_HID, sizeof(YDK_SMC_HID));
	if (hid) {
		setProperty("name", hid);
		hid->release();
	}
	setLocation("0");
	/* I/O の範囲 (本物の _CRS と同じ 0x300 から 32 個)。AppleSMC は mapDeviceMemoryWithIndex(0) の物理番地をポートの基にする */
	IODeviceMemory::InitElement r = { YDK_SMC_BASE, YDK_SMC_NPORTS, 0 };
	OSArray *mem = IODeviceMemory::arrayFromList(&r, 1);
	if (!mem) {
		return false;
	}
	setDeviceMemory(mem);
	mem->release();
	return true;
}

bool
YdkSMCDevice::compareName(OSString *name, OSString **matched) const
{
	/* 本物は ACPI の platform expert が _HID / _CID と比べる (IONameMatch APP0001) */
	if (name && name->isEqualTo(YDK_SMC_HID)) {
		if (matched) {
			name->retain();
			*matched = name;
		}
		return true;
	}
	return IOService::compareName(name, matched);
}

/* 基からのずれ。範囲の外は YDK_SMC_NPORTS (ホストには渡さない) */
uint32_t
YdkSMCDevice::port(UInt16 offset, IOMemoryMap *map) const
{
	uint64_t p = offset;
	if (map) {
		p += map->getPhysicalAddress();
	}
	if (p >= YDK_SMC_BASE && p < YDK_SMC_BASE + YDK_SMC_NPORTS) {
		return (uint32_t)(p - YDK_SMC_BASE);
	}
	if (p < YDK_SMC_NPORTS) {
		return (uint32_t)p; /* 範囲を map できずに基が 0 になった時 */
	}
	return YDK_SMC_NPORTS;
}

/* SMC のポートは 8 ビットで使う。広い読み書きは記録に 1 度だけ出して捨てる (読みは全部 1) */
void
YdkSMCDevice::wide(const char *what, UInt16 offset)
{
	if (!_wideLogged) {
		_wideLogged = true;
		IOLog("YdkSMC: %s (0x%x) は扱わない\n", what, offset);
	}
}

void
YdkSMCDevice::ioWrite8(UInt16 offset, UInt8 value, IOMemoryMap *map)
{
	uint32_t p = port(offset, map);
	if (p < YDK_SMC_NPORTS) {
		ydk_smc_io(p, 1, value);
	}
}

UInt8
YdkSMCDevice::ioRead8(UInt16 offset, IOMemoryMap *map)
{
	uint32_t p = port(offset, map);
	return p < YDK_SMC_NPORTS ? (UInt8)ydk_smc_io(p, 0, 0) : 0xff;
}

void
YdkSMCDevice::ioWrite16(UInt16 offset, UInt16, IOMemoryMap *)
{
	wide("ioWrite16", offset);
}

void
YdkSMCDevice::ioWrite32(UInt16 offset, UInt32, IOMemoryMap *)
{
	wide("ioWrite32", offset);
}

UInt16
YdkSMCDevice::ioRead16(UInt16 offset, IOMemoryMap *)
{
	wide("ioRead16", offset);
	return 0xffff;
}

UInt32
YdkSMCDevice::ioRead32(UInt16 offset, IOMemoryMap *)
{
	wide("ioRead32", offset);
	return 0xffffffff;
}

IOReturn
YdkSMCDevice::getInterruptType(int source, int *interruptType)
{
	if (source != 0) {
		return kIOReturnNoInterrupt;
	}
	if (interruptType) {
		*interruptType = kIOInterruptTypeEdge;
	}
	return kIOReturnSuccess;
}

IOReturn
YdkSMCDevice::registerInterrupt(int source, OSObject *, IOInterruptAction, void *)
{
	return source == 0 ? kIOReturnSuccess : kIOReturnNoInterrupt;
}

/*
 * IOResources に合わせて起動し、ホストに SMC があれば (ydkd-xnu の --smc-keys) SMC の装置の nub を 1 つ出す
 */
class YdkSMC : public IOService {
	OSDeclareDefaultStructors(YdkSMC);
public:
	virtual bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(YdkSMC, IOService);

bool
YdkSMC::start(IOService *provider)
{
	if (!IOService::start(provider)) {
		return false;
	}
	if (!ydk_smc_present()) {
		IOLog("YdkSMC: ホストに SMC が無い (ydkd-xnu の --smc-keys が無い)\n");
		return false;
	}
	YdkSMCDevice *d = OSTypeAlloc(YdkSMCDevice);
	if (!d || !d->initDevice() || !d->attach(this)) {
		IOLog("YdkSMC: SMC の装置を作れない\n");
		if (d) {
			d->release();
		}
		return false;
	}
	d->registerService();
	d->release();
	registerService();
	IOLog("YdkSMC: SMC の装置 (%s、I/O 0x%x〜0x%x) を出した\n", YDK_SMC_HID, YDK_SMC_BASE, YDK_SMC_BASE + YDK_SMC_NPORTS - 1);
	return true;
}
