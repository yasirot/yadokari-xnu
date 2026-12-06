/*
 * SPDX-License-Identifier: MIT
 *
 * C++ の kext を kxld で読み込めるかの試験 (A): IOService の子クラス。仮想関数 value() を持ち、start で呼ぶ。
 * 別の kext (B、YdkTestB) が value() を上書きする。IOResources に合わせて起動する
 */
#include <IOKit/IOService.h>
#include <IOKit/IOLib.h>
#include "YdkTestA.h"

OSDefineMetaClassAndStructors(YdkTestA, IOService);

int
YdkTestA::value()
{
	return 7;
}

bool
YdkTestA::start(IOService *provider)
{
	if (!IOService::start(provider)) {
		return false;
	}
	IOLog("ydktest: %s start value=%d\n", getMetaClass()->getClassName(), value());
	registerService();
	return true;
}
