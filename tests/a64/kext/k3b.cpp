/*
 * SPDX-License-Identifier: MIT
 *
 * arm64e の kext の試験 K3b: 別の arm64 の kext (K3、com.yadokari.a64.k3) の YdkA64K3 を継ぐ (x86_64 の YdkTestA/B と同じ形)。
 * value() を上書きする。K3 の start (親。arm64 の別の kext の中) が value() を仮想関数で呼ぶと、こちらの上書きが呼ばれるはず (142)。
 * 自分の start は親の start を (親の vtable から) 呼び、親のフィールドとこちらのフィールドが壊れていないことを確かめる
 */
#include <IOKit/IOLib.h>
#include "k3.h"

class YdkA64K3B : public YdkA64K3 {
	OSDeclareDefaultStructors(YdkA64K3B);

public:
	virtual bool start(IOService *provider) override;
	virtual int value() override;

private:
	uint32_t k3b_magic;
};

OSDefineMetaClassAndStructors(YdkA64K3B, YdkA64K3);

int
YdkA64K3B::value()
{
	return 100 + ++k3_calls + 40;
}

bool
YdkA64K3B::start(IOService *provider)
{
	k3b_magic = 0x3b3b3b3b;
	if (!YdkA64K3::start(provider)) {
		return false;
	}
	IOLog("ydk_a64k_test: k3b start provider=%s value=%d calls=%d magic=%s/%s class=%s\n", provider->getName(), value(), k3_calls,
	    k3_magic == 0x6b33a64b33a64ull ? "ok" : "壊れた", k3b_magic == 0x3b3b3b3b ? "ok" : "壊れた", getMetaClass()->getClassName());
	return true;
}

extern "C" kern_return_t k3b_start(kmod_info_t *ki, void *data);
extern "C" kern_return_t k3b_stop(kmod_info_t *ki, void *data);
extern "C" kern_return_t
k3b_start(kmod_info_t *ki, void *data)
{
	return KERN_SUCCESS;
}
extern "C" kern_return_t
k3b_stop(kmod_info_t *ki, void *data)
{
	return KERN_SUCCESS;
}
