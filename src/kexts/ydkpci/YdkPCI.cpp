/*
 * SPDX-License-Identifier: MIT
 *
 * yadokari-xnu の PCI の kext (Metal の段 1。internal/design/metal-stage1.md)。
 *
 * yadokari-xnu には PCI のバスが無い。ここでは、ホスト (ydkd-xnu の --gpu、src/ydkd-xnu/hostgpu.c) が真似る
 * reims-vgpu の reims-graphics の装置 (PCI 1234:5247) を、IOPCIFamily (ソースから作ったもの、tools/wsl/iopci) の上の
 * 偽の bridge と nub として見せる。reims の ReimsGraphics.kext (IOPCIDevice に match する) がこの nub に付く。
 *
 * - YdkPCIBridge (IOPCIBridge の子): IOResources に match し、起動の引数 ydk_gpu=1 とホストの装置が揃った時だけ nub を
 *   1 つ作る。IOPCIBridge::start (構成の自動化、電源の管理、ACPI) は通さない。設定空間はホスト (ydk_gpu_cfg_*)
 * - YdkPCIDevice (IOPCIDevice の子): IOPCIDevice の関数のうち、bridge の内部 (構成の自動化の記録、電源の管理) に頼る
 *   ものを上書きする: 設定空間の読み書き、メモリと bus master の有効化、capability、BAR の IODeviceMemory
 *   (タグは BAR の設定空間の位置 0x10 / 0x18)、資源の用意、割り込みの欄、電源の管理
 * - YdkPCIInterruptController (IOInterruptController の子): nub の割り込み (MSI-X のベクター 1 本、型は
 *   kIOInterruptTypePCIMessaged | kIOInterruptTypePCIMessagedX)。ホストが割り込みを上げると、arch 層 (gpu_ydk.c) が
 *   割り込みの文脈でここを呼び、登録された handler (reims の IOFilterInterruptEventSource) に配る
 * BAR 0 (レジスタ) はホストが物理番地を決め、カーネルが写して触るとホストが 1 命令を真似る。BAR 2 (region) は RAM と
 * 同じく写せる。
 */
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOInterruptController.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/pci/IOPCIBridge.h>
#include <IOKit/pci/IOPCIDevice.h>
#include <pexpert/pexpert.h>

/* arch 層 (src/xnu-arch/gpu_ydk.c)。com.apple.kpi.libkern の symbol set に載せてある (tools/wsl/mkkexts.py) */
extern "C" {
int ydk_gpu_present(void);
void ydk_gpu_bars(uint64_t out[4]);
uint32_t ydk_gpu_cfg_read(uint32_t off, uint32_t width);
void ydk_gpu_cfg_write(uint32_t off, uint32_t width, uint32_t value);
void ydk_gpu_set_handler(void (*fn)(void *arg), void *arg);
}

#define YDK_IC_NAME "YdkPCIInterruptController"
#define YDK_BUS 0x80 /* 偽の bus の番号 (本物の bus と重ならない値) */

/* ------------------------------------------------------------------------------------------------ */

class YdkPCIInterruptController : public IOInterruptController {
	OSDeclareDefaultStructors(YdkPCIInterruptController);
	IOService *nub_ = nullptr;
	void *target_ = nullptr;
	void *refCon_ = nullptr;
	IOInterruptHandler handler_ = nullptr;
	volatile bool enabled_ = false;
	uint64_t delivered_ = 0;

public:
	static void hostIntr(void *arg);
	IOReturn registerInterrupt(IOService *nub, int source, void *target, IOInterruptHandler handler, void *refCon) APPLE_KEXT_OVERRIDE;
	IOReturn unregisterInterrupt(IOService *nub, int source) APPLE_KEXT_OVERRIDE;
	IOReturn getInterruptType(IOService *nub, int source, int *interruptType) APPLE_KEXT_OVERRIDE;
	IOReturn enableInterrupt(IOService *nub, int source) APPLE_KEXT_OVERRIDE;
	IOReturn disableInterrupt(IOService *nub, int source) APPLE_KEXT_OVERRIDE;
	IOReturn causeInterrupt(IOService *nub, int source) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(YdkPCIInterruptController, IOInterruptController);

void
YdkPCIInterruptController::hostIntr(void *arg)
{
	YdkPCIInterruptController *self = (YdkPCIInterruptController *)arg;
	IOInterruptHandler h = self->handler_;
	if (h != nullptr && self->enabled_) {
		self->delivered_++;
		h(self->target_, self->refCon_, self->nub_, 0);
	}
}

IOReturn
YdkPCIInterruptController::registerInterrupt(IOService *nub, int source, void *target, IOInterruptHandler handler, void *refCon)
{
	if (source != 0 || handler == nullptr) {
		return kIOReturnBadArgument;
	}
	if (handler_ != nullptr) {
		return kIOReturnNoResources;
	}
	nub_ = nub;
	target_ = target;
	refCon_ = refCon;
	enabled_ = false;
	handler_ = handler;
	ydk_gpu_set_handler(hostIntr, this);
	IOLog("YdkPCI: interrupt registered (source 0)\n");
	return kIOReturnSuccess;
}

IOReturn
YdkPCIInterruptController::unregisterInterrupt(IOService *nub, int source)
{
	(void)nub;
	if (source != 0) {
		return kIOReturnBadArgument;
	}
	enabled_ = false;
	ydk_gpu_set_handler(nullptr, nullptr);
	handler_ = nullptr;
	return kIOReturnSuccess;
}

IOReturn
YdkPCIInterruptController::getInterruptType(IOService *nub, int source, int *interruptType)
{
	(void)nub;
	if (source != 0 || interruptType == nullptr) {
		return kIOReturnBadArgument;
	}
	*interruptType = kIOInterruptTypeEdge | kIOInterruptTypePCIMessaged | kIOInterruptTypePCIMessagedX;
	return kIOReturnSuccess;
}

IOReturn
YdkPCIInterruptController::enableInterrupt(IOService *nub, int source)
{
	(void)nub;
	if (source != 0) {
		return kIOReturnBadArgument;
	}
	enabled_ = true;
	return kIOReturnSuccess;
}

IOReturn
YdkPCIInterruptController::disableInterrupt(IOService *nub, int source)
{
	(void)nub;
	if (source != 0) {
		return kIOReturnBadArgument;
	}
	enabled_ = false;
	return kIOReturnSuccess;
}

IOReturn
YdkPCIInterruptController::causeInterrupt(IOService *nub, int source)
{
	(void)nub;
	if (source != 0) {
		return kIOReturnBadArgument;
	}
	hostIntr(this);
	return kIOReturnSuccess;
}

/* ------------------------------------------------------------------------------------------------ */

class YdkPCIDevice : public IOPCIDevice {
	OSDeclareDefaultStructors(YdkPCIDevice);

public:
	bool initWith(IOPCIBridge *bridge, IOPCIAddressSpace sp);
	bool attach(IOService *provider) APPLE_KEXT_OVERRIDE;
	void detach(IOService *provider) APPLE_KEXT_OVERRIDE;
	IOReturn getResources(void) APPLE_KEXT_OVERRIDE;
	OSObject *getProperty(const OSSymbol *aKey) const APPLE_KEXT_OVERRIDE;
	IODeviceMemory *getDeviceMemoryWithIndex(unsigned int index) APPLE_KEXT_OVERRIDE;
	IODeviceMemory *getDeviceMemoryWithRegister(UInt8 reg) APPLE_KEXT_OVERRIDE;
	IOMemoryMap *mapDeviceMemoryWithRegister(UInt8 reg, IOOptionBits options = 0) APPLE_KEXT_OVERRIDE;

	UInt32 configRead32(IOPCIAddressSpace space, UInt8 offset) APPLE_KEXT_OVERRIDE;
	void configWrite32(IOPCIAddressSpace space, UInt8 offset, UInt32 data) APPLE_KEXT_OVERRIDE;
	UInt16 configRead16(IOPCIAddressSpace space, UInt8 offset) APPLE_KEXT_OVERRIDE;
	void configWrite16(IOPCIAddressSpace space, UInt8 offset, UInt16 data) APPLE_KEXT_OVERRIDE;
	UInt8 configRead8(IOPCIAddressSpace space, UInt8 offset) APPLE_KEXT_OVERRIDE;
	void configWrite8(IOPCIAddressSpace space, UInt8 offset, UInt8 data) APPLE_KEXT_OVERRIDE;

	UInt32 setConfigBits(UInt8 offset, UInt32 mask, UInt32 value) APPLE_KEXT_OVERRIDE;
	bool setMemoryEnable(bool enable) APPLE_KEXT_OVERRIDE;
	bool setIOEnable(bool enable, bool exclusive = false) APPLE_KEXT_OVERRIDE;
	bool setBusMasterEnable(bool enable) APPLE_KEXT_OVERRIDE;
	UInt32 findPCICapability(UInt8 capabilityID, UInt8 *offset = 0) APPLE_KEXT_OVERRIDE;
	UInt32 extendedFindPCICapability(UInt32 capabilityID, IOByteCount *offset = 0) APPLE_KEXT_OVERRIDE;
	IOReturn configureInterrupts(UInt32 interruptType, UInt32 numRequired, UInt32 numRequested, IOOptionBits options) APPLE_KEXT_OVERRIDE;
	bool hasPCIPowerManagement(IOOptionBits state = 0) APPLE_KEXT_OVERRIDE;
	IOReturn enablePCIPowerManagement(IOOptionBits state = 0xffffffff) APPLE_KEXT_OVERRIDE;
	IOReturn saveDeviceState(IOOptionBits options = 0) APPLE_KEXT_OVERRIDE;
	IOReturn restoreDeviceState(IOOptionBits options = 0) APPLE_KEXT_OVERRIDE;
	IOReturn requestProbe(IOOptionBits options) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(YdkPCIDevice, IOPCIDevice);

bool
YdkPCIDevice::initWith(IOPCIBridge *bridge, IOPCIAddressSpace sp)
{
	if (!IOPCIDevice::init((OSDictionary *)nullptr)) {
		return false;
	}
	parent = bridge;
	space = sp;
	return true;
}

/* IOPCIDevice::attach / detach (ACPI の電源の方法、PCI の電源の管理) は通さない */
bool
YdkPCIDevice::attach(IOService *provider)
{
	return IOService::attach(provider);
}

void
YdkPCIDevice::detach(IOService *provider)
{
	IOService::detach(provider);
}

/* BAR の IODeviceMemory は nub を作る時に置いた (YdkPCIBridge::start)。構成の自動化の記録も電源の待ちも無い */
IOReturn
YdkPCIDevice::getResources(void)
{
	return kIOReturnSuccess;
}

/* IOPCIDevice::getProperty は割り込みの欄を問われると bridge の内部を使う。欄は nub を作る時に置いた */
OSObject *
YdkPCIDevice::getProperty(const OSSymbol *aKey) const
{
	return IORegistryEntry::getProperty(aKey);
}

IODeviceMemory *
YdkPCIDevice::getDeviceMemoryWithIndex(unsigned int index)
{
	return IOService::getDeviceMemoryWithIndex(index);
}

IODeviceMemory *
YdkPCIDevice::getDeviceMemoryWithRegister(UInt8 reg)
{
	OSArray *array = getDeviceMemory();
	if (array == nullptr) {
		return nullptr;
	}
	/* IODeviceMemory の metaClass は KPI に無いので、型は IOMemoryDescriptor で確かめる (置いたのは IODeviceMemory だけ) */
	for (unsigned int i = 0; i < array->getCount(); i++) {
		IOMemoryDescriptor *range = OSDynamicCast(IOMemoryDescriptor, array->getObject(i));
		if (range != nullptr && reg == (range->getTag() & 0xff)) {
			return (IODeviceMemory *)range;
		}
	}
	return nullptr;
}

IOMemoryMap *
YdkPCIDevice::mapDeviceMemoryWithRegister(UInt8 reg, IOOptionBits options)
{
	IODeviceMemory *range = getDeviceMemoryWithRegister(reg);
	return range != nullptr ? range->map(options) : nullptr;
}

/* 設定空間: 自分の space だけ。ほかは無い装置 (全部 1) */
UInt32 YdkPCIDevice::configRead32(IOPCIAddressSpace, UInt8 offset) { return ydk_gpu_cfg_read(offset, 4); }
void YdkPCIDevice::configWrite32(IOPCIAddressSpace, UInt8 offset, UInt32 data) { ydk_gpu_cfg_write(offset, 4, data); }
UInt16 YdkPCIDevice::configRead16(IOPCIAddressSpace, UInt8 offset) { return (UInt16)ydk_gpu_cfg_read(offset, 2); }
void YdkPCIDevice::configWrite16(IOPCIAddressSpace, UInt8 offset, UInt16 data) { ydk_gpu_cfg_write(offset, 2, data); }
UInt8 YdkPCIDevice::configRead8(IOPCIAddressSpace, UInt8 offset) { return (UInt8)ydk_gpu_cfg_read(offset, 1); }
void YdkPCIDevice::configWrite8(IOPCIAddressSpace, UInt8 offset, UInt8 data) { ydk_gpu_cfg_write(offset, 1, data); }

UInt32
YdkPCIDevice::setConfigBits(UInt8 offset, UInt32 mask, UInt32 value)
{
	UInt32 bits = ydk_gpu_cfg_read(offset, 4);
	UInt32 was = bits & mask;
	bits = (bits & ~mask) | (value & mask);
	ydk_gpu_cfg_write(offset, 4, bits);
	return was;
}

bool
YdkPCIDevice::setMemoryEnable(bool enable)
{
	return setConfigBits(kIOPCIConfigCommand, kIOPCICommandMemorySpace, enable ? kIOPCICommandMemorySpace : 0) != 0;
}

bool
YdkPCIDevice::setIOEnable(bool enable, bool)
{
	(void)enable;
	return false; /* I/O の空間は無い */
}

bool
YdkPCIDevice::setBusMasterEnable(bool enable)
{
	return setConfigBits(kIOPCIConfigCommand, kIOPCICommandBusLead, enable ? kIOPCICommandBusLead : 0) != 0;
}

/* capability の一覧 (0x34 から) をたどる */
UInt32
YdkPCIDevice::findPCICapability(UInt8 capabilityID, UInt8 *offset)
{
	UInt8 at = (UInt8)(ydk_gpu_cfg_read(0x34, 1) & 0xfc);
	for (int n = 0; at != 0 && n < 48; n++) {
		UInt32 head = ydk_gpu_cfg_read(at, 4);
		if ((head & 0xff) == capabilityID) {
			if (offset != nullptr) {
				*offset = at;
			}
			return head;
		}
		at = (UInt8)((head >> 8) & 0xfc);
	}
	if (offset != nullptr) {
		*offset = 0;
	}
	return 0;
}

UInt32
YdkPCIDevice::extendedFindPCICapability(UInt32 capabilityID, IOByteCount *offset)
{
	UInt8 at = 0;
	UInt32 head = capabilityID < 0x100 ? findPCICapability((UInt8)capabilityID, &at) : 0;
	if (offset != nullptr) {
		*offset = at;
	}
	return head;
}

IOReturn
YdkPCIDevice::configureInterrupts(UInt32 interruptType, UInt32 numRequired, UInt32 numRequested, IOOptionBits options)
{
	(void)numRequested;
	(void)options;
	if ((interruptType == kIOInterruptTypePCIMessaged || interruptType == kIOInterruptTypePCIMessagedX) && numRequired <= 1) {
		return kIOReturnSuccess;
	}
	return kIOReturnUnsupported;
}

/*
 * IOPCIDevice の vtable の欄 16〜21: 外の kext の見出しでは予備の欄 (_RESERVEDIOPCIDevice16〜21) だが、IOPCIFamily の中
 * (__IOPCIDEVICE_INTERNAL__) では 1 引数の configRead32 / configRead16 / configRead8 / configWrite32 / configWrite16 /
 * configWrite8 がこの順で入る (IOPCIDevice.h)。ソースから作った IOPCIFamily はこの予備の名前を書き出さないので、子の
 * vtable が引くその名前を、本来の引数の形 (this、offset[, data]) でここに置く。IOPCIFamily の中からこの欄が呼ばれても
 * 設定空間に届く
 */
extern "C" {
UInt32 ydk_pci_slot16(IOPCIDevice *, UInt8 offset) __asm("__ZN11IOPCIDevice22_RESERVEDIOPCIDevice16Ev");
UInt16 ydk_pci_slot17(IOPCIDevice *, UInt8 offset) __asm("__ZN11IOPCIDevice22_RESERVEDIOPCIDevice17Ev");
UInt8 ydk_pci_slot18(IOPCIDevice *, UInt8 offset) __asm("__ZN11IOPCIDevice22_RESERVEDIOPCIDevice18Ev");
void ydk_pci_slot19(IOPCIDevice *, UInt8 offset, UInt32 data) __asm("__ZN11IOPCIDevice22_RESERVEDIOPCIDevice19Ev");
void ydk_pci_slot20(IOPCIDevice *, UInt8 offset, UInt16 data) __asm("__ZN11IOPCIDevice22_RESERVEDIOPCIDevice20Ev");
void ydk_pci_slot21(IOPCIDevice *, UInt8 offset, UInt8 data) __asm("__ZN11IOPCIDevice22_RESERVEDIOPCIDevice21Ev");
UInt32 ydk_pci_slot16(IOPCIDevice *, UInt8 offset) { return ydk_gpu_cfg_read(offset, 4); }
UInt16 ydk_pci_slot17(IOPCIDevice *, UInt8 offset) { return (UInt16)ydk_gpu_cfg_read(offset, 2); }
UInt8 ydk_pci_slot18(IOPCIDevice *, UInt8 offset) { return (UInt8)ydk_gpu_cfg_read(offset, 1); }
void ydk_pci_slot19(IOPCIDevice *, UInt8 offset, UInt32 data) { ydk_gpu_cfg_write(offset, 4, data); }
void ydk_pci_slot20(IOPCIDevice *, UInt8 offset, UInt16 data) { ydk_gpu_cfg_write(offset, 2, data); }
void ydk_pci_slot21(IOPCIDevice *, UInt8 offset, UInt8 data) { ydk_gpu_cfg_write(offset, 1, data); }
}

bool YdkPCIDevice::hasPCIPowerManagement(IOOptionBits) { return false; }
IOReturn YdkPCIDevice::enablePCIPowerManagement(IOOptionBits) { return kIOReturnUnsupported; }
IOReturn YdkPCIDevice::saveDeviceState(IOOptionBits) { return kIOReturnSuccess; }
IOReturn YdkPCIDevice::restoreDeviceState(IOOptionBits) { return kIOReturnSuccess; }
IOReturn YdkPCIDevice::requestProbe(IOOptionBits) { return kIOReturnUnsupported; }

/* ------------------------------------------------------------------------------------------------ */

class YdkPCIBridge : public IOPCIBridge {
	OSDeclareDefaultStructors(YdkPCIBridge);
	YdkPCIDevice *nub_ = nullptr;
	YdkPCIInterruptController *ic_ = nullptr;

public:
	IOService *probe(IOService *provider, SInt32 *score) APPLE_KEXT_OVERRIDE;
	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	IODeviceMemory *ioDeviceMemory(void) APPLE_KEXT_OVERRIDE;
	UInt32 configRead32(IOPCIAddressSpace space, UInt8 offset) APPLE_KEXT_OVERRIDE;
	void configWrite32(IOPCIAddressSpace space, UInt8 offset, UInt32 data) APPLE_KEXT_OVERRIDE;
	UInt16 configRead16(IOPCIAddressSpace space, UInt8 offset) APPLE_KEXT_OVERRIDE;
	void configWrite16(IOPCIAddressSpace space, UInt8 offset, UInt16 data) APPLE_KEXT_OVERRIDE;
	UInt8 configRead8(IOPCIAddressSpace space, UInt8 offset) APPLE_KEXT_OVERRIDE;
	void configWrite8(IOPCIAddressSpace space, UInt8 offset, UInt8 data) APPLE_KEXT_OVERRIDE;
	IOPCIAddressSpace getBridgeSpace(void) APPLE_KEXT_OVERRIDE;
	IOReturn setLinkSpeed(tIOPCILinkSpeed linkSpeed, bool retrain) APPLE_KEXT_OVERRIDE;
	IOReturn getLinkSpeed(tIOPCILinkSpeed *linkSpeed) APPLE_KEXT_OVERRIDE;
	IOReturn getNubResources(IOService *nub) APPLE_KEXT_OVERRIDE;
	void probeBus(IOService *provider, UInt8 busNum) APPLE_KEXT_OVERRIDE;
	bool configure(IOService *provider) APPLE_KEXT_OVERRIDE;
	bool matchNubWithPropertyTable(IOService *nub, OSDictionary *table, SInt32 *score) APPLE_KEXT_OVERRIDE;

private:
	static bool isOurs(IOPCIAddressSpace space);
	static bool matchKeysLive(const char *keys, UInt32 defaultMask, UInt8 reg);
	bool publishDevice(void);
};

OSDefineMetaClassAndStructors(YdkPCIBridge, IOPCIBridge);

bool
YdkPCIBridge::isOurs(IOPCIAddressSpace space)
{
	return space.s.busNum == YDK_BUS && space.s.deviceNum == 0 && space.s.functionNum == 0;
}

IOService *
YdkPCIBridge::probe(IOService *provider, SInt32 *score)
{
	if (!ydk_gpu_present()) {
		return nullptr; /* Metal の門 (ydk_gpu=1) とホストの装置が揃わない起動では何もしない */
	}
	return IOService::probe(provider, score);
}

bool
YdkPCIBridge::start(IOService *provider)
{
	/* IOPCIBridge::start (構成の自動化、電源の管理、ACPI) は通さない */
	if (!ydk_gpu_present() || !IOService::start(provider)) {
		return false;
	}
	if (!publishDevice()) {
		IOLog("YdkPCI: could not publish the GPU nub\n");
		IOService::stop(provider);
		return false;
	}
	registerService();
	return true;
}

bool
YdkPCIBridge::publishDevice(void)
{
	uint64_t bars[4];
	ydk_gpu_bars(bars);
	uint32_t ids = ydk_gpu_cfg_read(0, 4);
	if (ids != 0x52471234u) {
		IOLog("YdkPCI: the host's device answered %#x, not 1234:5247\n", ids);
		return false;
	}

	/* 割り込みの controller を名前で出す (nub の IOInterruptControllers が指す) */
	ic_ = OSTypeAlloc(YdkPCIInterruptController);
	if (ic_ == nullptr || !ic_->init()) {
		return false;
	}
	const OSSymbol *icName = OSSymbol::withCString(YDK_IC_NAME);
	getPlatform()->registerInterruptController((OSSymbol *)icName, ic_);

	IOPCIAddressSpace sp;
	sp.bits = 0;
	sp.s.busNum = YDK_BUS;
	nub_ = OSTypeAlloc(YdkPCIDevice);
	if (nub_ == nullptr || !nub_->initWith(this, sp)) {
		icName->release();
		return false;
	}

	/* 名前と、IOPCIFamily の matching (IOPCIPrimaryMatch) と ioreg が見る欄 */
	nub_->setName("display");
	uint32_t vendor = 0x1234, device = 0x5247, cls = 0x038000, rev = 0, svid = 0, sdid = 0;
	nub_->setProperty("vendor-id", &vendor, 4);
	nub_->setProperty("device-id", &device, 4);
	nub_->setProperty("class-code", &cls, 4);
	nub_->setProperty("revision-id", &rev, 4);
	nub_->setProperty("subsystem-vendor-id", &svid, 4);
	nub_->setProperty("subsystem-id", &sdid, 4);
	uint32_t reg[5] = {(uint32_t)YDK_BUS << 16, 0, 0, 0, 0};
	nub_->setProperty("reg", reg, sizeof(reg));
	nub_->setProperty("model", "yadokari-xnu reims-graphics");
	nub_->setProperty("IOPCIResourced", kOSBooleanTrue);
	nub_->setLocation("0");

	/* BAR の IODeviceMemory (タグは BAR の設定空間の位置。IOPCIDevice::getDeviceMemoryWithRegister がタグで引く) */
	OSArray *mem = OSArray::withCapacity(2);
	IODeviceMemory *bar0 = IODeviceMemory::withRange((IOPhysicalAddress)bars[0], (IOPhysicalLength)bars[1]);
	IODeviceMemory *bar2 = IODeviceMemory::withRange((IOPhysicalAddress)bars[2], (IOPhysicalLength)bars[3]);
	if (mem == nullptr || bar0 == nullptr || bar2 == nullptr) {
		icName->release();
		return false;
	}
	bar0->setTag(kIOPCIConfigBaseAddress0);
	bar2->setTag(kIOPCIConfigBaseAddress2);
	mem->setObject(bar0);
	mem->setObject(bar2);
	nub_->setDeviceMemory(mem);
	bar0->release();
	bar2->release();
	mem->release();

	/* 割り込み: ベクター 1 本 (source 0) をこちらの controller に */
	OSArray *ctrls = OSArray::withCapacity(1);
	OSArray *specs = OSArray::withCapacity(1);
	uint32_t vec = 0;
	OSData *spec = OSData::withBytes(&vec, sizeof(vec));
	ctrls->setObject(icName);
	specs->setObject(spec);
	nub_->setProperty(gIOInterruptControllersKey, ctrls);
	nub_->setProperty(gIOInterruptSpecifiersKey, specs);
	spec->release();
	ctrls->release();
	specs->release();
	icName->release();

	if (!nub_->attach(this)) {
		return false;
	}
	IOLog("YdkPCI: published 1234:5247 (BAR 0 %#llx +%#llx, BAR 2 %#llx +%#llx)\n", bars[0], bars[1], bars[2], bars[3]);
	nub_->registerService();
	return true;
}

IODeviceMemory *YdkPCIBridge::ioDeviceMemory(void) { return nullptr; }

UInt32
YdkPCIBridge::configRead32(IOPCIAddressSpace space, UInt8 offset)
{
	return isOurs(space) ? ydk_gpu_cfg_read(offset, 4) : 0xffffffffu;
}

void
YdkPCIBridge::configWrite32(IOPCIAddressSpace space, UInt8 offset, UInt32 data)
{
	if (isOurs(space)) {
		ydk_gpu_cfg_write(offset, 4, data);
	}
}

UInt16
YdkPCIBridge::configRead16(IOPCIAddressSpace space, UInt8 offset)
{
	return isOurs(space) ? (UInt16)ydk_gpu_cfg_read(offset, 2) : 0xffff;
}

void
YdkPCIBridge::configWrite16(IOPCIAddressSpace space, UInt8 offset, UInt16 data)
{
	if (isOurs(space)) {
		ydk_gpu_cfg_write(offset, 2, data);
	}
}

UInt8
YdkPCIBridge::configRead8(IOPCIAddressSpace space, UInt8 offset)
{
	return isOurs(space) ? (UInt8)ydk_gpu_cfg_read(offset, 1) : 0xff;
}

void
YdkPCIBridge::configWrite8(IOPCIAddressSpace space, UInt8 offset, UInt8 data)
{
	if (isOurs(space)) {
		ydk_gpu_cfg_write(offset, 1, data);
	}
}

IOPCIAddressSpace
YdkPCIBridge::getBridgeSpace(void)
{
	IOPCIAddressSpace sp;
	sp.bits = 0;
	sp.s.busNum = YDK_BUS;
	return sp;
}

IOReturn YdkPCIBridge::setLinkSpeed(tIOPCILinkSpeed, bool) { return kIOReturnUnsupported; }
IOReturn YdkPCIBridge::getLinkSpeed(tIOPCILinkSpeed *) { return kIOReturnUnsupported; }
/*
 * IOPCIBridge の match (IOPCIMatch など) は nub の savedConfig (構成の自動化が作る設定空間の写し) を読むが、こちらの nub
 * には無い。同じ書式 ("値&mask 値..."、16 進) で、ホストの設定空間を直に読んで比べる
 */
bool
YdkPCIBridge::matchKeysLive(const char *keys, UInt32 defaultMask, UInt8 reg)
{
	UInt32 v = ydk_gpu_cfg_read(reg & 0xfc, 4);
	while (*keys != '\0') {
		while (*keys == ' ') {
			keys++;
		}
		if (*keys == '\0') {
			break;
		}
		const char *next = keys;
		UInt64 value = 0, mask = defaultMask;
		for (; (*next >= '0' && *next <= '9') || (*next >= 'a' && *next <= 'f') || (*next >= 'A' && *next <= 'F') || *next == 'x' || *next == 'X'; next++) {
			if (*next == 'x' || *next == 'X') {
				value = 0;
				continue;
			}
			value = value * 16 + (UInt64)(*next <= '9' ? *next - '0' : (*next | 0x20) - 'a' + 10);
		}
		if (next == keys) {
			break;
		}
		while (*next == ' ') {
			next++;
		}
		if (*next == '&') {
			next++;
			mask = 0;
			for (; (*next >= '0' && *next <= '9') || (*next >= 'a' && *next <= 'f') || (*next >= 'A' && *next <= 'F') || *next == 'x' || *next == 'X'; next++) {
				if (*next == 'x' || *next == 'X') {
					mask = 0;
					continue;
				}
				mask = mask * 16 + (UInt64)(*next <= '9' ? *next - '0' : (*next | 0x20) - 'a' + 10);
			}
		}
		if (((UInt32)value & (UInt32)mask) == (v & (UInt32)mask)) {
			return true;
		}
		keys = next;
	}
	return false;
}

bool
YdkPCIBridge::matchNubWithPropertyTable(IOService *nub, OSDictionary *table, SInt32 *score)
{
	(void)nub;
	(void)score;
	struct key {
		const char *name;
		UInt8 regs[2];
		UInt32 mask;
	};
	static const key keys[] = {
		{kIOPCIMatchKey, {kIOPCIConfigVendorID, kIOPCIConfigSubSystemVendorID}, 0xffffffff},
		{kIOPCIPrimaryMatchKey, {kIOPCIConfigVendorID, 0xff}, 0xffffffff},
		{kIOPCISecondaryMatchKey, {kIOPCIConfigSubSystemVendorID, 0xff}, 0xffffffff},
		{kIOPCIClassMatchKey, {kIOPCIConfigRevisionID, 0xff}, 0xffffff00},
	};
	for (const key &k : keys) {
		OSString *prop = OSDynamicCast(OSString, table->getObject(k.name));
		if (prop == nullptr) {
			continue;
		}
		bool m = false;
		for (int i = 0; i < 2 && !m && k.regs[i] != 0xff; i++) {
			m = matchKeysLive(prop->getCStringNoCopy(), k.mask, k.regs[i]);
		}
		if (!m) {
			return false;
		}
	}
	return true;
}

IOReturn YdkPCIBridge::getNubResources(IOService *) { return kIOReturnSuccess; }
void YdkPCIBridge::probeBus(IOService *, UInt8) {}
bool YdkPCIBridge::configure(IOService *) { return true; }
