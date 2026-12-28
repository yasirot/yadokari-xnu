/*
 * SPDX-License-Identifier: MIT
 *
 * YdkSpin: iOS の Metal の 3D が動くかを見るための、ベンチマーク風のアプリ。回る結び目と立方体、映り込む床。
 * 指で動かすと回り、軽く叩くと立方体の数が変わる。左上に FPS、GPU の時間、三角形の数を出す。
 * SDK が無いので、使う class だけを自分で宣言する (tools/ios/build.ps1)。シェーダー (scene.metal) は、束に文字のまま入れて端末で訳す
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef bool BOOL;
#define nil ((id)0)
typedef struct { double x, y; } CGPoint;
typedef struct { double w, h; } CGSize;
typedef struct { CGPoint o; CGSize s; } CGRect;
typedef struct { double top, left, bottom, right; } UIEdgeInsets;
typedef struct { double r, g, b, a; } MTLClearColor;
@class NSString, NSError;

/* Metal の物は protocol なので、id のまま使い、メソッドの型だけを NSObject に宣言しておく */
__attribute__((objc_root_class)) @interface NSObject
+ (id)alloc;
+ (id)new;
+ (id)class;
- (id)init;
- (id)retain;
- (void)release;
- (NSString *)name;
- (id)newLibraryWithSource:(NSString *)s options:(id)o error:(NSError **)e;
- (id)newFunctionWithName:(NSString *)n;
- (id)newCommandQueue;
- (id)newRenderPipelineStateWithDescriptor:(id)d error:(NSError **)e;
- (id)newDepthStencilStateWithDescriptor:(id)d;
- (id)newTextureWithDescriptor:(id)d;
- (id)commandBuffer;
- (id)renderCommandEncoderWithDescriptor:(id)d;
- (void)setRenderPipelineState:(id)p;
- (void)setDepthStencilState:(id)s;
- (void)setVertexBytes:(const void *)b length:(unsigned long)n atIndex:(unsigned long)i;
- (void)setFragmentBytes:(const void *)b length:(unsigned long)n atIndex:(unsigned long)i;
- (void)drawPrimitives:(unsigned long)t vertexStart:(unsigned long)s vertexCount:(unsigned long)n;
- (void)drawPrimitives:(unsigned long)t vertexStart:(unsigned long)s vertexCount:(unsigned long)n instanceCount:(unsigned long)c;
- (void)endEncoding;
- (void)presentDrawable:(id)d;
- (void)addCompletedHandler:(void (^)(id))b;
- (void)commit;
- (double)GPUStartTime;
- (double)GPUEndTime;
- (id)texture;
/* descriptor の類 */
- (id)colorAttachments;
- (id)depthAttachment;
- (id)objectAtIndexedSubscript:(unsigned long)i;
- (void)setTexture:(id)t;
- (void)setLoadAction:(unsigned long)a;
- (void)setStoreAction:(unsigned long)a;
- (void)setClearColor:(MTLClearColor)c;
- (void)setClearDepth:(double)d;
- (void)setPixelFormat:(unsigned long)f;
- (void)setVertexFunction:(id)f;
- (void)setFragmentFunction:(id)f;
- (void)setDepthAttachmentPixelFormat:(unsigned long)f;
- (void)setBlendingEnabled:(BOOL)b;
- (void)setSourceRGBBlendFactor:(unsigned long)f;
- (void)setDestinationRGBBlendFactor:(unsigned long)f;
- (void)setSourceAlphaBlendFactor:(unsigned long)f;
- (void)setDestinationAlphaBlendFactor:(unsigned long)f;
- (void)setDepthCompareFunction:(unsigned long)f;
- (void)setDepthWriteEnabled:(BOOL)b;
- (void)setUsage:(unsigned long)u;
- (void)setStorageMode:(unsigned long)m;
@end
@interface NSString : NSObject
+ (NSString *)stringWithUTF8String:(const char *)s;
- (id)initWithContentsOfFile:(NSString *)p encoding:(unsigned long)e error:(NSError **)err;
- (const char *)UTF8String;
@end
@interface NSConstantString : NSString
@end
@interface NSError : NSObject
- (NSString *)localizedDescription;
@end
@interface NSBundle : NSObject
+ (NSBundle *)mainBundle;
- (NSString *)pathForResource:(NSString *)n ofType:(NSString *)t;
@end
@interface NSRunLoop : NSObject
+ (NSRunLoop *)mainRunLoop;
@end
@interface MTLRenderPassDescriptor : NSObject
+ (id)renderPassDescriptor;
@end
@interface MTLRenderPipelineDescriptor : NSObject
@end
@interface MTLDepthStencilDescriptor : NSObject
@end
@interface MTLTextureDescriptor : NSObject
+ (id)texture2DDescriptorWithPixelFormat:(unsigned long)f width:(unsigned long)w height:(unsigned long)h mipmapped:(BOOL)m;
@end
@interface CAMetalLayer : NSObject
- (void)setDevice:(id)d;
- (void)setFramebufferOnly:(BOOL)b;
- (void)setDrawableSize:(CGSize)s;
- (void)setContentsScale:(double)s;
- (void)setOpaque:(BOOL)o;
- (id)nextDrawable;
@end
@interface CADisplayLink : NSObject
+ (CADisplayLink *)displayLinkWithTarget:(id)t selector:(SEL)s;
- (void)addToRunLoop:(NSRunLoop *)r forMode:(NSString *)m;
- (double)timestamp;
@end
@interface UIColor : NSObject
+ (UIColor *)colorWithRed:(double)r green:(double)g blue:(double)b alpha:(double)a;
@end
@interface UIFont : NSObject
+ (UIFont *)monospacedDigitSystemFontOfSize:(double)s weight:(double)w;
@end
@interface UIScreen : NSObject
+ (UIScreen *)mainScreen;
- (CGRect)bounds;
- (double)scale;
@end
@interface UIResponder : NSObject
@end
@interface UIView : UIResponder
- (id)initWithFrame:(CGRect)r;
- (CAMetalLayer *)layer;
- (CGRect)bounds;
- (void)setFrame:(CGRect)r;
- (void)addSubview:(UIView *)v;
- (UIEdgeInsets)safeAreaInsets;
- (void)addGestureRecognizer:(id)g;
@end
@interface UILabel : UIView
- (void)setFont:(UIFont *)f;
- (void)setText:(NSString *)s;
- (void)setTextColor:(UIColor *)c;
- (void)setNumberOfLines:(long)n;
@end
@interface UIPanGestureRecognizer : NSObject
- (id)initWithTarget:(id)t action:(SEL)a;
- (CGPoint)translationInView:(UIView *)v;
- (void)setTranslation:(CGPoint)p inView:(UIView *)v;
@end
@interface UITapGestureRecognizer : NSObject
- (id)initWithTarget:(id)t action:(SEL)a;
@end
@interface UIViewController : UIResponder
- (UIView *)view;
- (void)setView:(UIView *)v;
- (void)viewDidLoad;
- (void)viewDidLayoutSubviews;
@end
@interface UIWindow : UIView
- (void)setRootViewController:(UIViewController *)c;
- (void)makeKeyAndVisible;
@end
@protocol UIApplicationDelegate
@end

int UIApplicationMain(int argc, char **argv, NSString *principal, NSString *delegate);
id MTLCreateSystemDefaultDevice(void);
extern NSString *const NSRunLoopCommonModes;
typedef struct dispatch_semaphore_s *dispatch_semaphore_t;
dispatch_semaphore_t dispatch_semaphore_create(long n);
long dispatch_semaphore_signal(dispatch_semaphore_t s);
long dispatch_semaphore_wait(dispatch_semaphore_t s, uint64_t t);
uint64_t dispatch_time(uint64_t when, int64_t delta);
float sinf(float x);
float cosf(float x);
float tanf(float x);
int snprintf(char *s, size_t n, const char *fmt, ...);
int open(const char *path, int flags, ...);
long write(int fd, const void *b, size_t n);
int close(int fd);
size_t strlen(const char *s);

#define COLOR 80  /* BGRA8Unorm */
#define DEPTH 252 /* Depth32Float */
#define KNOT_VERTS (480ul * 28 * 6)
#define FLOOR (-2.1f)
#define FRAMES 3 /* GPU に同時に渡しておく枚数 */

struct uniform {
	float vp[16], eye[4], p[4];
};
static const unsigned long loads[] = { 300, 2000, 8000, 30000 };
static volatile double gpu_time;
static dispatch_semaphore_t room;

static void
set3(float *o, float x, float y, float z)
{
	o[0] = x;
	o[1] = y;
	o[2] = z;
}

/* eye から原点の少し下を見る、列が先の並びの行列 (奥行きは 0〜1) */
static void
camera(struct uniform *u, float yaw, float pitch, float dist, float aspect)
{
	const float eye[3] = { dist * cosf(pitch) * sinf(yaw), dist * sinf(pitch), dist * cosf(pitch) * cosf(yaw) };
	float f[3], r[3], up[3];
	set3(f, -eye[0] / dist, -eye[1] / dist, -eye[2] / dist);
	set3(r, cosf(yaw), 0, -sinf(yaw));
	set3(up, r[1] * f[2] - r[2] * f[1], r[2] * f[0] - r[0] * f[2], r[0] * f[1] - r[1] * f[0]);
	const float sy = 1 / tanf(0.48f), sx = sy / aspect, n = 0.1f, far = 60, zz = far / (n - far);
	for (int c = 0; c < 4; c++) {
		float x = c < 3 ? r[c] : -(r[0] * eye[0] + r[1] * eye[1] + r[2] * eye[2]);
		float y = c < 3 ? up[c] : -(up[0] * eye[0] + up[1] * eye[1] + up[2] * eye[2]);
		float z = c < 3 ? -f[c] : f[0] * eye[0] + f[1] * eye[1] + f[2] * eye[2];
		u->vp[c * 4] = sx * x;
		u->vp[c * 4 + 1] = sy * y;
		u->vp[c * 4 + 2] = zz * z + (c == 3 ? n * zz : 0);
		u->vp[c * 4 + 3] = -z;
	}
	set3(u->eye, eye[0], eye[1], eye[2]);
	u->eye[3] = 1;
}

/* 結果をホストの記録 (console.log) にも残す。書けなければ何もしない */
static void
note(const char *s)
{
	int fd = open("/dev/console", 1 | 0x20000);
	if (fd >= 0) {
		(void)write(fd, s, strlen(s));
		close(fd);
	}
}

@interface YdkSpinView : UIView
@end
@implementation YdkSpinView
+ (id)layerClass
{
	return [CAMetalLayer class];
}
@end

@interface YdkSpinController : UIViewController {
	YdkSpinView *stage;
	UILabel *hud;
	CAMetalLayer *layer;
	id device, queue, knot, cube, sky, ground, solid, nodepth, noWrite, depth;
	CGSize size;
	float yaw, pitch;
	double first, last, since;
	int frames, load, notes;
	char gpu[80];
}
- (id)pipe:(id)lib vertex:(NSString *)v fragment:(NSString *)f blend:(BOOL)b;
- (void)say:(const char *)s;
@end

@implementation YdkSpinController
- (void)say:(const char *)s
{
	[hud setText:[NSString stringWithUTF8String:s]];
}

- (void)fail:(const char *)what error:(NSError *)e
{
	char b[1500];
	snprintf(b, sizeof(b), "ydk_spin: %s: %s\n", what, e != nil ? [[e localizedDescription] UTF8String] : "(理由なし)");
	note(b);
	[self say:b];
}

- (id)pipe:(id)lib vertex:(NSString *)v fragment:(NSString *)f blend:(BOOL)b
{
	id d = [MTLRenderPipelineDescriptor new], c = [[d colorAttachments] objectAtIndexedSubscript:0];
	NSError *e = nil;
	[d setVertexFunction:[lib newFunctionWithName:v]];
	[d setFragmentFunction:[lib newFunctionWithName:f]];
	[c setPixelFormat:COLOR];
	[d setDepthAttachmentPixelFormat:DEPTH];
	if (b) {
		[c setBlendingEnabled:true];
		[c setSourceRGBBlendFactor:4]; /* SourceAlpha */
		[c setDestinationRGBBlendFactor:5];
		[c setSourceAlphaBlendFactor:0];
		[c setDestinationAlphaBlendFactor:1];
	}
	id p = [device newRenderPipelineStateWithDescriptor:d error:&e];
	if (p == nil) {
		[self fail:[v UTF8String] error:e];
	}
	return p;
}

- (id)depthState:(unsigned long)compare write:(BOOL)w
{
	id d = [MTLDepthStencilDescriptor new];
	[d setDepthCompareFunction:compare];
	[d setDepthWriteEnabled:w];
	return [device newDepthStencilStateWithDescriptor:d];
}

- (void)viewDidLoad
{
	[super viewDidLoad];
	CGRect r = [[UIScreen mainScreen] bounds];
	stage = [[YdkSpinView alloc] initWithFrame:r];
	[[self view] addSubview:stage];
	hud = [[UILabel alloc] initWithFrame:r];
	[hud setNumberOfLines:0];
	[hud setFont:[UIFont monospacedDigitSystemFontOfSize:14 weight:0.23]];
	[hud setTextColor:[UIColor colorWithRed:0.75 green:0.92 blue:1 alpha:1]];
	[[self view] addSubview:hud];
	[[self view] addGestureRecognizer:[[UIPanGestureRecognizer alloc] initWithTarget:self action:@selector(drag:)]];
	[[self view] addGestureRecognizer:[[UITapGestureRecognizer alloc] initWithTarget:self action:@selector(tap:)]];
	pitch = 0.28f;
	load = 1;
	device = MTLCreateSystemDefaultDevice();
	if (device == nil) {
		[self fail:"Metal の装置が無い" error:nil];
		return;
	}
	snprintf(gpu, sizeof(gpu), "%s", [[device name] UTF8String]);
	NSError *e = nil;
	NSString *path = [[NSBundle mainBundle] pathForResource:@"scene" ofType:@"txt"];
	NSString *src = [[NSString alloc] initWithContentsOfFile:path encoding:4 error:&e];
	id lib = src != nil ? [device newLibraryWithSource:src options:nil error:&e] : nil;
	if (lib == nil) {
		[self fail:"シェーダーを訳せない" error:e];
		return;
	}
	knot = [self pipe:lib vertex:@"knot_v" fragment:@"solid_f" blend:false];
	cube = [self pipe:lib vertex:@"cube_v" fragment:@"solid_f" blend:false];
	sky = [self pipe:lib vertex:@"sky_v" fragment:@"sky_f" blend:false];
	ground = [self pipe:lib vertex:@"floor_v" fragment:@"floor_f" blend:true];
	if (knot == nil || cube == nil || sky == nil || ground == nil) {
		return;
	}
	solid = [self depthState:1 write:true];    /* Less */
	noWrite = [self depthState:1 write:false];
	nodepth = [self depthState:7 write:false]; /* Always */
	queue = [device newCommandQueue];
	layer = [stage layer];
	[layer setDevice:device];
	[layer setPixelFormat:COLOR];
	[layer setFramebufferOnly:true];
	[layer setOpaque:true];
	room = dispatch_semaphore_create(FRAMES);
	[self say:"用意ができた"];
	[[CADisplayLink displayLinkWithTarget:self selector:@selector(frame:)] addToRunLoop:[NSRunLoop mainRunLoop] forMode:NSRunLoopCommonModes];
}

- (void)viewDidLayoutSubviews
{
	[super viewDidLayoutSubviews];
	CGSize s = [[self view] bounds].s;
	UIEdgeInsets in = [[self view] safeAreaInsets];
	double k = [[UIScreen mainScreen] scale];
	[stage setFrame:(CGRect){ { 0, 0 }, s }];
	[hud setFrame:(CGRect){ { 14, in.top + 6 }, { s.w - 28, 110 } }];
	size = (CGSize){ s.w * k, s.h * k };
	[layer setContentsScale:k];
	[layer setDrawableSize:size];
	[depth release];
	depth = nil;
}

- (void)drag:(UIPanGestureRecognizer *)g
{
	CGPoint d = [g translationInView:[self view]];
	[g setTranslation:(CGPoint){ 0, 0 } inView:[self view]];
	yaw -= (float)d.x * 0.01f;
	pitch += (float)d.y * 0.006f;
	pitch = pitch < -0.1f ? -0.1f : pitch > 1.35f ? 1.35f : pitch;
}

- (void)tap:(id)g
{
	(void)g;
	load = (load + 1) % (int)(sizeof(loads) / sizeof(loads[0]));
	frames = 0;
	since = 0;
	notes = 0;
}

- (void)draw:(id)enc pipe:(id)p uniform:(const struct uniform *)u verts:(unsigned long)n count:(unsigned long)c
{
	[enc setRenderPipelineState:p];
	[enc setVertexBytes:u length:sizeof(*u) atIndex:0];
	[enc setFragmentBytes:u length:sizeof(*u) atIndex:0];
	[enc drawPrimitives:3 vertexStart:0 vertexCount:n instanceCount:c];
}

- (void)frame:(CADisplayLink *)link
{
	double now = [link timestamp];
	if (size.w < 1 || dispatch_semaphore_wait(room, dispatch_time(0, 50000000)) != 0) {
		return;
	}
	id drawable = [layer nextDrawable];
	if (drawable == nil) {
		dispatch_semaphore_signal(room);
		return;
	}
	if (depth == nil) {
		id d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:DEPTH width:(unsigned long)size.w height:(unsigned long)size.h mipmapped:false];
		[d setUsage:4];       /* RenderTarget */
		[d setStorageMode:2]; /* Private */
		depth = [device newTextureWithDescriptor:d];
	}
	if (first == 0) {
		first = last = now;
	}
	yaw += (float)(now - last) * 0.25f;
	last = now;

	struct uniform u;
	const float aspect = (float)(size.w / size.h);
	camera(&u, yaw, pitch, aspect < 1 ? 11.5f : 7.5f, aspect);
	u.p[0] = (float)(now - first);
	u.p[1] = aspect;
	u.p[2] = FLOOR;
	u.p[3] = 0;
	struct uniform m = u;
	m.p[3] = 1;

	id pass = [MTLRenderPassDescriptor renderPassDescriptor], c = [[pass colorAttachments] objectAtIndexedSubscript:0], z = [pass depthAttachment];
	[c setTexture:[drawable texture]];
	[c setLoadAction:2]; /* Clear */
	[c setStoreAction:1];
	[c setClearColor:(MTLClearColor){ 0.02, 0.03, 0.07, 1 }];
	[z setTexture:depth];
	[z setLoadAction:2];
	[z setStoreAction:0];
	[z setClearDepth:1];
	id cb = [queue commandBuffer], enc = [cb renderCommandEncoderWithDescriptor:pass];
	const unsigned long n = loads[load];
	[enc setDepthStencilState:nodepth];
	[self draw:enc pipe:sky uniform:&u verts:3 count:1];
	const BOOL above = u.eye[1] > FLOOR; /* 床の下からは、映り込みを描かない */
	if (above) {
		[enc setDepthStencilState:solid];
		[self draw:enc pipe:knot uniform:&m verts:KNOT_VERTS count:1];
		[self draw:enc pipe:cube uniform:&m verts:36 count:n];
		[enc setDepthStencilState:noWrite];
		[self draw:enc pipe:ground uniform:&u verts:6 count:1];
	}
	[enc setDepthStencilState:solid];
	[self draw:enc pipe:knot uniform:&u verts:KNOT_VERTS count:1];
	[self draw:enc pipe:cube uniform:&u verts:36 count:n];
	[enc endEncoding];
	[cb presentDrawable:drawable];
	[cb addCompletedHandler:^(id done) {
		gpu_time = [done GPUEndTime] - [done GPUStartTime];
		dispatch_semaphore_signal(room);
	}];
	[cb commit];

	frames++;
	if (since == 0) {
		since = now;
		frames = 0;
	} else if (now - since >= 0.5) {
		char b[400];
		const double fps = frames / (now - since);
		const unsigned long tris = (above ? 2 : 1) * (KNOT_VERTS / 3 + n * 12);
		int k = snprintf(b, sizeof(b), "YdkSpin   %.1f FPS   GPU %.2f ms\n%s\n%lu x %lu   三角形 %lu\n立方体 %lu 個 (タップで変わる)", fps, gpu_time * 1000, gpu,
		    (unsigned long)size.w, (unsigned long)size.h, tris, n);
		[self say:b];
		if (++notes == 6 && k > 0) { /* 3 秒たって落ち着いた所を 1 回だけ */
			snprintf(b, sizeof(b), "ydk_spin: %s: %.1f FPS, GPU %.2f ms, %lu cubes, %lu triangles, %lux%lu\n", gpu, fps, gpu_time * 1000, n, tris,
			    (unsigned long)size.w, (unsigned long)size.h);
			note(b);
		}
		frames = 0;
		since = now;
	}
}

- (long)preferredStatusBarStyle
{
	return 1;
}
@end

@interface YdkSpinDelegate : UIResponder <UIApplicationDelegate> {
	UIWindow *window;
}
@end
@implementation YdkSpinDelegate
- (BOOL)application:(id)app didFinishLaunchingWithOptions:(id)o
{
	(void)app;
	(void)o;
	window = [[UIWindow alloc] initWithFrame:[[UIScreen mainScreen] bounds]];
	[window setRootViewController:[YdkSpinController new]];
	[window makeKeyAndVisible];
	return true;
}
@end

int
main(int argc, char **argv)
{
	return UIApplicationMain(argc, argv, nil, @"YdkSpinDelegate");
}
