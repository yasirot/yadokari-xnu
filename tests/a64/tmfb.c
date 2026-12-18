/*
 * SPDX-License-Identifier: MIT
 *
 * IOMobileFramebuffer.framework (arm64 の共有キャッシュ) から、カーネルの IOMobileFramebuffer (reims の画面の本体の試し
 * tests/a64/kext/ydkfb.cpp) を開いて、画面の大きさを聞き、IOSurface を 1 枚作って 1 回 swap する。WindowServer の代わりに、
 * ユーザーランドから何がどう呼ばれるかを見る。tests/a64/build-dyn.sh が作る (A64_DYN=tmfb)
 */
#include <stddef.h>
#include <stdint.h>
int printf(const char *fmt, ...);
unsigned int sleep(unsigned int s);
uint64_t mach_absolute_time(void);

typedef void *IOMobileFramebufferRef;
typedef void *IOSurfaceRef;
typedef const void *CFTypeRef;
typedef struct {
	double width, height;
} CGSize;
typedef struct {
	double x, y, w, h;
} CGRect;
int IOMobileFramebufferGetMainDisplay(IOMobileFramebufferRef *fb);
int IOMobileFramebufferOpen(unsigned int service, unsigned int task, unsigned int type, IOMobileFramebufferRef *fb);
/* IOKit (GetMainDisplay が見つけない時に、何が見えているかを出す) */
CFTypeRef IOServiceMatching(const char *name);
int IOServiceGetMatchingServices(unsigned int port, CFTypeRef matching, unsigned int *iter);
unsigned int IOIteratorNext(unsigned int iter);
int IOObjectGetClass(unsigned int obj, char *name);
unsigned int IORegistryEntryFromPath(unsigned int port, const char *path);
int IORegistryEntryGetChildIterator(unsigned int entry, const char *plane, unsigned int *iter);
int IORegistryEntryGetName(unsigned int entry, char *name);
extern unsigned int mach_task_self_;
int IOMobileFramebufferGetDisplaySize(IOMobileFramebufferRef fb, CGSize *size);
unsigned int IOMobileFramebufferGetServiceObject(IOMobileFramebufferRef fb);
int IOMobileFramebufferSwapBegin(IOMobileFramebufferRef fb, int *token);
int IOMobileFramebufferSwapSetLayer(IOMobileFramebufferRef fb, int layer, IOSurfaceRef surface, CGRect src, CGRect dst, int flags);
int IOMobileFramebufferSwapEnd(IOMobileFramebufferRef fb);
/* 3 番目は待ち方 (0〜4。family の swap_wait_gated)。待つ時間ではない */
int IOMobileFramebufferSwapWait(IOMobileFramebufferRef fb, int token, int mode);

/* CoreFoundation と IOSurface */
extern const void *kCFTypeDictionaryKeyCallBacks, *kCFTypeDictionaryValueCallBacks;
CFTypeRef CFDictionaryCreateMutable(CFTypeRef alloc, long cap, const void *kcb, const void *vcb);
void CFDictionarySetValue(CFTypeRef d, CFTypeRef k, CFTypeRef v);
CFTypeRef CFNumberCreate(CFTypeRef alloc, long type, const void *p);
extern CFTypeRef kIOSurfaceWidth, kIOSurfaceHeight, kIOSurfaceBytesPerElement, kIOSurfacePixelFormat;
IOSurfaceRef IOSurfaceCreate(CFTypeRef props);
int IOSurfaceLock(IOSurfaceRef s, uint32_t opts, uint32_t *seed);
int IOSurfaceUnlock(IOSurfaceRef s, uint32_t opts, uint32_t *seed);
void *IOSurfaceGetBaseAddress(IOSurfaceRef s);
size_t IOSurfaceGetBytesPerRow(IOSurfaceRef s);
uint32_t IOSurfaceGetID(IOSurfaceRef s);

static CFTypeRef num(int v)
{
	return CFNumberCreate(NULL, 9 /* kCFNumberIntType */, &v);
}

int main(void)
{
	IOMobileFramebufferRef fb = NULL;
	int r = IOMobileFramebufferGetMainDisplay(&fb);
	printf("tmfb: GetMainDisplay %#x fb=%p\n", r, fb);
	if (fb == NULL) {
		char n[128];
		unsigned int it = 0, o, first = 0;
		unsigned int arm = IORegistryEntryFromPath(0, "IODeviceTree:/arm-io");
		printf("tmfb: IODeviceTree:/arm-io %#x\n", arm);
		if (arm && IORegistryEntryGetChildIterator(arm, "IODeviceTree", &it) == 0)
			while ((o = IOIteratorNext(it)) != 0) {
				IORegistryEntryGetName(o, n);
				printf("tmfb:   子 %s\n", n);
			}
		r = IOServiceGetMatchingServices(0, IOServiceMatching("IOMobileFramebuffer"), &it);
		printf("tmfb: IOMobileFramebuffer のサービス %#x\n", r);
		while (r == 0 && (o = IOIteratorNext(it)) != 0) {
			IOObjectGetClass(o, n);
			printf("tmfb:   %#x %s\n", o, n);
			if (!first)
				first = o;
		}
		if (first) {
			r = IOMobileFramebufferOpen(first, mach_task_self_, 0, &fb);
			printf("tmfb: Open %#x fb=%p\n", r, fb);
		}
	}
	if (fb == NULL)
		return 1;
	printf("tmfb: service %#x\n", IOMobileFramebufferGetServiceObject(fb));
	CGSize s = {0, 0};
	r = IOMobileFramebufferGetDisplaySize(fb, &s);
	printf("tmfb: GetDisplaySize %#x %.0fx%.0f\n", r, s.width, s.height);
	int w = (int)s.width, h = (int)s.height;
	CFTypeRef d = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	CFDictionarySetValue(d, kIOSurfaceWidth, num(w));
	CFDictionarySetValue(d, kIOSurfaceHeight, num(h));
	CFDictionarySetValue(d, kIOSurfaceBytesPerElement, num(4));
	CFDictionarySetValue(d, kIOSurfacePixelFormat, num(0x42475241 /* 'BGRA' */));
	IOSurfaceRef surf = IOSurfaceCreate(d);
	printf("tmfb: IOSurfaceCreate %p id=%u\n", surf, surf ? IOSurfaceGetID(surf) : 0);
	if (surf == NULL)
		return 1;
	IOSurfaceLock(surf, 0, NULL);
	uint8_t *p = IOSurfaceGetBaseAddress(surf);
	size_t bpr = IOSurfaceGetBytesPerRow(surf);
	for (int y = 0; y < h; y++)
		for (int x = 0; x < w; x++) {
			uint32_t *px = (uint32_t *)(p + (size_t)y * bpr) + x;
			*px = 0xff000000u | ((uint32_t)(x * 255 / w) << 16) | ((uint32_t)(y * 255 / h) << 8) | 0x80; /* 赤は横、緑は縦 */
		}
	IOSurfaceUnlock(surf, 0, NULL);
	int token = 0;
	r = IOMobileFramebufferSwapBegin(fb, &token);
	printf("tmfb: SwapBegin %#x token=%d\n", r, token);
	CGRect rc = {0, 0, w, h};
	r = IOMobileFramebufferSwapSetLayer(fb, 0, surf, rc, rc, 0);
	printf("tmfb: SwapSetLayer %#x\n", r);
	r = IOMobileFramebufferSwapEnd(fb);
	printf("tmfb: SwapEnd %#x\n", r);
	uint64_t t0 = mach_absolute_time();
	r = IOMobileFramebufferSwapWait(fb, token, 0);
	printf("tmfb: SwapWait %#x (%llu から %llu)\n", r, (unsigned long long)t0, (unsigned long long)mach_absolute_time());
	/* 窓を写す間 (kextgpu.ps1 は 5 秒ごとに写す)、画面を開いたままにする */
	sleep(12);
	return 0;
}