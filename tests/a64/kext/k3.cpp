/*
 * SPDX-License-Identifier: MIT
 *
 * arm64e の kext の試験 K3: IOService の子クラス。IOResources にマッチして start が呼ばれる (x86_64 の IOKit が arm64 の
 * クラスの metaclass の alloc、init、probe、start を仮想関数で呼ぶ。vtable の並びの違いは変換器が直す。src/xnu-arch/a64k_ydk.c)。
 * start では、親の start を呼び (x86_64)、provider の仮想関数 (getName) と自分の仮想関数 (value) を呼び、自分のフィールドが
 * 親の start と registerService の後も壊れていないことを確かめる (arm64 と x86_64 で IOService の大きさが同じこと)
 */
#include <IOKit/IOLib.h>
#include "k3.h"


OSDefineMetaClassAndStructors(YdkA64K3, IOService);

int
YdkA64K3::value()
{
	return 40 + ++k3_calls;
}

bool
YdkA64K3::start(IOService *provider)
{
	k3_magic = 0x6b33a64b33a64ull;
	if (!IOService::start(provider)) {
		return false;
	}
	int v = value();
	registerService();
	/* bool を返す x86_64 の関数 (false の時、eax の上位が汚れていても arm64 で偽と読めること) */
	bool inactive = provider->isInactive(), inplane = provider->inPlane(gIOServicePlane);
	IOLog("ydk_a64k_test: k3 start provider=%s value=%d inactive=%d inplane=%d magic=%s retain=%d\n", provider->getName(), v, inactive, inplane,
	    k3_magic == 0x6b33a64b33a64ull ? "ok" : "壊れた", getRetainCount());
	return true;
}

void
YdkA64K3::stop(IOService *provider)
{
	IOLog("ydk_a64k_test: k3 stop calls=%d\n", k3_calls);
	IOService::stop(provider);
}

/* kmod の start と stop (C++ の kext はふつう空。クラスは IOKit のマッチングで動く) */
extern "C" kern_return_t k3_start(kmod_info_t *ki, void *data);
extern "C" kern_return_t k3_stop(kmod_info_t *ki, void *data);
extern "C" kern_return_t
k3_start(kmod_info_t *ki, void *data)
{
	return KERN_SUCCESS;
}
extern "C" kern_return_t
k3_stop(kmod_info_t *ki, void *data)
{
	return KERN_SUCCESS;
}
