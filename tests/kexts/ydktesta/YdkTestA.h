/* SPDX-License-Identifier: MIT */
#ifndef YDKTESTA_H
#define YDKTESTA_H
#include <IOKit/IOService.h>

class YdkTestA : public IOService {
	OSDeclareDefaultStructors(YdkTestA);
public:
	virtual int value();
	virtual bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
};
#endif
