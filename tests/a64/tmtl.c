/*
 * SPDX-License-Identifier: MIT
 *
 * 小さな環境 (tests/a64/kextgpu.ps1) で、arm64 のプロセスから Metal を使う試し。シェーダーは使わない (コンパイラの XPC が要らない) ので、
 * WindowServer も launchd も要らない。Metal と ObjC は dlopen で引く。tests/a64/build-dyn.sh が作る (A64_DYN=tmtl)
 *
 *   tmtl buf [回数]   いろいろな大きさの Shared のバッファーを作っては捨て、CPU で書いて GPU に写させ、CPU で比べる。作ったばかりの
 *                     バッファーが 0 か (前の持ち主の中身が見えないか) も見る。Shared pool を出していれば、どれもプールのブロックに載る
 *   tmtl fill [MB]    作れなくなるまで 16 MB のバッファーを作り、全部放して、また作れるか (プールが一杯の時)
 *   tmtl surf [回数]  頭に 64 バイトの空きのある 2 面の IOSurface (3840x2160、10 ビット。CoreVideo の形) を、中身を変えずに GPU で
 *                     何度も読む。途中で 1 回 CPU で書き換え、GPU が新しい中身を読むかも見る。reims の終わりの数の
 *                     rt-over-copy-bytes と rt-surface-plane-copy-bytes で、毎回写しているかが分かる
 *   tmtl pipe <metallib>  コンパイル済みのライブラリの関数を全部、計算のパイプラインにする (作れない種類の関数は飛ばす)。2 回目の起動で、パイプラインの
 *                     キャッシュ (reims-cache の pipelines-*) が残っているかを見るため
 */
#include <stddef.h>
#include <stdint.h>
int printf(const char *fmt, ...);
int atoi(const char *s);
int strcmp(const char *a, const char *b);
void *malloc(size_t n);
void *dlopen(const char *path, int mode);
void *dlsym(void *h, const char *name);
char *dlerror(void);
int setvbuf(void *f, char *b, int mode, size_t n);
uint64_t clock_gettime_nsec_np(int clock);

typedef void *id;
typedef void *SEL;
typedef const void *CFTypeRef;
typedef struct {
	unsigned long a, b, c;
} v3; /* MTLOrigin と MTLSize */

static void *msg;
static SEL (*sel)(const char *);
static id (*cls)(const char *);
#define M(ret, ...) ((ret(*)(id, SEL, ##__VA_ARGS__))msg)

CFTypeRef CFStringCreateWithCString(CFTypeRef alloc, const char *s, uint32_t enc);
extern const void *kCFTypeDictionaryKeyCallBacks, *kCFTypeDictionaryValueCallBacks, *kCFTypeArrayCallBacks;
void *CFDictionaryCreateMutable(CFTypeRef alloc, long cap, const void *k, const void *v);
void CFDictionarySetValue(void *d, CFTypeRef k, CFTypeRef v);
CFTypeRef CFNumberCreate(CFTypeRef alloc, long type, const void *p);
CFTypeRef CFArrayCreate(CFTypeRef alloc, const void **v, long n, const void *cb);
void *IOSurfaceCreate(CFTypeRef props);
CFTypeRef IOServiceMatching(const char *name);
int IOServiceGetMatchingServices(unsigned port, CFTypeRef matching, unsigned *iter);
unsigned IOIteratorNext(unsigned iter);
CFTypeRef IORegistryEntryCreateCFProperty(unsigned e, CFTypeRef key, CFTypeRef alloc, unsigned opts);
int IOSurfaceLock(void *s, uint32_t opts, uint32_t *seed);
int IOSurfaceUnlock(void *s, uint32_t opts, uint32_t *seed);
void *IOSurfaceGetBaseAddressOfPlane(void *s, size_t plane);

static double ms(void)
{
	return clock_gettime_nsec_np(4 /* CLOCK_MONOTONIC_RAW */) / 1e6;
}

static id dev, queue;

static id commit_wait(id cb)
{
	M(void)(cb, sel("commit"));
	M(void)(cb, sel("waitUntilCompleted"));
	long st = M(long)(cb, sel("status"));
	if (st != 4)
		printf("tmtl: command buffer の status %ld\n", st);
	return cb;
}

static id newbuf(size_t n)
{
	return M(id, size_t, unsigned long)(dev, sel("newBufferWithLength:options:"), n, 0 /* Shared */);
}

static int t_buf(int n)
{
	static const size_t sz[] = {256, 4096, 65536, 100000, 1 << 20, 3 << 20, 5 << 20, 17 << 20};
	int bad = 0, dirty = 0;
	double t0 = ms();
	uint32_t r = 12345;
	for (int i = 0; i < n; i++) {
		size_t len = sz[(r = r * 1103515245 + 12345) >> 16 & 7] & ~3ul;
		void *pool = M(id)(M(id)(cls("NSAutoreleasePool"), sel("alloc")), sel("init"));
		id a = newbuf(len), b = newbuf(len);
		if (!a || !b) {
			printf("tmtl: %zu バイトのバッファーを作れない (%d 回目)\n", len, i);
			return 1;
		}
		uint32_t *pa = M(void *)(a, sel("contents")), *pb = M(void *)(b, sel("contents"));
		size_t w = len / 4, step = w > 65536 ? 61 : 1;
		for (size_t k = 0; k < w; k += step)
			dirty += pa[k] != 0 || pb[k] != 0;
		for (size_t k = 0; k < w; k++)
			pa[k] = (uint32_t)k * 2654435761u + (uint32_t)i;
		id cb = M(id)(queue, sel("commandBuffer")), e = M(id)(cb, sel("blitCommandEncoder"));
		M(void, id, size_t, id, size_t, size_t)(e, sel("copyFromBuffer:sourceOffset:toBuffer:destinationOffset:size:"), a, 0, b, 0, len);
		M(void)(e, sel("endEncoding"));
		commit_wait(cb);
		for (size_t k = 0; k < w; k++)
			bad += pb[k] != (uint32_t)k * 2654435761u + (uint32_t)i;
		if (i < 8)
			printf("tmtl: %zu バイト: contents %p、gpuAddress %#llx\n", len, (void *)pa,
			       (unsigned long long)M(uint64_t)(a, sel("gpuAddress")));
		M(void)(a, sel("release"));
		M(void)(b, sel("release"));
		M(void)(pool, sel("drain"));
	}
	printf("tmtl: buf %d 回、%.0f ms、違った語 %d、作ったばかりで 0 でなかった語 %d\n", n, ms() - t0, bad, dirty);
	/* CPU からの書きと読みの速さ (プールのブロックが write-back で写っているか) */
	size_t len = 64ul << 20;
	id b = newbuf(len);
	if (!b)
		return printf("tmtl: 64 MB のバッファーを作れない\n"), 1;
	for (int k = 0; k < 2; k++) {
		volatile uint64_t *p = k ? malloc(len) : M(void *)(b, sel("contents"));
		uint64_t sum = 0;
		for (size_t i = 0; i < len / 8; i += 512)
			p[i] = 0;
		double a = ms();
		for (size_t i = 0; i < len / 8; i++)
			p[i] = i;
		double c = ms();
		for (size_t i = 0; i < len / 8; i++)
			sum += p[i];
		double d = ms();
		printf("tmtl: %s: 書き %.0f MB/s、読み %.0f MB/s (%llu)\n", k ? "malloc" : "バッファー", 64000 / (c - a), 64000 / (d - c),
		       (unsigned long long)(sum & 1));
	}
	M(void)(b, sel("release"));
	return bad || dirty;
}

static int t_fill(int mb)
{
	static id b[4096];
	int n = 0;
	for (; n < mb / 16 && n < 4096; n++) {
		b[n] = newbuf(16ul << 20);
		if (!b[n])
			break;
		*(volatile int *)M(void *)(b[n], sel("contents")) = n;
	}
	printf("tmtl: 16 MB を %d 個 (%d MB) で%s\n", n, n * 16, n < mb / 16 ? "作れなくなった" : "止めた");
	id small = newbuf(256);
	printf("tmtl: その時の 256 バイト: %s\n", small ? "作れる" : "作れない");
	if (small)
		M(void)(small, sel("release"));
	for (int i = 0; i < n; i++)
		M(void)(b[i], sel("release"));
	double t0 = ms();
	id again = NULL;
	while (!again && ms() - t0 < 10000)
		again = newbuf(16ul << 20);
	printf("tmtl: 放した後の 16 MB: %s (%.0f ms)\n", again ? "作れる" : "10 秒たっても作れない", ms() - t0);
	return !again;
}

static id nsstr(const char *s)
{
	return M(id, const char *)(cls("NSString"), sel("stringWithUTF8String:"), s);
}

static int t_pipe(const char *file)
{
	id err = NULL, url = M(id, id)(cls("NSURL"), sel("fileURLWithPath:"), nsstr(file));
	id lib = M(id, id, id *)(dev, sel("newLibraryWithURL:error:"), url, &err);
	if (!lib)
		return printf("tmtl: %s を読めない: %s\n", file, err ? M(const char *)(M(id)(err, sel("description")), sel("UTF8String")) : "?"), 1;
	id names = M(id)(lib, sel("functionNames"));
	unsigned long n = M(unsigned long)(names, sel("count"));
	int made = 0;
	double t0 = ms(), most = 0;
	for (unsigned long i = 0; i < n; i++) {
		id f = M(id, id)(lib, sel("newFunctionWithName:"), M(id, unsigned long)(names, sel("objectAtIndex:"), i));
		if (!f || M(unsigned long)(f, sel("functionType")) != 3 /* kernel */)
			continue;
		double a = ms();
		if (M(id, id, id *)(dev, sel("newComputePipelineStateWithFunction:error:"), f, &err))
			made++;
		if (ms() - a > most)
			most = ms() - a;
	}
	printf("tmtl: pipe %s: 関数 %lu 個、パイプライン %d 個、%.1f ms (一番長い 1 個 %.1f ms)\n", file, n, made, ms() - t0, most);
	return !made;
}

static CFTypeRef str(const char *s)
{
	return CFStringCreateWithCString(NULL, s, 0x08000100);
}
static void put(void *d, const char *k, long v)
{
	CFDictionarySetValue(d, str(k), CFNumberCreate(NULL, 4 /* SInt64 */, &v));
}

static int t_surf(int n)
{
	long w = 3840, h = 2160, bpr = 7680, off0 = 64, off1 = off0 + bpr * h, alloc = off1 + bpr * h / 2;
	const void *pl[2];
	for (int k = 0; k < 2; k++) {
		void *p = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
		put(p, "IOSurfacePlaneWidth", k ? w / 2 : w);
		put(p, "IOSurfacePlaneHeight", k ? h / 2 : h);
		put(p, "IOSurfacePlaneBytesPerRow", bpr);
		put(p, "IOSurfacePlaneBytesPerElement", k ? 4 : 2);
		put(p, "IOSurfacePlaneOffset", k ? off1 : off0);
		put(p, "IOSurfacePlaneSize", bpr * (k ? h / 2 : h));
		pl[k] = p;
	}
	void *d = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	put(d, "IOSurfaceWidth", w);
	put(d, "IOSurfaceHeight", h);
	put(d, "IOSurfacePixelFormat", 0x78343230 /* 'x420' */);
	put(d, "IOSurfaceAllocSize", (alloc + 0xffff) & ~0xffffl);
	CFDictionarySetValue(d, str("IOSurfacePlaneInfo"), CFArrayCreate(NULL, pl, 2, &kCFTypeArrayCallBacks));
	void *s = IOSurfaceCreate(d);
	if (!s)
		return printf("tmtl: IOSurface を作れない\n"), 1;
	uint8_t *base[2];
	id tex[2], out = newbuf((size_t)bpr * 16);
	for (int k = 0; k < 2; k++) {
		id td = M(id, unsigned long, unsigned long, unsigned long, signed char)(
			cls("MTLTextureDescriptor"), sel("texture2DDescriptorWithPixelFormat:width:height:mipmapped:"),
			k ? 60 /* RG16Unorm */ : 20 /* R16Unorm */, k ? w / 2 : w, k ? h / 2 : h, 0);
		tex[k] = M(id, id, void *, unsigned long)(dev, sel("newTextureWithDescriptor:iosurface:plane:"), td, s, k);
		if (!tex[k])
			return printf("tmtl: 面 %d のテクスチャを作れない\n", k), 1;
	}
	int bad = 0;
	double t0 = ms();
	for (int i = 0; i < n; i++) {
		int turn = i == 0 ? 1 : i == n / 2 ? 2 : 0;
		uint16_t mark = i < n / 2 ? 0x1240 : 0x5680;
		if (turn) {
			IOSurfaceLock(s, 0, NULL);
			for (int k = 0; k < 2; k++) {
				base[k] = IOSurfaceGetBaseAddressOfPlane(s, k);
				for (long y = 0; y < (k ? h / 2 : h); y++)
					for (long x = 0; x < bpr / 2; x++)
						((uint16_t *)(base[k] + y * bpr))[x] = (uint16_t)(mark + k + (y & 15));
			}
			IOSurfaceUnlock(s, 0, NULL);
		}
		void *pool = M(id)(M(id)(cls("NSAutoreleasePool"), sel("alloc")), sel("init"));
		id cb = M(id)(queue, sel("commandBuffer")), e = M(id)(cb, sel("blitCommandEncoder"));
		for (int k = 0; k < 2; k++)
			M(void, id, unsigned long, unsigned long, v3, v3, id, unsigned long, unsigned long, unsigned long)(
				e, sel("copyFromTexture:sourceSlice:sourceLevel:sourceOrigin:sourceSize:toBuffer:destinationOffset:destinationBytesPerRow:destinationBytesPerImage:"),
				tex[k], 0, 0, (v3){0, 16, 0}, (v3){k ? w / 2 : w, 8, 1}, out, (unsigned long)(k * 8 * bpr), bpr, bpr * 8);
		M(void)(e, sel("endEncoding"));
		commit_wait(cb);
		const uint16_t *o = M(void *)(out, sel("contents"));
		for (int k = 0; k < 2; k++)
			for (long y = 0; y < 8; y++)
				for (long x = 0; x < bpr / 2; x += 31)
					bad += o[(k * 8 + y) * (bpr / 2) + x] != (uint16_t)(mark + k + y);
		M(void)(pool, sel("drain"));
	}
	printf("tmtl: surf %d 回、1 回 %.2f ms、違った画素 %d\n", n, (ms() - t0) / n, bad);
	return bad != 0;
}

/* Metal が自分で見つけない時 (小さな環境には、bundle を探す時に聞く相手がいない): bundle を開き、装置の class を IOAccelerator から作る */
static id by_hand(void)
{
	void *b = dlopen("/Library/GPUBundles/reims-graphics.bundle/Contents/MacOS/reims-graphics", 2);
	if (!b)
		return printf("tmtl: bundle を開けない: %s\n", dlerror()), NULL;
	unsigned it = 0, o;
	int r = IOServiceGetMatchingServices(0, IOServiceMatching("IOAccelerator"), &it);
	while (!r && (o = IOIteratorNext(it))) {
		CFTypeRef n = IORegistryEntryCreateCFProperty(o, str("MetalPluginClassName"), NULL, 0);
		if (!n)
			continue;
		const char *c = M(const char *)((id)n, sel("UTF8String"));
		id k = cls(c);
		printf("tmtl: IOAccelerator %#x の class %s (%s)\n", o, c, k ? "ある" : "無い");
		if (k)
			return M(id, unsigned)(M(id)(k, sel("alloc")), sel("initWithAcceleratorPort:"), o);
	}
	printf("tmtl: 装置の class を持つ IOAccelerator が無い (%#x)\n", r);
	return NULL;
}

int main(int argc, char **argv)
{
	void **out = dlsym((void *)-2, "__stdoutp");
	if (out)
		setvbuf(*out, NULL, 2, 0);
	void *o = dlopen("/usr/lib/libobjc.A.dylib", 2), *f = dlopen("/System/Library/Frameworks/Foundation.framework/Versions/C/Foundation", 2);
	void *m = dlopen("/System/Library/Frameworks/Metal.framework/Versions/A/Metal", 2);
	if (!o || !f || !m)
		return printf("tmtl: dlopen: %s\n", dlerror()), 2;
	msg = dlsym(o, "objc_msgSend");
	sel = (SEL(*)(const char *))dlsym(o, "sel_registerName");
	cls = (id(*)(const char *))dlsym(o, "objc_getClass");
	id (*mk)(void) = (id(*)(void))dlsym(m, "MTLCreateSystemDefaultDevice");
	dev = mk();
	if (!dev) {
		id (*all)(void) = (id(*)(void))dlsym(m, "MTLCopyAllDevices");
		id a = all();
		printf("tmtl: 既定の装置が無い。全部で %lu\n", a ? M(unsigned long)(a, sel("count")) : 0);
		dev = a && M(unsigned long)(a, sel("count")) ? M(id, unsigned long)(a, sel("objectAtIndex:"), 0) : by_hand();
		if (!dev)
			return 3;
	}
	printf("tmtl: 装置 %s\n", M(const char *)(M(id)(dev, sel("name")), sel("UTF8String")));
	queue = M(id)(dev, sel("newCommandQueue"));
	if (!queue)
		return printf("tmtl: queue を作れない\n"), 4;
	const char *w = argc > 1 ? argv[1] : "buf";
	if (!strcmp(w, "pipe") && argc > 2)
		return t_pipe(argv[2]);
	int n = argc > 2 ? atoi(argv[2]) : 0;
	if (!strcmp(w, "fill"))
		return t_fill(n ? n : 8192);
	if (!strcmp(w, "surf"))
		return t_surf(n ? n : 100);
	return t_buf(n ? n : 100);
}
