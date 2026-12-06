/*
 * SPDX-License-Identifier: MIT
 *
 * yadokari-xnu の AppleUSBTDM の代わりの library kext (com.apple.driver.AppleUSBTDM の名前と版)。
 *
 * KDK の AppleKeyStore.kext が x86_64 でこの bundle に依存し、AppleTDMAKSServices (USB のターゲットディスクモードと
 * キーストアのやり取り) の metaClass、registerActionHandler、sendMessage を引く。AppleKeyStore は
 * serviceMatching("AppleTDMAKSServices") の公開を通知で待ち、来た時だけ使う。ここにはターゲットディスクモードが無く、
 * そのサービスを出さないので、クラスの形と記号だけを置く (呼ばれたら「無い」と答える)
 */
#include <IOKit/IOService.h>
#include <IOKit/IOLib.h>

class AppleTDMAKSServices : public IOService {
	OSDeclareDefaultStructors(AppleTDMAKSServices);
public:
	typedef void (*Action)(OSObject *, void *, void *, unsigned long long, void *, unsigned long long);
	IOReturn registerActionHandler(Action action);
	IOReturn sendMessage(void *msg, unsigned long long len, void *ctx, unsigned long long ctxlen, Action reply);
};

OSDefineMetaClassAndStructors(AppleTDMAKSServices, IOService);

IOReturn
AppleTDMAKSServices::registerActionHandler(Action)
{
	return kIOReturnUnsupported;
}

IOReturn
AppleTDMAKSServices::sendMessage(void *, unsigned long long, void *, unsigned long long, Action)
{
	return kIOReturnUnsupported;
}
