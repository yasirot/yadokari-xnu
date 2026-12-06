/*
 * SPDX-License-Identifier: MIT
 *
 * C++ の kext の試験 (B): 別の kext の YdkTestA の子クラス。value() を上書きする (kxld が A の vtable を
 * 継いで B の vtable を作る)。A の start が B の value() を呼べば、ydktest: YdkTestB start value=42 と出る
 */
#include "../ydktesta/YdkTestA.h"

class YdkTestB : public YdkTestA {
	OSDeclareDefaultStructors(YdkTestB);
public:
	virtual int value() APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(YdkTestB, YdkTestA);

int
YdkTestB::value()
{
	return 42;
}
