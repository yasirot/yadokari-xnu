#import <Metal/Metal.h>
#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#include <dlfcn.h>
#include <stdio.h>
static void svc(const char *cls) {
	io_iterator_t it = 0; kern_return_t k = IOServiceGetMatchingServices(0, IOServiceMatching(cls), &it); int n = 0; io_object_t o;
	while (!k && (o = IOIteratorNext(it))) {
		io_name_t nm; IORegistryEntryGetName(o, nm);
		CFTypeRef p = IORegistryEntryCreateCFProperty(o, CFSTR("MetalPluginName"), 0, 0), q = IORegistryEntryCreateCFProperty(o, CFSTR("MetalPluginClassName"), 0, 0);
		printf("  %s: %s plugin %s class %s\n", cls, nm, p ? [[(__bridge id)p description] UTF8String] : "-", q ? [[(__bridge id)q description] UTF8String] : "-");
		for (unsigned t = 0; t < 3; t++) { io_connect_t c = 0; kern_return_t r = IOServiceOpen(o, mach_task_self(), t, &c); printf("    open type %u: %#x\n", t, r); if (!r) IOServiceClose(c); }
		n++;
	}
	printf("%s: %#x %d\n", cls, k, n);
}
int main(void) {
	setvbuf(stdout, 0, _IONBF, 0);
	svc("IOAccelerator"); svc("IOGPU"); svc("IOAcceleratorES"); svc("AGXAccelerator");
	const char *b = "/Library/GPUBundles/reims-graphics.bundle/Contents/MacOS/reims-graphics";
	void *h = dlopen(b, RTLD_NOW); printf("dlopen %p %s\n", h, h ? "" : dlerror());
	NSBundle *nb = [NSBundle bundleWithPath:@"/Library/GPUBundles/reims-graphics.bundle"]; NSError *e = nil;
	BOOL ok = [nb loadAndReturnError:&e];
	printf("NSBundle %s load %d %s principal %s\n", nb.bundlePath.UTF8String ?: "nil", ok, e.description.UTF8String ?: "", NSStringFromClass(nb.principalClass).UTF8String ?: "nil");
	NSArray *a = MTLCopyAllDevices(); printf("MTLCopyAllDevices %lu\n", (unsigned long)a.count);
	id<MTLDevice> d = MTLCreateSystemDefaultDevice(); printf("default %s\n", d ? d.name.UTF8String : "nil");
	if (!d) return 1;
	id<MTLLibrary> l = [d newLibraryWithSource:@"#include <metal_stdlib>\nusing namespace metal; kernel void f(device uint *p [[buffer(0)]], uint i [[thread_position_in_grid]]) { p[i] = i * 3 + 1; }" options:nil error:&e];
	printf("library %p %s\n", l, e.description.UTF8String ?: "");
	id<MTLComputePipelineState> ps = [d newComputePipelineStateWithFunction:[l newFunctionWithName:@"f"] error:&e];
	printf("pipeline %p %s\n", ps, e.description.UTF8String ?: "");
	id<MTLBuffer> buf = [d newBufferWithLength:4096 options:MTLResourceStorageModeShared]; id<MTLCommandQueue> q = [d newCommandQueue]; id<MTLCommandBuffer> cb = [q commandBuffer];
	id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder]; [ce setComputePipelineState:ps]; [ce setBuffer:buf offset:0 atIndex:0];
	[ce dispatchThreads:MTLSizeMake(1024, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)]; [ce endEncoding]; [cb commit]; [cb waitUntilCompleted];
	unsigned *p = buf.contents; int bad = 0; for (unsigned i = 0; i < 1024; i++) bad += p[i] != i * 3 + 1;
	printf("compute status %ld 違い %d\n", (long)cb.status, bad);
	return 0;
}
