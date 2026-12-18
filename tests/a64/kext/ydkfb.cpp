/*
 * SPDX-License-Identifier: MIT
 *
 * reims の画面の本体の試し (段 K4): Apple の arm64e の IOMobileGraphicsFamily の IOMobileFramebuffer を継ぐ arm64e の kext。
 * IOMobileFramebuffer の宣言は仮のもの (fbgen.py が family の vtable から作る mfb_base.h)。純粋仮想の 80 枠を全部実装し、
 * 名前 (DCP の IOMobileFramebufferAP の同じ枠の名前。ydk_fb_names.h) で答え方を選ぶ: 画面の大きさなどは 1920x1200 と答え、
 * swap は番号を配るだけ。ほかは記録して 0 (kIOReturnSuccess) を返す。ユーザーランド (IOMobileFramebuffer.framework、
 * WindowServer) が何をどの順に呼ぶかを見るためのもの。reims の画面へ写すのはこの後
 */
#include <IOKit/IOLib.h>
#include <kern/clock.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IODeviceTreeSupport.h>
#include "mfb_base.h"
#include "ydk_fb_names.h"

#define YDK_FB_W 1920
#define YDK_FB_H 1200

class YdkReimsFB : public IOMobileFramebuffer {
	OSDeclareDefaultStructors(YdkReimsFB);

public:
	virtual bool start(IOService *provider) override;
	virtual IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type, IOUserClient **handler) override;
#define YDK_DECL(k) virtual uint64_t ydk_p##k(uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e, uint64_t f) override;
	YDK_FB_PURE(YDK_DECL)
#undef YDK_DECL
	void attachNode();
	uint64_t handle(int slot, uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e, uint64_t f);

private:
	uint32_t ydk_swap_id;
	uint32_t ydk_logged;
	uint32_t ydk_dumped;
};

OSDefineMetaClassAndStructors(YdkReimsFB, IOMobileFramebuffer);

static const char *
ydk_fb_name(int slot)
{
	for (unsigned i = 0; i < sizeof ydk_fb_names / sizeof ydk_fb_names[0]; i++) {
		if (ydk_fb_names[i].slot == slot) {
			return ydk_fb_names[i].name;
		}
	}
	return "?";
}

static bool
ydk_is(const char *name, const char *method)
{
	/* "IOMobileFramebufferAP::<method>(" の形 */
	const char *p = name;
	while (*p && !(p[0] == ':' && p[1] == ':')) {
		p++;
	}
	if (*p == 0) {
		return false;
	}
	p += 2;
	size_t n = strlen(method);
	return strncmp(p, method, n) == 0 && p[n] == '(';
}

bool
YdkReimsFB::start(IOService *provider)
{
	IOLog("ydk_a64k_test: ydkfb start provider=%s\n", provider->getName());
	bool ok = IOMobileFramebuffer::start(provider);
	IOLog("ydk_a64k_test: ydkfb IOMobileFramebuffer::start が %d を返した\n", ok);
	if (ok) {
		attachNode();
		registerService();
	}
	return ok;
}

/*
 * 画面の節: arm64 の IOMobileFramebuffer.framework は IODeviceTree:/arm-io の子のうち device_type が display-subsystem のものを
 * 数え、その数の IOMobileFramebuffer のサービスを待つ。カーネルは ydk_a64=1 の時に空の /arm-io を置くので、自分の節を付ける
 * (reims の arm64e の ReimsGraphics の attachMobileNode と同じ形)
 */
void
YdkReimsFB::attachNode()
{
	IORegistryEntry *armIO = IORegistryEntry::fromPath("/arm-io", gIODTPlane);
	if (armIO == NULL) {
		IOLog("ydk_a64k_test: ydkfb /arm-io が無い\n");
		return;
	}
	static const char name[] = "ydk-display0", type[] = "display-subsystem";
	OSDictionary *props = OSDictionary::withCapacity(2);
	OSData *n = OSData::withBytes(name, sizeof(name)), *ty = OSData::withBytes(type, sizeof(type));
	IORegistryEntry *node = OSTypeAlloc(IORegistryEntry);
	bool ok = false;
	if (props && n && ty && node) {
		props->setObject("name", n);
		props->setObject("device_type", ty);
		if (node->init(props)) {
			node->setName(name);
			ok = node->attachToParent(armIO, gIODTPlane);
		}
	}
	IOLog("ydk_a64k_test: ydkfb IODeviceTree:/arm-io/%s を%s\n", name, ok ? "付けた" : "付けられない");
	OSSafeReleaseNULL(node);
	OSSafeReleaseNULL(ty);
	OSSafeReleaseNULL(n);
	OSSafeReleaseNULL(props);
	armIO->release();
}
/*
 * IOMobileFramebuffer (family の基底) は newUserClient を上書きしていない (DCP 版と Legacy が上書きする)。Legacy と同じく、
 * IOMobileFramebufferUserClient を作って initWithTask、attach、start する
 */
IOReturn
YdkReimsFB::newUserClient(task_t owningTask, void *securityID, UInt32 type, IOUserClient **handler)
{
	*handler = NULL;
	OSObject *o = OSMetaClass::allocClassWithName("IOMobileFramebufferUserClient");
	IOUserClient *uc = OSDynamicCast(IOUserClient, o);
	IOLog("ydk_a64k_test: ydkfb newUserClient type=%u uc=%p\n", (unsigned)type, uc);
	if (uc == NULL) {
		OSSafeReleaseNULL(o);
		return kIOReturnNoMemory;
	}
	if (!uc->initWithTask(owningTask, securityID, type, NULL) || !uc->attach(this)) {
		uc->release();
		return kIOReturnError;
	}
	if (!uc->start(this)) {
		IOLog("ydk_a64k_test: ydkfb IOMobileFramebufferUserClient の start が失敗した\n");
		uc->detach(this);
		uc->release();
		return kIOReturnError;
	}
	*handler = uc;
	return kIOReturnSuccess;
}

uint64_t
YdkReimsFB::handle(int slot, uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e, uint64_t f)
{
	const char *name = ydk_fb_name(slot);
	uint64_t r = 0;
	if (ydk_is(name, "display_width")) {
		r = YDK_FB_W;
	} else if (ydk_is(name, "display_height")) {
		r = YDK_FB_H;
	} else if (ydk_is(name, "get_display_size")) {
		if (a) {
			*(uint32_t *)a = YDK_FB_W;
		}
		if (b) {
			*(uint32_t *)b = YDK_FB_H;
		}
	} else if (ydk_is(name, "is_main_display")) {
		r = 1;
	} else if (ydk_is(name, "get_current_absolute_time")) {
		r = mach_absolute_time();
	} else if (ydk_is(name, "swap_start")) {
		if (a) {
			*(uint32_t *)a = ++ydk_swap_id;
		}
	} else if (ydk_is(name, "swap_get_current") || ydk_is(name, "swap_cancel_all_get_current")) {
		if (a) {
			*(uint32_t *)a = ydk_swap_id;
		}
	}
	if (ydk_is(name, "swap_submit") && a != 0 && ydk_dumped++ < 2) {
		/* IOMFBSwapRec の中身を記録する (形を調べる。Asahi Linux の dcp_swap と突き合わせる) */
		const uint32_t *w = (const uint32_t *)a;
		for (int i = 0; i < 0x300 / 4; i += 8) {
			IOLog("ydk_a64k_test: ydkfb swaprec +%#05x: %08x %08x %08x %08x %08x %08x %08x %08x\n", i * 4, w[i], w[i + 1], w[i + 2],
			    w[i + 3], w[i + 4], w[i + 5], w[i + 6], w[i + 7]);
		}
	}
	if (ydk_logged++ < 400) {
		IOLog("ydk_a64k_test: ydkfb %d %s (%#llx %#llx %#llx %#llx) → %#llx\n", slot, name, a, b, c, d, r);
	}
	return r;
}

#define YDK_IMPL(k)                                                                                                                \
	uint64_t YdkReimsFB::ydk_p##k(uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e, uint64_t f)                        \
	{                                                                                                                          \
		return handle(k, a, b, c, d, e, f);                                                                                  \
	}
YDK_FB_PURE(YDK_IMPL)

extern "C" kern_return_t ydkfb_start(kmod_info_t *ki, void *data);
extern "C" kern_return_t ydkfb_stop(kmod_info_t *ki, void *data);
extern "C" kern_return_t
ydkfb_start(kmod_info_t *ki, void *data)
{
	return KERN_SUCCESS;
}
extern "C" kern_return_t
ydkfb_stop(kmod_info_t *ki, void *data)
{
	return KERN_SUCCESS;
}
