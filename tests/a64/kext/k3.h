/*
 * SPDX-License-Identifier: MIT
 *
 * arm64e の kext の試験 K3 のクラス (k3.cpp)。K3b (k3b.cpp。別の arm64 の kext) がこれを継ぐ
 */
#pragma once
#include <IOKit/IOService.h>

class YdkA64K3 : public IOService {
	OSDeclareDefaultStructors(YdkA64K3);

public:
	virtual bool start(IOService *provider) override;
	virtual void stop(IOService *provider) override;
	virtual int value();

protected:
	uint64_t k3_magic;
	int k3_calls;
};