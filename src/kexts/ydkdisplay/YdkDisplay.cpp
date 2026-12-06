/*
 * SPDX-License-Identifier: MIT
 *
 * yadokari-xnu の画面の口の kext (com.yadokari.driver.YdkDisplay)。
 *
 * GPU の無い yadokari-xnu では、起動の画面 (ydkd-xnu の --fb。arch 層が boot_args の Video に載せる) を、
 * IOGraphicsFamily の中の IOBootFramebuffer (getConsoleInfo の framebuffer をそのまま使う IOFramebuffer) で見せる。
 * IOBootFramebuffer の probe は、相手 (provider) に "AAPL,boot-display" があることを求める。本物の Intel Mac では
 * EFI が起動の画面を出した GPU の PCI の装置にこれを付けるが、ここには PCI の装置が無い。
 *
 * YdkBootDisplay が IOResources に合わせて起動し、起動の画面があれば自分に "AAPL,boot-display" を付けて
 * registerService する。その上に IOBootFramebuffer が載る (その personality はこの kext の Info.plist にあり、
 * CFBundleIdentifier が com.apple.iokit.IOGraphicsFamily なので、合った時に IOGraphicsFamily が読み込まれる。
 * IOGraphicsFamily は KDK の出来合いのものを書き換えずに使う)
 */
#include <IOKit/IOService.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <pexpert/pexpert.h>

/* arch 層 (src/xnu-arch/gpu_ydk.c。com.apple.kpi.libkern の symbol set): GPU の装置があって Metal の門 (ydk_gpu=1) が開いているか */
extern "C" int ydk_gpu_present(void);

class YdkBootDisplay : public IOService {
	OSDeclareDefaultStructors(YdkBootDisplay);
public:
	virtual bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
private:
	static bool published(void *target, void *ref, IOService *svc, IONotifier *notifier);
};

OSDefineMetaClassAndStructors(YdkBootDisplay, IOService);

bool
YdkBootDisplay::start(IOService *provider)
{
	if (!IOService::start(provider)) {
		return false;
	}
	PE_Video v;
	bzero(&v, sizeof(v));
	if (getPlatform()->getConsoleInfo(&v) != kIOReturnSuccess || v.v_baseAddr == 0) {
		IOLog("YdkBootDisplay: 起動の画面が無い (--fb なし)\n");
		return false;
	}
	IOLog("YdkBootDisplay: 起動の画面 %lux%lu、%lu ビット、1 行 %lu バイト、物理番地 %#lx\n", v.v_width, v.v_height,
	    v.v_depth, v.v_rowBytes, v.v_baseAddr);
	/* 画面の部品が出たら記録する (ioreg の無い所でも、IOFramebuffer ができたかを起動の記録で確かめるため) */
	static const char *const watch[] = {"IOFramebuffer", "IODisplay", "IODisplayConnect", "IODisplayWrangler"};
	for (const char *cls : watch) {
		OSDictionary *m = serviceMatching(cls);
		if (m) {
			(void)addMatchingNotification(gIOFirstPublishNotification, m, published, this, NULL, 0);
			m->release();
		}
	}
	/*
	 * GPU (reims-graphics。Metal の段 1) のある起動では、起動の画面の IOBootFramebuffer を出さない。出すと macOS には
	 * 画面が 2 つになり、主の画面 (ログイン画面、Dock、窓) が display pipe の無い起動の画面の側に置かれ、GPU の画面には
	 * 壁紙とメニューバーだけが出た (g11f)。GPU の kext (ReimsGraphics) が起動の画面を受け継いで主の画面になる
	 */
	if (ydk_gpu_present()) {
		IOLog("YdkBootDisplay: GPU があるので起動の画面 (IOBootFramebuffer) は出さない\n");
		return true;
	}
	setName("display");
	setProperty("AAPL,boot-display", kOSBooleanTrue);
	registerService();
	return true;
}

bool
YdkBootDisplay::published(void *target, void *ref, IOService *svc, IONotifier *notifier)
{
	(void)target;
	(void)ref;
	(void)notifier;
	IOService *p = svc->getProvider();
	IOLog("YdkBootDisplay: %s (%s) が出た。provider %s (%s)\n", svc->getName(), svc->getMetaClass()->getClassName(),
	    p ? p->getName() : "-", p ? p->getMetaClass()->getClassName() : "-");
	return true;
}
