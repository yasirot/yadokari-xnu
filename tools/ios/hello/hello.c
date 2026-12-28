/*
 * SPDX-License-Identifier: MIT
 *
 * .ipa を入れる仕組みを確かめるための、いちばん小さい iOS のアプリ (UIKit)。画面の真ん中の文字と、押した数を数えるボタンだけ。
 * SDK なしで、Objective-C の runtime を C から呼んで作る (tools/ios/build.ps1)
 */
#include <stdbool.h>
#include <stddef.h>

typedef void *id;
typedef void *SEL;
typedef void *Class;
typedef const void *CFTypeRef;
typedef struct { double x, y, w, h; } CGRect;

Class objc_getClass(const char *name);
Class objc_allocateClassPair(Class super, const char *name, size_t extra);
void objc_registerClassPair(Class c);
int snprintf(char *s, size_t n, const char *fmt, ...);
bool class_addMethod(Class c, SEL s, void *imp, const char *types);
SEL sel_registerName(const char *name);
extern void objc_msgSend(void);
int UIApplicationMain(int argc, char **argv, CFTypeRef principal, CFTypeRef delegate);
CFTypeRef CFStringCreateWithCString(CFTypeRef a, const char *s, unsigned enc);
void CFRelease(CFTypeRef o);
#define CFSTR(s) ((CFTypeRef)__builtin___CFStringMakeConstantString(s))
#define S(n) sel_registerName(n)
#define SEND(r, ...) ((r (*)(__VA_ARGS__))objc_msgSend)

static id window, label;
static int taps;

static id
color(const char *name)
{
	return SEND(id, id, SEL)(objc_getClass("UIColor"), S(name));
}

static id
view(const char *cls, CGRect r)
{
	id v = SEND(id, id, SEL)(objc_getClass(cls), S("alloc"));
	return SEND(id, id, SEL, CGRect)(v, S("initWithFrame:"), r);
}

static void
tapped(id self, SEL cmd, id sender)
{
	(void)self;
	(void)cmd;
	(void)sender;
	char b[64];
	snprintf(b, sizeof(b), "Tapped %d", ++taps);
	CFTypeRef s = CFStringCreateWithCString(NULL, b, 0x08000100);
	SEND(void, id, SEL, CFTypeRef)(label, S("setText:"), s);
	CFRelease(s);
}

static bool
launched(id self, SEL cmd, id app, id options)
{
	(void)cmd;
	(void)app;
	(void)options;
	id screen = SEND(id, id, SEL)(objc_getClass("UIScreen"), S("mainScreen"));
	CGRect r = SEND(CGRect, id, SEL)(screen, S("bounds"));
	window = view("UIWindow", r);
	id vc = SEND(id, id, SEL)(SEND(id, id, SEL)(objc_getClass("UIViewController"), S("alloc")), S("init"));
	id root = SEND(id, id, SEL)(vc, S("view"));
	SEND(void, id, SEL, id)(root, S("setBackgroundColor:"), color("systemTealColor"));

	label = view("UILabel", (CGRect){ 0, r.h / 2 - 80, r.w, 60 });
	SEND(void, id, SEL, CFTypeRef)(label, S("setText:"), CFSTR("Hello, yadokari!"));
	SEND(void, id, SEL, long)(label, S("setTextAlignment:"), 1);
	SEND(void, id, SEL, id)(label, S("setTextColor:"), color("whiteColor"));
	SEND(void, id, SEL, id)(label, S("setFont:"), SEND(id, id, SEL, double)(objc_getClass("UIFont"), S("boldSystemFontOfSize:"), 32.0));
	SEND(void, id, SEL, id)(root, S("addSubview:"), label);

	id button = SEND(id, id, SEL, long)(objc_getClass("UIButton"), S("buttonWithType:"), 1);
	SEND(void, id, SEL, CGRect)(button, S("setFrame:"), (CGRect){ r.w / 2 - 80, r.h / 2 + 10, 160, 56 });
	SEND(void, id, SEL, CFTypeRef, unsigned long)(button, S("setTitle:forState:"), CFSTR("Tap me"), 0);
	SEND(void, id, SEL, id)(button, S("setBackgroundColor:"), color("whiteColor"));
	SEND(void, id, SEL, id, SEL, unsigned long)(button, S("addTarget:action:forControlEvents:"), self, S("tapped:"), 1ul << 6);
	SEND(void, id, SEL, id)(root, S("addSubview:"), button);

	SEND(void, id, SEL, id)(window, S("setRootViewController:"), vc);
	SEND(void, id, SEL)(window, S("makeKeyAndVisible"));
	return true;
}

int
main(int argc, char **argv)
{
	Class c = objc_allocateClassPair(objc_getClass("UIResponder"), "YdkHelloDelegate", 0);
	class_addMethod(c, S("application:didFinishLaunchingWithOptions:"), (void *)launched, "B@:@@");
	class_addMethod(c, S("tapped:"), (void *)tapped, "v@:@");
	objc_registerClassPair(c);
	return UIApplicationMain(argc, argv, NULL, CFSTR("YdkHelloDelegate"));
}
