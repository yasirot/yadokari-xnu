/*
 * Safari のスクロールの重さの見当 (internal/design/arm64.md): Safari の使う本物の部品 (JavaScriptCore、CoreGraphics) を、小さな環境で ARM と x86_64 から
 * 同じように呼んで時間を比べる。窓も GPU も要らない部分だけ。
 *   webbench js    JavaScript。「初」は 1 回目 (読んで、変換して、走る)、「後」は同じ関数を続けた時の 1 回
 *   webbench new   毎回違うコードを走らせる (新しいページのスクリプトの形)
 *   webbench churn [回] [スレッド]  コードを作っては捨てるのを続ける (長く開いたページの形。jit.c の「区画」の試験)。回ごとの時間が伸びず、答えが合うこと
 *   webbench cg    ビットマップに描く
 *   webbench mem   大きいコピー
 * libSystem だけに結び、ほかは dlopen する (build-dyn.sh)
 */
typedef unsigned char u8;
typedef unsigned long u64;
extern int printf(const char *, ...);
extern int snprintf(char *, u64, const char *, ...);
extern void *dlopen(const char *, int);
extern void *dlsym(void *, const char *);
extern char *dlerror(void);
extern u64 clock_gettime_nsec_np(int);
extern int strcmp(const char *, const char *);
extern void *memcpy(void *, const void *, u64);
extern void *memset(void *, int, u64);
extern void *malloc(u64);
extern int fflush(void *);
extern int atoi(const char *);

static double now(void) { return (double)clock_gettime_nsec_np(8) / 1e6; } /* CLOCK_UPTIME_RAW、ms */

/* --- JavaScriptCore --- */
typedef void *P;
static P (*ctx_new)(P);
static P (*str_new)(const char *);
static void (*str_free)(P);
static P (*eval)(P, P, P, P, int, P *);
static double (*to_num)(P, P, P *);
static P ctx;

static int js_open(void)
{
	P h = dlopen("/System/Library/Frameworks/JavaScriptCore.framework/Versions/A/JavaScriptCore", 2);
	if (!h) {
		printf("webbench: JavaScriptCore を開けない: %s\n", dlerror());
		return 0;
	}
	ctx_new = dlsym(h, "JSGlobalContextCreate");
	str_new = dlsym(h, "JSStringCreateWithUTF8CString");
	str_free = dlsym(h, "JSStringRelease");
	eval = dlsym(h, "JSEvaluateScript");
	to_num = dlsym(h, "JSValueToNumber");
	double t = now();
	ctx = ctx_new(0);
	printf("webbench: js_context %.2f ms\n", now() - t);
	return ctx != 0;
}
static double run(const char *src)
{
	P s = str_new(src), exc = 0, v = eval(ctx, s, 0, 0, 1, &exc);
	str_free(s);
	return exc || !v ? -1 : to_num(ctx, v, 0);
}

static const struct {
	const char *name, *def;
} js[] = {
	{"int_loop", "function f(){var x=1;for(var i=0;i<300000;i++)x=(x*31+i)|0;return x&1023}"},
	{"objects", "function f(){var a=[];for(var i=0;i<20000;i++)a.push({x:i,y:i*2,k:'n'+(i&15)});var s=0;for(var i=0;i<a.length;i++)s+=a[i].x+a[i].y;return s%1000}"},
	{"strings", "function f(){var s='';for(var i=0;i<20000;i++)s+=String.fromCharCode(97+i%26);var n=0;s.replace(/[aeiou]+/g,function(m){n+=m.length;return m});return n}"},
	{"json", "function f(){var o=[];for(var i=0;i<2000;i++)o.push({id:i,t:'item '+i,v:[i,i+1,i+2]});return JSON.parse(JSON.stringify(o)).length}"},
	{"sort_map", "function f(){var a=[],m=new Map;for(var i=0;i<10000;i++){a.push((i*7919)%10007);m.set('k'+(i%997),i)}a.sort(function(x,y){return x-y});return a[10]+m.size}"},
	{"float_array", "function f(){var a=new Float32Array(50000);for(var k=0;k<4;k++)for(var i=0;i<a.length;i++)a[i]=a[i]*0.5+Math.sqrt(i);return a[100]|0}"},
};
static void b_js(void)
{
	for (unsigned k = 0; k < sizeof js / sizeof *js; k++) {
		run(js[k].def);
		double t0 = now(), r = run("f()"), t1 = now();
		for (int i = 0; i < 40; i++)
			run("f()"); /* 上の段の JIT まで上がるのを待つ */
		double t2 = now();
		for (int i = 0; i < 20; i++)
			run("f()");
		printf("webbench: js_%-12s 初 %9.3f 後 %9.3f ms (答え %.0f)\n", js[k].name, t1 - t0, (now() - t2) / 20, r);
		fflush(0);
	}
}
static void b_new(void)
{
	static char b[4096];
	double t = now(), sum = 0;
	for (int i = 0; i < 400; i++) {
		snprintf(b, sizeof b,
			"(function(){function A%d(v){this.v=v;this.n=null}A%d.prototype.add=function(x){var a=new A%d(x+%d);a.n=this;return a};"
			"var h=new A%d(0);for(var i=0;i<60;i++)h=h.add(i);var s=0;while(h){s+=h.v;h=h.n}"
			"var o={k%d:s,m:[1,2,3].map(function(x){return x*%d})};return o.k%d%%100+o.m[1]})()",
			i, i, i, i, i, i, i, i);
		sum += run(b);
	}
	printf("webbench: new_scripts_400 %.2f ms (答え %.0f)\n", now() - t, sum);
}

/* コードを作っては捨てる。答えは C の側でも計算して比べる */
static int churn_n = 40, churn_thr = 2;
static volatile int churn_bad;
static void *churn(void *arg)
{
	const long me = (long)arg;
	char b[1024];
	P h = dlopen("/System/Library/Frameworks/JavaScriptCore.framework/Versions/A/JavaScriptCore", 2), c = ctx_new(0), g = c;
	void (*rel)(P) = dlsym(h, "JSGlobalContextRelease");
	double first = 0;
	for (int r = 0; r < churn_n; r++) {
		if (r % 8 == 7) { /* ページを替える */
			rel(c);
			c = g = ctx_new(0);
		}
		double t = now();
		for (int i = 0; i < 150; i++) {
			const long id = me * 1000000 + r * 150 + i;
			snprintf(b, sizeof b,
				"(function(){function A%ld(v){this.v=v;this.n=null}A%ld.prototype.add=function(x){var a=new A%ld(x+%ld);a.n=this;return a};"
				"var s=0;for(var k=0;k<40;k++){var h=new A%ld(0);for(var i=0;i<60;i++)h=h.add(i);s=0;while(h){s+=h.v;h=h.n}}"
				"var o={k%ld:s};return o.k%ld%%100+%ld*2})()", id, id, id, id, id, id, id, id);
			P str = str_new(b), exc = 0, v = eval(g, str, 0, 0, 1, &exc);
			str_free(str);
			double got = exc || !v ? -1 : to_num(g, v, 0), want = (double)((1770 + 60 * id) % 100 + 2 * id);
			if (got != want && churn_bad++ < 5)
				printf("webbench: NG churn %ld: 答え %.0f、本当は %.0f\n", id, got, want);
		}
		double ms = now() - t;
		first = r == 1 ? ms : first; /* 0 回目は、部品の読み込みを含む */
		if (r % 8 == 1 || r == churn_n - 1) {
			printf("webbench: churn スレッド %ld 回 %d: %.1f ms (1 回目の %.2f 倍)\n", me, r, ms, ms / first);
			fflush(0);
		}
	}
	return 0;
}
/* 呼び出しをせずに回り続けるスレッド (変換したコードから自分では出ない)。区画を空ける時に外へ出せること */
static volatile int spin_stop;
static volatile u64 spin_count;
static void *spinner(void *arg)
{
	while (!spin_stop)
		spin_count++;
	return arg;
}
static void b_churn(void)
{
	int (*pc)(P *, P, void *(*)(void *), void *) = dlsym((P)-2, "pthread_create"), (*pj)(P, P *) = dlsym((P)-2, "pthread_join");
	P t[8], sp;
	double t0 = now();
	pc(&sp, 0, spinner, 0);
	for (long i = 1; i < churn_thr; i++)
		pc(&t[i], 0, churn, (void *)i);
	churn(0);
	for (long i = 1; i < churn_thr; i++)
		pj(t[i], 0);
	spin_stop = 1;
	pj(sp, 0);
	printf("webbench: 回り続けたスレッド %lu 回\n", spin_count);
	printf("webbench: churn %d 回 × %d 本 %.0f ms、NG %d\n", churn_n, churn_thr, now() - t0, churn_bad);
}

/* --- CoreGraphics --- */
typedef struct { double x, y, w, h; } R;
typedef struct { double x, y; } Pt;
typedef struct { double w, h; } Sz;
#define W 1600
#define H 1000
static void b_cg(void)
{
	P h = dlopen("/System/Library/Frameworks/CoreGraphics.framework/Versions/A/CoreGraphics", 2);
	if (!h) {
		printf("webbench: CoreGraphics を開けない: %s\n", dlerror());
		return;
	}
#define F(ret, name, ...) ret (*name)(__VA_ARGS__) = dlsym(h, #name)
	F(P, CGColorSpaceCreateDeviceRGB, void);
	F(P, CGBitmapContextCreate, P, u64, u64, u64, u64, P, unsigned);
	F(void, CGContextSetRGBFillColor, P, double, double, double, double);
	F(void, CGContextFillRect, P, R);
	F(void, CGContextAddArc, P, double, double, double, double, double, int);
	F(void, CGContextFillPath, P);
	F(P, CGBitmapContextCreateImage, P);
	F(void, CGContextDrawImage, P, R, P);
	F(P, CGGradientCreateWithColorComponents, P, const double *, const double *, u64);
	F(void, CGContextDrawLinearGradient, P, P, Pt, Pt, unsigned);
	F(void, CGContextSetShadow, P, Sz, double);
	F(void, CGImageRelease, P);
	P cs = CGColorSpaceCreateDeviceRGB();
	u8 *px = malloc((u64)W * H * 4);
	memset(px, 0xff, (u64)W * H * 4);
	P c = CGBitmapContextCreate(px, W, H, 8, W * 4, cs, 2 | 2 << 12), c2 = CGBitmapContextCreate(0, 600, 400, 8, 2400, cs, 2 | 2 << 12);
	if (!c || !c2) {
		printf("webbench: CGBitmapContextCreate が失敗\n");
		return;
	}
	const double comp[8] = {1, .2, .1, 1, .1, .3, 1, .5}, loc[2] = {0, 1};
	P g = CGGradientCreateWithColorComponents(cs, comp, loc, 2);
	CGContextDrawLinearGradient(c2, g, (Pt){0, 0}, (Pt){600, 400}, 3);
	P im = CGBitmapContextCreateImage(c2);
#define T(name, n, ...)                                                                                   \
	do {                                                                                              \
		double t0 = now();                                                                        \
		__VA_ARGS__;                                                                              \
		double t1 = now();                                                                        \
		for (int i = 0; i < (n); i++) {                                                           \
			__VA_ARGS__;                                                                      \
		}                                                                                         \
		printf("webbench: cg_%-12s 初 %9.3f 後 %9.3f ms\n", name, t1 - t0, (now() - t1) / (n)); \
		fflush(0);                                                                                \
	} while (0)
	T("fill_opaque", 60, CGContextSetRGBFillColor(c, .9, .9, 1, 1); CGContextFillRect(c, (R){0, 0, W, H}));
	T("fill_alpha", 60, CGContextSetRGBFillColor(c, .2, .4, 1, .3); CGContextFillRect(c, (R){0, 0, W, H}));
	T("gradient", 20, CGContextDrawLinearGradient(c, g, (Pt){0, 0}, (Pt){W, H}, 3));
	T("image_1to1", 60, CGContextDrawImage(c, (R){10, 10, 600, 400}, im));
	T("image_scale", 20, CGContextDrawImage(c, (R){0, 0, 1500, 950}, im));
	T("circles_200", 20, for (int k = 0; k < 200; k++) { CGContextAddArc(c, 50 + k * 7 % 1500, 50 + k * 13 % 900, 20, 0, 6.28, 0); CGContextFillPath(c); });
	CGContextSetShadow(c, (Sz){4, -4}, 12);
	T("shadow_box", 20, CGContextFillRect(c, (R){100, 100, 400, 300}));
	u64 sum = 0;
	for (u64 i = 0; i < (u64)W * H * 4; i += 997)
		sum += px[i];
	printf("webbench: cg の画素の和 %lu\n", sum);
	CGImageRelease(im);
}
static void b_mem(void)
{
	u64 n = 24ul << 20;
	u8 *a = malloc(n), *b = malloc(n);
	memset(a, 1, n);
	memset(b, 2, n);
	double t = now();
	for (int i = 0; i < 40; i++)
		memcpy(i & 1 ? a : b, i & 1 ? b : a, n);
	printf("webbench: memcpy_24MB 後 %.3f ms\n", (now() - t) / 40);
}

int main(int argc, char **argv)
{
	const char *m = argc > 1 ? argv[1] : "js";
	if (!strcmp(m, "cg"))
		b_cg();
	else if (!strcmp(m, "mem"))
		b_mem();
	else if (js_open()) {
		churn_n = argc > 2 ? atoi(argv[2]) : churn_n;
		churn_thr = argc > 3 ? atoi(argv[3]) : churn_thr;
		!strcmp(m, "churn") ? b_churn() : !strcmp(m, "new") ? b_new() : b_js();
	}
	printf("webbench: %s おわり\n", m);
	return churn_bad != 0;
}
