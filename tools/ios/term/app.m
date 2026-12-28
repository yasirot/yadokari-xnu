/*
 * SPDX-License-Identifier: MIT
 *
 * YdkTerm: yadokari-xnu の iOS で動くターミナル。文字の画面は term.c、シェルは shell.c。ここは UIKit の部分だけ。
 * SDK が無いので、使う class と関数だけを自分で宣言する (tools/ios/build.ps1)。ARC は使わない
 */
#include "shell.h"
#include "term.h"

typedef bool BOOL;
#define YES true
#define NO  false
#define nil ((id)0)
typedef double CGFloat;
typedef struct { CGFloat x, y; } CGPoint;
typedef struct { CGFloat w, h; } CGSize;
typedef struct { CGPoint o; CGSize s; } CGRect;
typedef struct { CGFloat a, b, c, d, tx, ty; } CGAffineTransform;
typedef struct { CGFloat top, left, bottom, right; } UIEdgeInsets;
typedef struct { long at, n; } CFRange;
typedef const void *CFTypeRef;
typedef struct CGContext *CGContextRef;

@class NSString, NSArray, NSSet, NSDictionary, NSNotification, UIColor, UIFont, UIEvent, UIWindow;

__attribute__((objc_root_class)) @interface NSObject
+ (id)alloc;
+ (id)new;
- (id)init;
- (id)retain;
- (void)release;
@end
@interface NSString : NSObject
+ (NSString *)stringWithUTF8String:(const char *)s;
- (const char *)UTF8String;
- (unsigned long)length;
- (unsigned short)characterAtIndex:(unsigned long)i;
@end
@interface NSConstantString : NSString
@end
@interface NSArray : NSObject
- (unsigned long)count;
- (id)objectAtIndex:(unsigned long)i;
@end
@interface NSSet : NSObject
- (NSArray *)allObjects;
@end
@interface NSDictionary : NSObject
- (id)objectForKey:(id)k;
@end
@interface NSValue : NSObject
- (CGRect)CGRectValue;
@end
@interface NSBundle : NSObject
+ (NSBundle *)mainBundle;
- (NSString *)pathForResource:(NSString *)n ofType:(NSString *)t;
@end
@interface NSNotification : NSObject
- (NSDictionary *)userInfo;
@end
@interface NSNotificationCenter : NSObject
+ (NSNotificationCenter *)defaultCenter;
- (void)addObserver:(id)o selector:(SEL)s name:(NSString *)n object:(id)x;
@end

@interface UIColor : NSObject
+ (UIColor *)colorWithRed:(CGFloat)r green:(CGFloat)g blue:(CGFloat)b alpha:(CGFloat)a;
@end
@interface UIFont : NSObject
+ (UIFont *)systemFontOfSize:(CGFloat)s;
@end
@interface UIScreen : NSObject
+ (UIScreen *)mainScreen;
- (CGRect)bounds;
@end
@interface UIPasteboard : NSObject
+ (UIPasteboard *)generalPasteboard;
- (NSString *)string;
@end
@interface UIKey : NSObject
- (long)keyCode;
- (long)modifierFlags;
- (NSString *)charactersIgnoringModifiers;
@end
@interface UIPress : NSObject
- (UIKey *)key;
@end
@interface UIResponder : NSObject
- (BOOL)becomeFirstResponder;
- (void)pressesBegan:(NSSet *)p withEvent:(UIEvent *)e;
@end
@interface UIView : UIResponder
- (id)initWithFrame:(CGRect)r;
- (CGRect)bounds;
- (void)setFrame:(CGRect)r;
- (void)addSubview:(UIView *)v;
- (void)setBackgroundColor:(UIColor *)c;
- (void)setOpaque:(BOOL)o;
- (void)setContentMode:(long)m;
- (void)setNeedsDisplay;
- (void)setNeedsDisplayInRect:(CGRect)r;
- (void)setNeedsLayout;
- (UIEdgeInsets)safeAreaInsets;
- (void)addGestureRecognizer:(id)g;
@end
@interface UIScrollView : UIView
- (void)setContentSize:(CGSize)s;
- (void)setShowsHorizontalScrollIndicator:(BOOL)b;
@end
@interface UILabel : UIView
- (void)setFont:(UIFont *)f;
@end
@interface UIButton : UIView
+ (UIButton *)buttonWithType:(long)t;
- (void)setTitle:(NSString *)t forState:(unsigned long)s;
- (void)setTitleColor:(UIColor *)c forState:(unsigned long)s;
- (UILabel *)titleLabel;
- (void)addTarget:(id)t action:(SEL)a forControlEvents:(unsigned long)e;
- (void)setTag:(long)t;
- (long)tag;
@end
@interface UIPanGestureRecognizer : NSObject
- (id)initWithTarget:(id)t action:(SEL)a;
- (CGPoint)translationInView:(UIView *)v;
- (long)state;
@end
@interface UITapGestureRecognizer : NSObject
- (id)initWithTarget:(id)t action:(SEL)a;
@end
@interface UIViewController : UIResponder
- (UIView *)view;
- (void)viewDidLoad;
- (void)viewDidLayoutSubviews;
- (void)viewDidAppear:(BOOL)a;
@end
@interface UIWindow : UIView
- (void)setRootViewController:(UIViewController *)c;
- (void)makeKeyAndVisible;
@end
@protocol UITextInputTraits
@end
@protocol UIKeyInput <UITextInputTraits>
- (BOOL)hasText;
- (void)insertText:(NSString *)s;
- (void)deleteBackward;
@end
@protocol UIApplicationDelegate
@end

int UIApplicationMain(int argc, char **argv, NSString *principal, NSString *delegate);
CGContextRef UIGraphicsGetCurrentContext(void);
extern NSString *const UIKeyboardWillChangeFrameNotification;
extern NSString *const UIKeyboardFrameEndUserInfoKey;

void CGContextSetRGBFillColor(CGContextRef c, CGFloat r, CGFloat g, CGFloat b, CGFloat a);
void CGContextFillRect(CGContextRef c, CGRect r);
void CGContextTranslateCTM(CGContextRef c, CGFloat x, CGFloat y);
void CGContextScaleCTM(CGContextRef c, CGFloat x, CGFloat y);
void CGContextSetTextMatrix(CGContextRef c, CGAffineTransform t);
void CGContextSetTextPosition(CGContextRef c, CGFloat x, CGFloat y);

CFTypeRef CTFontCreateWithName(NSString *name, CGFloat size, const void *m);
CGFloat CTFontGetAscent(CFTypeRef f);
CGFloat CTFontGetDescent(CFTypeRef f);
CGFloat CTFontGetLeading(CFTypeRef f);
bool CTFontGetGlyphsForCharacters(CFTypeRef f, const uint16_t *ch, uint16_t *g, long n);
double CTFontGetAdvancesForGlyphs(CFTypeRef f, uint32_t orient, const uint16_t *g, CGSize *adv, long n);
void CTFontDrawGlyphs(CFTypeRef f, const uint16_t *g, const CGPoint *p, size_t n, CGContextRef c);
CFTypeRef CTLineCreateWithAttributedString(CFTypeRef s);
void CTLineDraw(CFTypeRef l, CGContextRef c);
extern NSString *const kCTFontAttributeName;
extern NSString *const kCTForegroundColorFromContextAttributeName;

extern const void *kCFBooleanTrue;
extern const char kCFTypeDictionaryKeyCallBacks, kCFTypeDictionaryValueCallBacks;
CFTypeRef CFDictionaryCreate(CFTypeRef a, const void **k, const void **v, long n, const void *kc, const void *vc);
CFTypeRef CFStringCreateWithCharacters(CFTypeRef a, const uint16_t *c, long n);
CFTypeRef CFAttributedStringCreate(CFTypeRef a, CFTypeRef s, CFTypeRef attrs);
void CFRelease(CFTypeRef o);

typedef struct dispatch_source_s *dispatch_source_t;
typedef struct dispatch_queue_s *dispatch_queue_t;
extern const struct { long x; } _dispatch_source_type_read;
extern struct { long x; } _dispatch_main_q;
dispatch_source_t dispatch_source_create(const void *type, uintptr_t h, uintptr_t mask, dispatch_queue_t q);
void dispatch_source_set_event_handler(dispatch_source_t s, void (^b)(void));
void dispatch_source_set_cancel_handler(dispatch_source_t s, void (^b)(void));
void dispatch_source_cancel(dispatch_source_t s);
void dispatch_resume(dispatch_source_t s);
void dispatch_release(dispatch_source_t s);

char *getenv(const char *name);
int access(const char *path, int mode);
int snprintf(char *s, size_t n, const char *fmt, ...);
size_t strlen(const char *s);

#define FG  0xe6e6e6
#define BG  0x101418
#define PAD 4.0
#define BAR 44.0
#define KEY_BG 0x363e46
#define MOD_CTRL (1l << 18)
#define MOD_CMD  (1l << 20)

static UIColor *
color(uint32_t rgb)
{
	return [UIColor colorWithRed:(rgb >> 16) / 255.0 green:(rgb >> 8 & 255) / 255.0 blue:(rgb & 255) / 255.0 alpha:1];
}

@interface YdkTermView : UIView <UIKeyInput> {
	struct term *t;
	CFTypeRef font, bold;
	CGFloat size, cw, ch, ascent;
	int fd, pid, back; /* back: 上に戻って見ている行の数 */
	int panFrom;
	BOOL ctrl;
	UIView *ctrlKey; /* 押してある間、色を変える */
	dispatch_source_t src;
	char dir[900];
}
- (void)zoom:(CGFloat)d;
- (void)relayout;
- (void)send:(const char *)s;
- (void)toggleCtrl;
- (void)setCtrlKey:(UIView *)v;
- (void)paste;
@end

static void
term_reply(void *ctx, const char *b, size_t n)
{
	(void)shell_write(*(int *)ctx, b, n);
}

@implementation YdkTermView
- (id)initWithFrame:(CGRect)r
{
	self = [super initWithFrame:r];
	if (self) {
		fd = -1;
		size = 11;
		[self setOpaque:YES];
		[self setContentMode:3]; /* 大きさが変わったら描き直す */
		[self setBackgroundColor:color(BG)];
		[self addGestureRecognizer:[[UITapGestureRecognizer alloc] initWithTarget:self action:@selector(tapped:)]];
		[self addGestureRecognizer:[[UIPanGestureRecognizer alloc] initWithTarget:self action:@selector(panned:)]];
		[self loadFont];
	}
	return self;
}

- (void)loadFont
{
	if (font) {
		CFRelease(font);
		CFRelease(bold);
	}
	font = CTFontCreateWithName(@"Menlo-Regular", size, NULL);
	bold = CTFontCreateWithName(@"Menlo-Bold", size, NULL);
	uint16_t m = 'M', g = 0;
	CGSize adv = { 0, 0 };
	CTFontGetGlyphsForCharacters(font, &m, &g, 1);
	CTFontGetAdvancesForGlyphs(font, 0, &g, &adv, 1);
	/* 画面の点 (1/3 pt) に揃える。升目の間に隙間が見えないように */
	cw = adv.w > 1 ? (long)(adv.w * 3 + 0.5) / 3.0 : size * 0.6;
	ascent = (long)(CTFontGetAscent(font) * 3 + 0.999) / 3.0;
	ch = ascent + (long)((CTFontGetDescent(font) + CTFontGetLeading(font)) * 3 + 2.999) / 3.0;
}

- (void)zoom:(CGFloat)d
{
	if (size + d >= 7 && size + d <= 28) {
		size += d;
		[self loadFont];
		[self relayout];
		[self setNeedsDisplay];
	}
}

/* 大きさが決まった時と、変わった時。初めての時にシェルを起こす */
- (void)relayout
{
	CGSize s = [self bounds].s;
	int cols = (int)((s.w - PAD * 2) / cw), rows = (int)((s.h - PAD * 2) / ch);
	if (cols < 8 || rows < 2) {
		return;
	}
	if (t == NULL) {
		t = term_new(rows, cols, term_reply, &fd);
		[self start];
	} else if (rows != term_rows(t) || cols != term_cols(t)) {
		term_resize(t, rows, cols);
		if (fd >= 0) {
			shell_resize(fd, rows, cols);
		}
		back = 0;
		[self setNeedsDisplay];
	}
}

- (void)layoutSubviews
{
	[self relayout];
}

- (void)print:(const char *)s
{
	term_feed(t, s, strlen(s));
	[self setNeedsDisplay];
}

- (void)start
{
	const char *home = getenv("HOME");
	NSBundle *b = [NSBundle mainBundle];
	NSString *bb = [b pathForResource:@"busybox" ofType:nil], *list = [b pathForResource:@"applets" ofType:@"txt"],
		 *su = [b pathForResource:@"su" ofType:nil];
	snprintf(dir, sizeof(dir), "%s/Library/ydkterm", home ? home : "/tmp");
	if (bb == nil || list == nil) {
		[self print:"busybox が束の中に無い\r\n"];
		return;
	}
	[self print:"\033[1;36mYdkTerm\033[0m  iOS on yadokari-xnu\r\n"];
	const char *mobile = "/var/mobile"; /* 脱獄した iPhone のターミナルと同じ所から始める */
	if (shell_prepare([bb UTF8String], [list UTF8String], dir) != 0 || (su != nil && shell_add(dir, "su", [su UTF8String]) != 0) ||
	    (fd = shell_start(dir, access(mobile, 5) == 0 ? mobile : dir, "mobile", term_rows(t), term_cols(t), &pid)) < 0) {
		[self print:"\033[31mシェルを起こせない\033[0m: "];
		[self print:shell_error()];
		[self print:"\r\nEnter でもう一度\r\n"];
		return;
	}
	int f = fd, p = pid;
	src = dispatch_source_create(&_dispatch_source_type_read, (uintptr_t)f, 0, (dispatch_queue_t)&_dispatch_main_q);
	dispatch_source_set_event_handler(src, ^{
		[self readable];
	});
	dispatch_source_set_cancel_handler(src, ^{
		shell_end(f, p);
	});
	dispatch_resume(src);
}

- (void)readable
{
	static char b[65536];
	long n = shell_read(fd, b, sizeof(b));
	if (n < 0) {
		return;
	}
	if (n == 0) {
		dispatch_source_cancel(src);
		dispatch_release(src);
		src = NULL;
		fd = -1;
		[self print:"\r\n\033[2m[終わり。Enter で新しいシェル]\033[0m\r\n"];
		return;
	}
	int r0, c0, r1, c1;
	term_cursor(t, &r0, &c0);
	term_feed(t, b, (size_t)n);
	term_cursor(t, &r1, &c1);
	if (back > 0) {
		[self setNeedsDisplay];
		return;
	}
	int first = -1, last = -1;
	for (int r = 0; r < term_rows(t); r++) {
		if (term_take_dirty(t, r) || r == r0 || r == r1) {
			first = first < 0 ? r : first;
			last = r;
		}
	}
	CGFloat w = [self bounds].s.w;
	[self setNeedsDisplayInRect:(CGRect){ { 0, PAD + first * ch }, { w, (last - first + 1) * ch } }];
}

- (void)send:(const char *)s
{
	if (back != 0) {
		back = 0;
		[self setNeedsDisplay];
	}
	if (fd >= 0) {
		(void)shell_write(fd, s, strlen(s));
	} else if (t != NULL && s[0] == '\r') {
		[self start];
	}
}

- (void)setCtrlKey:(UIView *)v
{
	ctrlKey = v;
}

- (void)toggleCtrl
{
	ctrl = !ctrl;
	[ctrlKey setBackgroundColor:color(ctrl ? 0x2f7d6b : KEY_BG)];
}

- (void)paste
{
	const char *s = [[[UIPasteboard generalPasteboard] string] UTF8String];
	if (s != NULL && t != NULL) {
		if (term_paste_mode(t)) {
			[self send:"\033[200~"];
		}
		[self send:s];
		if (term_paste_mode(t)) {
			[self send:"\033[201~"];
		}
	}
}

/* ---- 文字の入力 ---- */

- (BOOL)canBecomeFirstResponder
{
	return YES;
}
- (BOOL)hasText
{
	return YES;
}
- (long)autocorrectionType
{
	return 1;
}
- (long)autocapitalizationType
{
	return 0;
}
- (long)spellCheckingType
{
	return 1;
}
- (long)smartQuotesType
{
	return 1;
}
- (long)smartDashesType
{
	return 1;
}
- (long)smartInsertDeleteType
{
	return 1;
}
- (long)keyboardType
{
	return 1; /* ASCII */
}
- (long)keyboardAppearance
{
	return 1; /* 暗い色 */
}

- (void)insertText:(NSString *)s
{
	unsigned short c = [s length] == 1 ? [s characterAtIndex:0] : 0;
	if (c == '\n') {
		[self send:"\r"];
	} else if (ctrl && c >= '@' && c < 0x7f) {
		char b[2] = { (char)(c & 0x1f), 0 };
		[self toggleCtrl];
		[self send:b];
	} else {
		[self send:[s UTF8String]];
	}
}

- (void)deleteBackward
{
	[self send:"\177"];
}

- (BOOL)key:(UIKey *)k
{
	long code = [k keyCode], mod = [k modifierFlags];
	BOOL app = t != NULL && term_app_cursor(t);
	if (mod & MOD_CMD) {
		if (code == 0x19) { /* Cmd+V */
			[self paste];
			return YES;
		}
		return NO;
	}
	switch (code) {
	case 0x29:
		[self send:"\033"];
		return YES;
	case 0x2b:
		[self send:"\t"];
		return YES;
	case 0x4f:
		[self send:app ? "\033OC" : "\033[C"];
		return YES;
	case 0x50:
		[self send:app ? "\033OD" : "\033[D"];
		return YES;
	case 0x51:
		[self send:app ? "\033OB" : "\033[B"];
		return YES;
	case 0x52:
		[self send:app ? "\033OA" : "\033[A"];
		return YES;
	case 0x4a:
		[self send:"\033[H"];
		return YES;
	case 0x4d:
		[self send:"\033[F"];
		return YES;
	case 0x4b:
		[self send:"\033[5~"];
		return YES;
	case 0x4e:
		[self send:"\033[6~"];
		return YES;
	case 0x4c:
		[self send:"\033[3~"];
		return YES;
	}
	if (mod & MOD_CTRL) {
		NSString *s = [k charactersIgnoringModifiers];
		unsigned short c = [s length] == 1 ? [s characterAtIndex:0] : 0;
		if (c >= '@' && c < 0x7f) {
			char b[2] = { (char)(c & 0x1f), 0 };
			[self send:b];
			return YES;
		}
	}
	return NO;
}

- (void)pressesBegan:(NSSet *)p withEvent:(UIEvent *)e
{
	NSArray *a = [p allObjects];
	BOOL used = NO;
	for (unsigned long i = 0; i < [a count]; i++) {
		UIKey *k = [(UIPress *)[a objectAtIndex:i] key];
		used = (k != nil && [self key:k]) || used;
	}
	if (!used) {
		[super pressesBegan:p withEvent:e];
	}
}

- (void)tapped:(id)g
{
	(void)g;
	[self becomeFirstResponder];
}

- (void)panned:(UIPanGestureRecognizer *)g
{
	if (t == NULL) {
		return;
	}
	if ([g state] == 1) {
		panFrom = back;
	}
	int b = panFrom + (int)([g translationInView:self].y / ch), top = term_history(t);
	b = b < 0 ? 0 : b > top ? top : b;
	if (b != back) {
		back = b;
		[self setNeedsDisplay];
	}
}

/* ---- 描く ---- */

static void
fill(CGContextRef c, uint32_t rgb)
{
	CGContextSetRGBFillColor(c, (rgb >> 16) / 255.0, (rgb >> 8 & 255) / 255.0, (rgb & 255) / 255.0, 1);
}

/* 升目 1 つの色。カーソルの下は裏返す */
static void
cell_color(const struct term_cell *c, bool cursor, uint32_t *fg, uint32_t *bg)
{
	uint32_t f = c->fg;
	if ((c->attr & TERM_BOLD) && (f & TERM_PAL) && (f & 0xffffff) < 8) {
		f += 8;
	}
	*fg = term_rgb(f, FG);
	*bg = term_rgb(c->bg, BG);
	if (((c->attr & TERM_INVERSE) != 0) != cursor) {
		uint32_t x = *fg;
		*fg = *bg;
		*bg = x;
	}
	if (c->attr & TERM_DIM) {
		*fg = (*fg >> 1 & 0x7f7f7f) + (*bg >> 1 & 0x7f7f7f);
	}
	if (c->attr & TERM_HIDDEN) {
		*fg = *bg;
	}
}

/* Menlo に無い文字は、Core Text に代わりのフォントを選ばせる */
- (void)drawOther:(const struct term_cell *)c x:(CGFloat)x y:(CGFloat)y in:(CGContextRef)g
{
	uint16_t u[4];
	long n = 0;
	const uint32_t both[2] = { c->ch, c->comb };
	for (int i = 0; i < 2 && both[i] != 0; i++) {
		if (both[i] >= 0x10000) {
			u[n++] = (uint16_t)(0xd800 + ((both[i] - 0x10000) >> 10));
			u[n++] = (uint16_t)(0xdc00 + ((both[i] - 0x10000) & 0x3ff));
		} else {
			u[n++] = (uint16_t)both[i];
		}
	}
	const void *k[2] = { kCTFontAttributeName, kCTForegroundColorFromContextAttributeName }, *v[2] = { font, kCFBooleanTrue };
	CFTypeRef d = CFDictionaryCreate(NULL, k, v, 2, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	CFTypeRef s = CFStringCreateWithCharacters(NULL, u, n), a = CFAttributedStringCreate(NULL, s, d);
	CFTypeRef line = CTLineCreateWithAttributedString(a);
	if (line != NULL) {
		CGContextSetTextPosition(g, x, y);
		CTLineDraw(line, g);
		CFRelease(line);
	}
	CFRelease(a);
	CFRelease(s);
	CFRelease(d);
}

- (void)drawRow:(int)r height:(CGFloat)h cursor:(int)cur in:(CGContextRef)g
{
	int n;
	const struct term_cell *l = term_line(t, r - back, &n);
	CGFloat top = h - PAD - r * ch, base = top - ascent; /* 原点は左下 */
	uint16_t glyph[256];
	CGPoint pos[256];
	for (int i = 0; l != NULL && i < n;) {
		uint32_t fg, bg, f2, b2;
		cell_color(&l[i], i == cur, &fg, &bg);
		int e = i, k = 0;
		bool strong = (l[i].attr & TERM_BOLD) != 0;
		uint8_t lines = l[i].attr & (TERM_UNDER | TERM_STRIKE);
		for (; e < n && e - i < 256; e++) {
			cell_color(&l[e], e == cur || (l[e].width == 0 && e - 1 == cur), &f2, &b2);
			if (f2 != fg || b2 != bg || ((l[e].attr & TERM_BOLD) != 0) != strong || (l[e].attr & (TERM_UNDER | TERM_STRIKE)) != lines) {
				break;
			}
		}
		CGFloat x = PAD + i * cw, w = (e - i) * cw;
		if (bg != BG) {
			fill(g, bg);
			CGContextFillRect(g, (CGRect){ { x, top - ch }, { w, ch } });
		}
		fill(g, fg);
		if (lines & TERM_UNDER) {
			CGContextFillRect(g, (CGRect){ { x, base - 1.5 }, { w, 0.7 } });
		}
		if (lines & TERM_STRIKE) {
			CGContextFillRect(g, (CGRect){ { x, base + ascent * 0.3 }, { w, 0.7 } });
		}
		CFTypeRef use = strong ? bold : font;
		for (int j = i; j < e; j++) {
			const struct term_cell *c = &l[j];
			uint16_t u = (uint16_t)c->ch, one = 0;
			if (c->ch == 0 || c->ch == ' ') {
				continue;
			}
			if (c->ch < 0x10000 && c->comb == 0 && c->width == 1 && CTFontGetGlyphsForCharacters(use, &u, &one, 1) && one != 0) {
				glyph[k] = one;
				pos[k++] = (CGPoint){ PAD + j * cw, base };
			} else {
				[self drawOther:c x:PAD + j * cw y:base in:g];
			}
		}
		if (k > 0) {
			CGContextSetTextPosition(g, 0, 0);
			CTFontDrawGlyphs(use, glyph, pos, (size_t)k, g);
		}
		i = e;
	}
}

- (void)drawRect:(CGRect)r
{
	CGContextRef g = UIGraphicsGetCurrentContext();
	CGFloat h = [self bounds].s.h;
	fill(g, BG);
	CGContextFillRect(g, r);
	if (t == NULL) {
		return;
	}
	CGContextTranslateCTM(g, 0, h);
	CGContextScaleCTM(g, 1, -1);
	CGContextSetTextMatrix(g, (CGAffineTransform){ 1, 0, 0, 1, 0, 0 });
	int row, col, a = (int)((r.o.y - PAD) / ch), z = (int)((r.o.y + r.s.h - PAD) / ch) + 1;
	bool on = term_cursor(t, &row, &col);
	a = a < 0 ? 0 : a;
	z = z > term_rows(t) ? term_rows(t) : z;
	for (int i = a; i < z; i++) {
		[self drawRow:i height:h cursor:on && i - back == row ? col : -1 in:g];
	}
}
@end

/* ---- 画面の組み立て ---- */

static const struct {
	const char *title, *send; /* send が NULL のものは、番号で分ける */
} keys[] = { { "esc", "\033" }, { "tab", "\t" }, { "ctrl", NULL }, { "^C", "\003" }, { "\xe2\x86\x90", "\033[D" }, { "\xe2\x86\x91", "\033[A" },
	{ "\xe2\x86\x93", "\033[B" }, { "\xe2\x86\x92", "\033[C" }, { "/", "/" }, { "|", "|" }, { "-", "-" }, { "~", "~" }, { "Paste", NULL },
	{ "A-", NULL }, { "A+", NULL } };
enum { KEY_CTRL = 2, KEY_PASTE = 12, KEY_SMALL = 13, KEY_BIG = 14, NKEYS = sizeof(keys) / sizeof(keys[0]) };

@interface YdkTermController : UIViewController {
	YdkTermView *term;
	UIScrollView *bar;
	CGFloat keyboard;
}
@end

@implementation YdkTermController
- (void)viewDidLoad
{
	[super viewDidLoad];
	UIView *root = [self view];
	[root setBackgroundColor:color(BG)];
	term = [[YdkTermView alloc] initWithFrame:(CGRect){ { 0, 0 }, { 0, 0 } }];
	bar = [[UIScrollView alloc] initWithFrame:(CGRect){ { 0, 0 }, { 0, 0 } }];
	[bar setBackgroundColor:color(0x20262c)];
	[bar setShowsHorizontalScrollIndicator:NO];
	CGFloat x = 4;
	for (int i = 0; i < NKEYS; i++) {
		UIButton *b = [UIButton buttonWithType:0];
		CGFloat w = strlen(keys[i].title) > 3 ? 56 : 42;
		[b setTitle:[NSString stringWithUTF8String:keys[i].title] forState:0];
		[b setTitleColor:color(FG) forState:0];
		[[b titleLabel] setFont:[UIFont systemFontOfSize:16]];
		[b setBackgroundColor:color(KEY_BG)];
		if (i == KEY_CTRL) {
			[term setCtrlKey:b];
		}
		[b setTag:i];
		[b setFrame:(CGRect){ { x, 5 }, { w, BAR - 10 } }];
		[b addTarget:self action:@selector(key:) forControlEvents:1ul << 6];
		[bar addSubview:b];
		x += w + 5;
	}
	[bar setContentSize:(CGSize){ x, BAR }];
	[root addSubview:term];
	[root addSubview:bar];
	[[NSNotificationCenter defaultCenter] addObserver:self selector:@selector(keyboardMoved:) name:UIKeyboardWillChangeFrameNotification object:nil];
}

- (void)key:(UIButton *)b
{
	long i = [b tag];
	switch (i) {
	case KEY_CTRL:
		[term toggleCtrl];
		break;
	case KEY_PASTE:
		[term paste];
		break;
	case KEY_SMALL:
	case KEY_BIG:
		[term zoom:i == KEY_BIG ? 1 : -1];
		break;
	default:
		if (i >= 0 && i < NKEYS) {
			[term send:keys[i].send];
		}
	}
	[term becomeFirstResponder];
}

- (void)keyboardMoved:(NSNotification *)n
{
	CGRect r = [(NSValue *)[[n userInfo] objectForKey:UIKeyboardFrameEndUserInfoKey] CGRectValue];
	CGFloat over = [[self view] bounds].s.h - r.o.y;
	keyboard = r.s.h > 0 && over > 0 ? over : 0;
	[[self view] setNeedsLayout];
}

- (void)viewDidLayoutSubviews
{
	[super viewDidLayoutSubviews];
	CGSize s = [[self view] bounds].s;
	UIEdgeInsets in = [[self view] safeAreaInsets];
	CGFloat low = s.h - (keyboard > in.bottom ? keyboard : in.bottom) - BAR;
	[bar setFrame:(CGRect){ { 0, low }, { s.w, BAR } }];
	[term setFrame:(CGRect){ { 0, in.top }, { s.w, low - in.top } }];
}

- (void)viewDidAppear:(BOOL)a
{
	[super viewDidAppear:a];
	[term relayout];
	[term becomeFirstResponder];
}

- (long)preferredStatusBarStyle
{
	return 1; /* 白い文字 */
}
@end

@interface YdkTermDelegate : UIResponder <UIApplicationDelegate> {
	UIWindow *window;
}
@end
@implementation YdkTermDelegate
- (BOOL)application:(id)app didFinishLaunchingWithOptions:(NSDictionary *)o
{
	(void)app;
	(void)o;
	window = [[UIWindow alloc] initWithFrame:[[UIScreen mainScreen] bounds]];
	[window setRootViewController:[YdkTermController new]];
	[window makeKeyAndVisible];
	return YES;
}
@end

int
main(int argc, char **argv)
{
	return UIApplicationMain(argc, argv, nil, @"YdkTermDelegate");
}
