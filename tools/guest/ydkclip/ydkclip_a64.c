/*
 * SPDX-License-Identifier: MIT
 *
 * ydkclip (ARM64 クロスビルド版): SDK なしで clang -target arm64-apple-macos13 + ld64.lld だけで
 * 組めるゲスト側エージェント (LaunchAgent)。
 * - クリップボード共有 (kern.ydk_clip_seq / kern.ydk_clip_text)
 * - 外部コマンド実行 (kern.ydk_run)
 * - シームレスモード (kern.ydk_seamless_wins / kern.ydk_seamless_cmd):
 *   マルチディスプレイ解像度・HiDPI 自動調整、ディスプレイ配置同期、CGWindowList 40Hz 同期。
 */
#include <stddef.h>
#include <stdint.h>

typedef void *id;
typedef void *SEL;
typedef void *pthread_t;
typedef void *posix_spawn_file_actions_t;
typedef int pid_t;
typedef unsigned short mode_t;

extern void *__stderrp;
extern int *__error(void);
extern char ***_NSGetEnviron(void);

int fprintf(void *f, const char *fmt, ...);
int fflush(void *f);
void *malloc(size_t n);
void free(void *p);
size_t strlen(const char *s);
int strcmp(const char *a, const char *b);
void *memcpy(void *dst, const void *src, size_t n);
void *memset(void *dst, int c, size_t n);
int memcmp(const void *a, const void *b, size_t n);
int strncmp(const char *a, const char *b, size_t n);
int atoi(const char *s);
int sscanf(const char *s, const char *fmt, ...);
char *strerror(int err);
int usleep(unsigned usec);
int sysctlbyname(const char *name, void *oldp, size_t *oldlenp, void *newp, size_t newlen);
int posix_spawn_file_actions_init(posix_spawn_file_actions_t *fa);
int posix_spawn_file_actions_destroy(posix_spawn_file_actions_t *fa);
int posix_spawn_file_actions_addopen(posix_spawn_file_actions_t *fa, int fd, const char *path, int oflag, mode_t mode);
int posix_spawn_file_actions_adddup2(posix_spawn_file_actions_t *fa, int fd, int newfd);
int posix_spawn(pid_t *pid, const char *path, const posix_spawn_file_actions_t *fa, const void *attr, char *const argv[], char *const envp[]);
pid_t waitpid(pid_t pid, int *status, int options);
int pthread_create(pthread_t *t, const void *attr, void *(*fn)(void *), void *arg);
int pthread_detach(pthread_t t);
void *dlopen(const char *path, int mode);
void *dlsym(void *h, const char *name);
char *dlerror(void);

#define YDK_O_RDONLY 0x0000
#define YDK_O_WRONLY 0x0001
#define YDK_O_APPEND 0x0008
#define YDK_O_CREAT  0x0200
#define YDK_WNOHANG  1
#define YDK_ENOMEM   12
#define YDK_RTLD_NOW    2
#define YDK_RTLD_GLOBAL 8

#define RUN_MAX  1024
#define CLIP_MAX (1024 * 1024)

/* ホスト側と完全同一のプロトコル構造体を共有 */
#include "../../../src/ydkd-xnu/seamless_proto.h"

typedef const void *CFTypeRef;
typedef const void *CFArrayRef;
typedef const void *CFDictionaryRef;
typedef const void *CFStringRef;
typedef const void *CFNumberRef;
typedef const void *CGDisplayModeRef;
typedef void *CGDisplayConfigRef;
typedef long CFIndex;
typedef uint32_t CGDirectDisplayID;
typedef int32_t CGError;
typedef struct { double x, y; } YdkCGPoint;
typedef struct { double w, h; } YdkCGSize;
typedef struct { YdkCGPoint o; YdkCGSize s; } YdkCGRect;

static void *g_msg;
static SEL (*g_sel)(const char *);
static id (*g_cls)(const char *);
static void *(*g_pool_push)(void);
static void (*g_pool_pop)(void *);
#define M(ret, ...) ((ret(*)(id, SEL, ##__VA_ARGS__))g_msg)

static char *dup_str(const char *s)
{
	if (!s)
		return NULL;
	size_t n = strlen(s);
	char *p = (char *)malloc(n + 1);
	if (!p)
		return NULL;
	memcpy(p, s, n + 1);
	return p;
}

static int run_poll(char *b, size_t cap)
{
	size_t l = cap;
	if (sysctlbyname("kern.ydk_run", b, &l, NULL, 0) != 0)
		return -1;
	b[cap - 1] = 0;
	return b[0] != 0;
}

static void run_one(const char *cmd)
{
	posix_spawn_file_actions_t fa = NULL;
	posix_spawn_file_actions_init(&fa);
	posix_spawn_file_actions_addopen(&fa, 0, "/dev/null", YDK_O_RDONLY, 0);
	posix_spawn_file_actions_addopen(&fa, 1, "/tmp/ydkrun.log", YDK_O_WRONLY | YDK_O_CREAT | YDK_O_APPEND, 0644);
	posix_spawn_file_actions_adddup2(&fa, 1, 2);
	char *argv[] = {"/bin/sh", "-c", (char *)cmd, NULL};
	pid_t pid = -1;
	char **envp = *_NSGetEnviron();
	int e = posix_spawn(&pid, "/bin/sh", &fa, NULL, argv, envp);
	posix_spawn_file_actions_destroy(&fa);
	if (e)
		fprintf(__stderrp, "ydkclip: 外からのコマンドを起こせない (%s)\n", strerror(e));
	else
		fprintf(__stderrp, "ydkclip: 外からのコマンドを起こした (pid %d)\n", pid);
	fflush(__stderrp);
}

static void seamless_open_app(const char *app)
{
	if (!app || !*app)
		return;
	posix_spawn_file_actions_t fa = NULL;
	posix_spawn_file_actions_init(&fa);
	posix_spawn_file_actions_addopen(&fa, 0, "/dev/null", YDK_O_RDONLY, 0);
	posix_spawn_file_actions_addopen(&fa, 1, "/dev/null", YDK_O_WRONLY, 0);
	posix_spawn_file_actions_adddup2(&fa, 1, 2);
	char *argv[] = {"/usr/bin/open", "-a", (char *)app, NULL};
	pid_t pid = -1;
	char **envp = *_NSGetEnviron();
	posix_spawn(&pid, "/usr/bin/open", &fa, NULL, argv, envp);
	posix_spawn_file_actions_destroy(&fa);
}

static int seamless_is_ignored_owner(const char *owner, int32_t layer)
{
	if (strcmp(owner, "Window Server") == 0)
		return layer <= 25 || layer >= 500; /* メニュー (layer 101) は通し、カーソル窓 (layer 2147483630) は除外 */
	return strcmp(owner, "WindowManager") == 0 ||
	       strcmp(owner, "Wallpaper") == 0 ||
	       strcmp(owner, "WallpaperImageExtension") == 0 ||
	       strcmp(owner, "WallpaperVideoExtension") == 0 ||
	       strcmp(owner, "ScreenSaverEngine") == 0;
}

/* CoreGraphics / CoreFoundation 関数表 */
struct cg_api {
	CFIndex (*arr_cnt)(CFArrayRef);
	const void *(*arr_get)(CFArrayRef, CFIndex);
	const void *(*dict_get)(CFDictionaryRef, const void *);
	CFDictionaryRef (*dict_create)(const void *, const void **, const void **, CFIndex, const void *, const void *);
	unsigned char (*num_get)(CFNumberRef, CFIndex, void *);
	unsigned char (*str_get)(CFStringRef, char *, CFIndex, uint32_t);
	void (*release)(CFTypeRef);
	const void *k_bool_true;
	const void *k_type_dict_key_cb;
	const void *k_type_dict_val_cb;

	CGDirectDisplayID (*main_disp)(void);
	CGError (*active_list)(uint32_t, CGDirectDisplayID *, uint32_t *);
	uint32_t (*disp_unit)(CGDirectDisplayID);
	uint32_t (*disp_serial)(CGDirectDisplayID);
	YdkCGRect (*disp_bounds)(CGDirectDisplayID);
	CGDisplayModeRef (*copy_mode)(CGDirectDisplayID);
	CFArrayRef (*copy_all_modes)(CGDirectDisplayID, CFDictionaryRef);
	void (*mode_release)(CGDisplayModeRef);
	size_t (*mode_w)(CGDisplayModeRef);
	size_t (*mode_h)(CGDisplayModeRef);
	size_t (*mode_pw)(CGDisplayModeRef);
	size_t (*mode_ph)(CGDisplayModeRef);
	unsigned char (*mode_usable)(CGDisplayModeRef);
	CGError (*begin_cfg)(CGDisplayConfigRef *);
	CGError (*cfg_mode)(CGDisplayConfigRef, CGDirectDisplayID, CGDisplayModeRef, CFDictionaryRef);
	CGError (*cfg_origin)(CGDisplayConfigRef, CGDirectDisplayID, int32_t, int32_t);
	CGError (*complete_cfg)(CGDisplayConfigRef, uint32_t);
	CGError (*cancel_cfg)(CGDisplayConfigRef);
	CGError (*warp_cursor)(YdkCGPoint);
	CGError (*assoc_mouse)(int);

	CFArrayRef (*win_list)(uint32_t, uint32_t);
	unsigned char (*rect_dict)(CFDictionaryRef, YdkCGRect *);
	CFStringRef k_num, k_pid, k_layer, k_bounds, k_alpha, k_owner, k_name, k_show_dup;
};

struct target_mon {
	int pw, ph;
	int dpi;
	int wx, wy;
};

static uint32_t get_ordered_displays(const struct cg_api *g, CGDirectDisplayID out[YDK_SEAMLESS_MAX_DISP])
{
	uint32_t cnt = 0;
	if (!g->active_list || g->active_list(YDK_SEAMLESS_MAX_DISP, out, &cnt) != 0 || cnt == 0) {
		out[0] = g->main_disp();
		return 1;
	}
	/*
	 * Reims の display 0 (serial 0x52470001), display 1 (0x52470002), ... と必ず 1:1 対応させるため、
	 * CGDisplaySerialNumber の昇順で固定する (UnitNumber はカーネルの起動順で 0/1 が入れ替わることがある)。
	 */
	for (uint32_t i = 0; i < cnt; i++) {
		for (uint32_t j = i + 1; j < cnt; j++) {
			uint32_t si = g->disp_serial ? g->disp_serial(out[i]) : 0;
			uint32_t sj = g->disp_serial ? g->disp_serial(out[j]) : 0;
			uint32_t ki = si ? si : (g->disp_unit ? g->disp_unit(out[i]) : out[i]);
			uint32_t kj = sj ? sj : (g->disp_unit ? g->disp_unit(out[j]) : out[j]);
			if (kj < ki) {
				CGDirectDisplayID t = out[i];
				out[i] = out[j];
				out[j] = t;
			}
		}
	}
	return cnt;
}

static long abs_l(long v) { return v < 0 ? -v : v; }

/* ホストの MONITORS 通知に合わせて各ディスプレイの解像度 (HiDPI / 等倍) と相対配置を設定 */
static void apply_monitors_cmd(const struct cg_api *g, const char *s)
{
	if (!g->copy_all_modes || !g->begin_cfg || !g->cfg_mode || !g->complete_cfg)
		return;
	struct target_mon tm[YDK_SEAMLESS_MAX_DISP];
	memset(tm, 0, sizeof tm);
	int want_n = 0;
	const char *p = s;
	if (strncmp(p, "MONITORS ", 9) != 0)
		return;
	p += 9;
	want_n = atoi(p);
	while (*p && *p != ' ')
		p++;
	if (want_n < 1)
		return;
	if (want_n > YDK_SEAMLESS_MAX_DISP)
		want_n = YDK_SEAMLESS_MAX_DISP;
	int parsed = 0;
	while (*p && parsed < want_n) {
		while (*p == ' ')
			p++;
		int idx = 0, pw = 0, ph = 0, dpi = 96, wx = 0, wy = 0;
		if (sscanf(p, "%d:%dx%d@%d:%d,%d", &idx, &pw, &ph, &dpi, &wx, &wy) == 6 &&
		    idx >= 0 && idx < YDK_SEAMLESS_MAX_DISP) {
			tm[idx].pw = pw;
			tm[idx].ph = ph;
			tm[idx].dpi = dpi >= 96 ? dpi : 96;
			tm[idx].wx = wx;
			tm[idx].wy = wy;
			parsed++;
		}
		while (*p && *p != ' ')
			p++;
	}
	if (parsed == 0)
		return;

	CGDirectDisplayID disps[YDK_SEAMLESS_MAX_DISP];
	uint32_t nd = get_ordered_displays(g, disps);
	uint32_t apply_n = (uint32_t)parsed < nd ? (uint32_t)parsed : nd;

	/* 重複 (低解像度/HiDPI) モードも含めて全モード一覧を取る */
	CFDictionaryRef opts = NULL;
	if (g->dict_create && g->k_show_dup && g->k_bool_true) {
		const void *ks[1] = {g->k_show_dup};
		const void *vs[1] = {g->k_bool_true};
		opts = g->dict_create(NULL, ks, vs, 1, g->k_type_dict_key_cb, g->k_type_dict_val_cb);
	}

	CGDisplayConfigRef cfg = NULL;
	if (g->begin_cfg(&cfg) != 0 || !cfg) {
		if (opts)
			g->release(opts);
		return;
	}

	int chosen_lw[YDK_SEAMLESS_MAX_DISP] = {0};
	int chosen_lh[YDK_SEAMLESS_MAX_DISP] = {0};

	for (uint32_t i = 0; i < apply_n; i++) {
		int pw = tm[i].pw, ph = tm[i].ph, dpi = tm[i].dpi;
		int want_hidpi = dpi > 96;
		int want_lw = (int)((long)pw * 96 / dpi);
		int want_lh = (int)((long)ph * 96 / dpi);

		CFArrayRef modes = g->copy_all_modes(disps[i], opts);
		CGDisplayModeRef best = NULL;
		long best_score = 0x7fffffff;
		int best_lw = pw, best_lh = ph, best_pw = pw, best_ph = ph;

		if (modes) {
			CFIndex nm = g->arr_cnt(modes);
			fprintf(__stderrp, "ydkclip: display %u (id=%u serial=0x%x unit=%u) 目標=%dx%d@%d%% (論理%dx%d)、候補 %ld 個\n",
				i, disps[i],
				g->disp_serial ? g->disp_serial(disps[i]) : 0u,
				g->disp_unit ? g->disp_unit(disps[i]) : 0u,
				pw, ph, dpi * 100 / 96, want_lw, want_lh, (long)nm);
			for (CFIndex j = 0; j < nm; j++) {
				CGDisplayModeRef m = (CGDisplayModeRef)g->arr_get(modes, j);
				if (!m)
					continue;
				if (g->mode_usable && !g->mode_usable(m))
					continue;
				int mlw = (int)g->mode_w(m);
				int mlh = (int)g->mode_h(m);
				int mpw = g->mode_pw ? (int)g->mode_pw(m) : mlw;
				int mph = g->mode_ph ? (int)g->mode_ph(m) : mlh;
				int is_hidpi = mpw > mlw;
				if (j < 12)
					fprintf(__stderrp, "  mode[%ld]: %dx%d (px %dx%d%s)\n",
						(long)j, mlw, mlh, mpw, mph, is_hidpi ? " HiDPI" : "");

				long score = 0;
				if (want_hidpi) {
					/*
					 * HiDPI モニタ (例: 4K 150%): 真の HiDPI (実画素 3840x2160 等) を絶対優先。
					 * 非 HiDPI モードに落ちないように大きなペナルティを付ける。
					 */
					score = abs_l(mlw - want_lw) * 4 + abs_l(mlh - want_lh) * 4 +
						abs_l(mpw - pw) * 2 + abs_l(mph - ph) * 2;
					if (!is_hidpi)
						score += 100000;
					if (mpw < pw)
						score += (pw - mpw) * 4;
				} else {
					/* 等倍モニタ (例: WQHD 100%): 1x 等倍で pw x ph 完全一致を絶対優先 */
					score = abs_l(mlw - pw) * 6 + abs_l(mlh - ph) * 6 +
						abs_l(mpw - pw) * 2 + abs_l(mph - ph) * 2;
					if (is_hidpi)
						score += 100000;
				}
				if (score < best_score) {
					best_score = score;
					best = m;
					best_lw = mlw;
					best_lh = mlh;
					best_pw = mpw;
					best_ph = mph;
				}
			}
			if (best) {
				CGError e = g->cfg_mode(cfg, disps[i], best, NULL);
				fprintf(__stderrp, "ydkclip: display %u → %dx%d (px %dx%d) 設定 err=%d\n",
					i, best_lw, best_lh, best_pw, best_ph, e);
				chosen_lw[i] = best_lw;
				chosen_lh[i] = best_lh;
			}
			g->release(modes);
		}
		if (chosen_lw[i] <= 0) {
			YdkCGRect b = g->disp_bounds(disps[i]);
			chosen_lw[i] = (int)b.s.w;
			chosen_lh[i] = (int)b.s.h;
		}
	}

	/* ディスプレイ相対配置を Windows のモニタ並び (左右・上下) に合わせる */
	if (g->cfg_origin && apply_n >= 1) {
		g->cfg_origin(cfg, disps[0], 0, 0);
		int cur_right = chosen_lw[0];
		int cur_left = 0;
		for (uint32_t i = 1; i < apply_n; i++) {
			int ox = cur_right, oy = 0;
			if (tm[i].wx < tm[0].wx) {
				cur_left -= chosen_lw[i];
				ox = cur_left;
			} else {
				ox = cur_right;
				cur_right += chosen_lw[i];
			}
			/* Windows 上での Y 相対位置を Display 0 の論理高さ比で反映 */
			if (tm[0].ph > 0)
				oy = (int)((long)(tm[i].wy - tm[0].wy) * (long)chosen_lh[0] / (long)tm[0].ph);
			g->cfg_origin(cfg, disps[i], ox, oy);
			fprintf(__stderrp, "ydkclip: display %u 配置 origin=(%d, %d)\n", i, ox, oy);
		}
	}

	CGError ce = g->complete_cfg(cfg, 1 /* kCGConfigureForSession */);
	if (ce != 0 && g->cancel_cfg)
		g->cancel_cfg(cfg);
	fprintf(__stderrp, "ydkclip: モニタ構成適用完了 (err=%d)\n", ce);
	if (ce == 0 && g->warp_cursor && chosen_lw[0] > 0 && chosen_lh[0] > 0) {
		YdkCGPoint cp = {(double)(chosen_lw[0] / 2), (double)(chosen_lh[0] / 2)};
		CGError we = g->warp_cursor(cp);
		if (g->assoc_mouse)
			g->assoc_mouse(1);
		fprintf(__stderrp, "ydkclip: 初期カーソルを Display 0 (%d,%d) へ移動 (err=%d)\n",
			chosen_lw[0] / 2, chosen_lh[0] / 2, we);
	}
	fflush(__stderrp);
	if (opts)
		g->release(opts);
}

static void *seamless_thread(void *arg)
{
	(void)arg;
	void *cf = dlopen("/System/Library/Frameworks/CoreFoundation.framework/CoreFoundation", YDK_RTLD_NOW);
	void *cg = dlopen("/System/Library/Frameworks/CoreGraphics.framework/CoreGraphics", YDK_RTLD_NOW);
	if (!cf || !cg) {
		fprintf(__stderrp, "ydkclip: シームレス用 CF/CG を開けない\n");
		fflush(__stderrp);
		return NULL;
	}

	struct cg_api g;
	memset(&g, 0, sizeof g);
	g.arr_cnt = (CFIndex (*)(CFArrayRef))dlsym(cf, "CFArrayGetCount");
	g.arr_get = (const void *(*)(CFArrayRef, CFIndex))dlsym(cf, "CFArrayGetValueAtIndex");
	g.dict_get = (const void *(*)(CFDictionaryRef, const void *))dlsym(cf, "CFDictionaryGetValue");
	g.dict_create = (CFDictionaryRef (*)(const void *, const void **, const void **, CFIndex, const void *, const void *))
		dlsym(cf, "CFDictionaryCreate");
	g.num_get = (unsigned char (*)(CFNumberRef, CFIndex, void *))dlsym(cf, "CFNumberGetValue");
	g.str_get = (unsigned char (*)(CFStringRef, char *, CFIndex, uint32_t))dlsym(cf, "CFStringGetCString");
	g.release = (void (*)(CFTypeRef))dlsym(cf, "CFRelease");
	const void **p_bt = (const void **)dlsym(cf, "kCFBooleanTrue");
	if (p_bt)
		g.k_bool_true = *p_bt;
	g.k_type_dict_key_cb = dlsym(cf, "kCFTypeDictionaryKeyCallBacks");
	g.k_type_dict_val_cb = dlsym(cf, "kCFTypeDictionaryValueCallBacks");

	g.main_disp = (CGDirectDisplayID (*)(void))dlsym(cg, "CGMainDisplayID");
	g.active_list = (CGError (*)(uint32_t, CGDirectDisplayID *, uint32_t *))dlsym(cg, "CGGetActiveDisplayList");
	g.disp_unit = (uint32_t (*)(CGDirectDisplayID))dlsym(cg, "CGDisplayUnitNumber");
	g.disp_serial = (uint32_t (*)(CGDirectDisplayID))dlsym(cg, "CGDisplaySerialNumber");
	g.disp_bounds = (YdkCGRect (*)(CGDirectDisplayID))dlsym(cg, "CGDisplayBounds");
	g.copy_mode = (CGDisplayModeRef (*)(CGDirectDisplayID))dlsym(cg, "CGDisplayCopyDisplayMode");
	g.copy_all_modes = (CFArrayRef (*)(CGDirectDisplayID, CFDictionaryRef))dlsym(cg, "CGDisplayCopyAllDisplayModes");
	g.mode_release = (void (*)(CGDisplayModeRef))dlsym(cg, "CGDisplayModeRelease");
	g.mode_w = (size_t (*)(CGDisplayModeRef))dlsym(cg, "CGDisplayModeGetWidth");
	g.mode_h = (size_t (*)(CGDisplayModeRef))dlsym(cg, "CGDisplayModeGetHeight");
	g.mode_pw = (size_t (*)(CGDisplayModeRef))dlsym(cg, "CGDisplayModeGetPixelWidth");
	g.mode_ph = (size_t (*)(CGDisplayModeRef))dlsym(cg, "CGDisplayModeGetPixelHeight");
	g.mode_usable = (unsigned char (*)(CGDisplayModeRef))dlsym(cg, "CGDisplayModeIsUsableForDesktopGUI");
	g.begin_cfg = (CGError (*)(CGDisplayConfigRef *))dlsym(cg, "CGBeginDisplayConfiguration");
	g.cfg_mode = (CGError (*)(CGDisplayConfigRef, CGDirectDisplayID, CGDisplayModeRef, CFDictionaryRef))
		dlsym(cg, "CGConfigureDisplayWithDisplayMode");
	g.cfg_origin = (CGError (*)(CGDisplayConfigRef, CGDirectDisplayID, int32_t, int32_t))dlsym(cg, "CGConfigureDisplayOrigin");
	g.complete_cfg = (CGError (*)(CGDisplayConfigRef, uint32_t))dlsym(cg, "CGCompleteDisplayConfiguration");
	g.cancel_cfg = (CGError (*)(CGDisplayConfigRef))dlsym(cg, "CGCancelDisplayConfiguration");
	g.warp_cursor = (CGError (*)(YdkCGPoint))dlsym(cg, "CGWarpMouseCursorPosition");
	g.assoc_mouse = (CGError (*)(int))dlsym(cg, "CGAssociateMouseAndMouseCursorPosition");

	g.win_list = (CFArrayRef (*)(uint32_t, uint32_t))dlsym(cg, "CGWindowListCopyWindowInfo");
	g.rect_dict = (unsigned char (*)(CFDictionaryRef, YdkCGRect *))dlsym(cg, "CGRectMakeWithDictionaryRepresentation");

	CFStringRef *p;
	if ((p = (CFStringRef *)dlsym(cg, "kCGWindowNumber"))) g.k_num = *p;
	if ((p = (CFStringRef *)dlsym(cg, "kCGWindowOwnerPID"))) g.k_pid = *p;
	if ((p = (CFStringRef *)dlsym(cg, "kCGWindowLayer"))) g.k_layer = *p;
	if ((p = (CFStringRef *)dlsym(cg, "kCGWindowBounds"))) g.k_bounds = *p;
	if ((p = (CFStringRef *)dlsym(cg, "kCGWindowAlpha"))) g.k_alpha = *p;
	if ((p = (CFStringRef *)dlsym(cg, "kCGWindowOwnerName"))) g.k_owner = *p;
	if ((p = (CFStringRef *)dlsym(cg, "kCGWindowName"))) g.k_name = *p;
	if ((p = (CFStringRef *)dlsym(cg, "kCGDisplayShowDuplicateLowResolutionModes"))) g.k_show_dup = *p;

	if (!g.arr_cnt || !g.arr_get || !g.dict_get || !g.num_get || !g.str_get || !g.release ||
	    !g.main_disp || !g.disp_bounds || !g.win_list || !g.rect_dict ||
	    !g.k_num || !g.k_pid || !g.k_layer || !g.k_bounds || !g.k_alpha || !g.k_owner || !g.k_name) {
		fprintf(__stderrp, "ydkclip: シームレス用シンボルが不足\n");
		fflush(__stderrp);
		return NULL;
	}

	id c_app = g_cls("NSRunningApplication");
	SEL s_app_pid = g_sel("runningApplicationWithProcessIdentifier:");
	SEL s_activate = g_sel("activateWithOptions:");
	SEL s_terminate = g_sel("terminate");

	struct ydk_seamless_snap snap, prev;
	memset(&prev, 0, sizeof prev);
	int active_logged = 0;
	unsigned tick = 0;

	for (;;) {
		char cmd[YDK_SEAMLESS_CMD_MAX + 64];
		size_t cl = sizeof cmd;
		memset(cmd, 0, sizeof cmd);
		if (sysctlbyname("kern.ydk_seamless_cmd", cmd, &cl, NULL, 0) != 0) {
			usleep(1000 * 1000);
			continue;
		}
		if (!active_logged) {
			active_logged = 1;
			fprintf(__stderrp, "ydkclip: シームレスウィンドウ同期を開始 (v%u)\n", YDK_SEAMLESS_VERSION);
			fflush(__stderrp);
		}
		cmd[sizeof cmd - 1] = 0;
		if (cmd[0]) {
			void *pool = g_pool_push();
			if (strncmp(cmd, "MONITORS ", 9) == 0) {
				apply_monitors_cmd(&g, cmd);
			} else if (strncmp(cmd, "WARP ", 5) == 0 && g.warp_cursor) {
				int wx = 0, wy = 0;
				if (sscanf(cmd + 5, "%d %d", &wx, &wy) == 2) {
					YdkCGPoint pt = {(double)wx, (double)wy};
					CGError we = g.warp_cursor(pt);
					if (g.assoc_mouse)
						g.assoc_mouse(1);
					static int warp_logs = 0;
					if (warp_logs++ < 10) {
						fprintf(__stderrp, "ydkclip: WARP (%d,%d) err=%d\n", wx, wy, we);
						fflush(__stderrp);
					}
				}
			} else if (strncmp(cmd, "ACTIVATE ", 9) == 0 && c_app) {
				int pid = atoi(cmd + 9);
				if (pid > 0) {
					id app = M(id, int)(c_app, s_app_pid, pid);
					if (app)
						M(unsigned char, unsigned long)(app, s_activate, 3UL);
				}
			} else if (strncmp(cmd, "CLOSE ", 6) == 0 && c_app) {
				int pid = atoi(cmd + 6);
				if (pid > 0) {
					id app = M(id, int)(c_app, s_app_pid, pid);
					if (app)
						M(unsigned char)(app, s_terminate);
				}
			} else if (strncmp(cmd, "OPEN ", 5) == 0) {
				seamless_open_app(cmd + 5);
			}
			g_pool_pop(pool);
		}
		while (waitpid(-1, NULL, YDK_WNOHANG) > 0) {
		}

		CGDirectDisplayID disps[YDK_SEAMLESS_MAX_DISP];
		uint32_t nd = get_ordered_displays(&g, disps);

		memset(&snap, 0, sizeof snap);
		snap.magic = YDK_SEAMLESS_MAGIC;
		snap.version = YDK_SEAMLESS_VERSION;
		snap.disp_count = nd;
		for (uint32_t i = 0; i < nd; i++) {
			YdkCGRect b = g.disp_bounds(disps[i]);
			snap.disps[i].gx = (int32_t)b.o.x;
			snap.disps[i].gy = (int32_t)b.o.y;
			snap.disps[i].gw = (uint32_t)b.s.w;
			snap.disps[i].gh = (uint32_t)b.s.h;
			snap.disps[i].pw = snap.disps[i].gw;
			snap.disps[i].ph = snap.disps[i].gh;
			if (g.copy_mode) {
				CGDisplayModeRef dm = g.copy_mode(disps[i]);
				if (dm) {
					if (g.mode_pw && g.mode_ph) {
						snap.disps[i].pw = (uint32_t)g.mode_pw(dm);
						snap.disps[i].ph = (uint32_t)g.mode_ph(dm);
					}
					if (g.mode_release)
						g.mode_release(dm);
					else
						g.release(dm);
				}
			}
		}
		snap.disp_w = snap.disps[0].gw;
		snap.disp_h = snap.disps[0].gh;
		if (snap.disp_w < 320 || snap.disp_h < 200) {
			usleep(100 * 1000);
			continue;
		}

		/* kCGWindowListOptionOnScreenOnly (1) | kCGWindowListExcludeDesktopElements (16) */
		CFArrayRef list = g.win_list(1u | 16u, 0);
		if (list) {
			CFIndex n = g.arr_cnt(list);
			for (CFIndex i = 0; i < n && snap.count < YDK_SEAMLESS_MAX_WIN; i++) {
				CFDictionaryRef d = (CFDictionaryRef)g.arr_get(list, i);
				if (!d)
					continue;
				int32_t layer = 0;
				CFNumberRef n_layer = (CFNumberRef)g.dict_get(d, g.k_layer);
				if (n_layer)
					g.num_get(n_layer, 3, &layer);
				if (layer < 0 || layer == 24)
					continue;

				double alpha = 1.0;
				CFNumberRef n_alpha = (CFNumberRef)g.dict_get(d, g.k_alpha);
				if (n_alpha)
					g.num_get(n_alpha, 6, &alpha);
				if (alpha <= 0.01)
					continue;

				YdkCGRect rc;
				memset(&rc, 0, sizeof rc);
				CFDictionaryRef d_b = (CFDictionaryRef)g.dict_get(d, g.k_bounds);
				if (!d_b || !g.rect_dict(d_b, &rc))
					continue;
				int32_t rx = (int32_t)rc.o.x;
				int32_t ry = (int32_t)rc.o.y;
				int32_t rw = (int32_t)rc.s.w;
				int32_t rh = (int32_t)rc.s.h;
				if (rw < 8 || rh < 8)
					continue;

				char owner[48];
				char title[80];
				owner[0] = 0;
				title[0] = 0;
				CFStringRef s_owner = (CFStringRef)g.dict_get(d, g.k_owner);
				if (s_owner)
					g.str_get(s_owner, owner, (CFIndex)sizeof owner, 0x08000100u);
				CFStringRef s_name = (CFStringRef)g.dict_get(d, g.k_name);
				if (s_name)
					g.str_get(s_name, title, (CFIndex)sizeof title, 0x08000100u);

				if (seamless_is_ignored_owner(owner, layer))
					continue;
				if (strcmp(owner, "Dock") == 0 && layer == 20)
					continue;

				/* いずれかのディスプレイのメニューバー本体 (layer 25 の上端帯) / 全画面オーバーレイを除外 */
				int skip_overlay = 0;
				for (uint32_t di = 0; di < nd; di++) {
					int32_t dy0 = snap.disps[di].gy;
					int32_t dw = (int32_t)snap.disps[di].gw;
					int32_t dh = (int32_t)snap.disps[di].gh;
					if (layer == 25 && ry >= dy0 - 2 && ry <= dy0 + 4 && rh <= 40) {
						skip_overlay = 1;
						break;
					}
					if (layer > 0 && rw >= dw - 4 && rh >= dh - 4 && strcmp(owner, "Finder") != 0) {
						skip_overlay = 1;
						break;
					}
				}
				if (skip_overlay)
					continue;

				int32_t wid = 0, pid = 0;
				CFNumberRef n_wid = (CFNumberRef)g.dict_get(d, g.k_num);
				if (n_wid)
					g.num_get(n_wid, 3, &wid);
				CFNumberRef n_pid = (CFNumberRef)g.dict_get(d, g.k_pid);
				if (n_pid)
					g.num_get(n_pid, 3, &pid);
				if (wid == 0)
					continue;

				struct ydk_seamless_win *w = &snap.wins[snap.count++];
				w->wid = (uint32_t)wid;
				w->pid = pid;
				w->layer = layer;
				w->flags = (layer == 0) ? YDK_SWIN_NORMAL : YDK_SWIN_POPUP;
				w->x = rx;
				w->y = ry;
				w->w = rw;
				w->h = rh;
				memcpy(w->owner, owner, sizeof w->owner);
				memcpy(w->title, title, sizeof w->title);
			}
			g.release(list);
		}

		tick++;
		size_t hdr = offsetof(struct ydk_seamless_snap, wins);
		size_t sz = hdr + (size_t)snap.count * sizeof(struct ydk_seamless_win);
		if (snap.count != prev.count || snap.disp_count != prev.disp_count ||
		    memcmp(snap.disps, prev.disps, sizeof snap.disps) != 0 ||
		    memcmp(snap.wins, prev.wins, (size_t)snap.count * sizeof(struct ydk_seamless_win)) != 0 ||
		    (tick % 40) == 1) {
			sysctlbyname("kern.ydk_seamless_wins", NULL, NULL, &snap, sz);
			prev = snap;
		}
		usleep(25 * 1000);
	}
	return NULL;
}

static void *run_thread(void *arg)
{
	(void)arg;
	char b[RUN_MAX + 64];
	for (;;) {
		int r = run_poll(b, sizeof b);
		if (r < 0) {
			fprintf(__stderrp, "ydkclip: 外からの口が閉じた (%s)\n", strerror(*__error()));
			fflush(__stderrp);
			return NULL;
		}
		if (r > 0)
			run_one(b);
		while (waitpid(-1, NULL, YDK_WNOHANG) > 0) {
		}
		usleep(100 * 1000);
	}
}

static int64_t host_seq(void)
{
	int64_t s = -1;
	size_t l = sizeof s;
	if (sysctlbyname("kern.ydk_clip_seq", &s, &l, NULL, 0) != 0)
		return -1;
	return s;
}

static char *host_text(void)
{
	for (int i = 0; i < 3; i++) {
		size_t l = 0;
		if (sysctlbyname("kern.ydk_clip_text", NULL, &l, NULL, 0) != 0)
			return NULL;
		if (l > CLIP_MAX)
			return NULL;
		l += 64;
		char *b = (char *)malloc(l + 1);
		if (!b)
			return NULL;
		size_t got = l;
		if (sysctlbyname("kern.ydk_clip_text", b, &got, NULL, 0) == 0) {
			b[got < l ? got : l] = 0;
			return b;
		}
		int err = *__error();
		free(b);
		if (err != YDK_ENOMEM)
			return NULL;
	}
	return NULL;
}

static void host_set(const char *u)
{
	if (!u)
		return;
	size_t n = strlen(u);
	if (n == 0 || n > CLIP_MAX)
		return;
	if (sysctlbyname("kern.ydk_clip_text", NULL, NULL, (void *)u, n) != 0) {
		fprintf(__stderrp, "ydkclip: ホストに置けない (%s)\n", strerror(*__error()));
		fflush(__stderrp);
	}
}

int main(void)
{
	if (host_seq() < 0) {
		fprintf(__stderrp, "ydkclip: ホストのクリップボードの口 (kern.ydk_clip_seq) が無いので終わる\n");
		fflush(__stderrp);
		return 0;
	}
	void *libobjc = dlopen("/usr/lib/libobjc.A.dylib", YDK_RTLD_NOW | YDK_RTLD_GLOBAL);
	void *appkit = dlopen("/System/Library/Frameworks/AppKit.framework/AppKit", YDK_RTLD_NOW | YDK_RTLD_GLOBAL);
	if (!libobjc || !appkit) {
		fprintf(__stderrp, "ydkclip: AppKit/objc を開けない (%s)\n", dlerror() ? dlerror() : "?");
		fflush(__stderrp);
		return 1;
	}
	g_msg = dlsym(libobjc, "objc_msgSend");
	g_sel = (SEL (*)(const char *))dlsym(libobjc, "sel_registerName");
	g_cls = (id (*)(const char *))dlsym(libobjc, "objc_getClass");
	g_pool_push = (void *(*)(void))dlsym(libobjc, "objc_autoreleasePoolPush");
	g_pool_pop = (void (*)(void *))dlsym(libobjc, "objc_autoreleasePoolPop");
	if (!g_msg || !g_sel || !g_cls || !g_pool_push || !g_pool_pop) {
		fprintf(__stderrp, "ydkclip: objc 関数が見つからない\n");
		fflush(__stderrp);
		return 1;
	}

	void *outer = g_pool_push();
	SEL s_gen_pb = g_sel("generalPasteboard");
	SEL s_cc = g_sel("changeCount");
	SEL s_types = g_sel("types");
	SEL s_contains = g_sel("containsObject:");
	SEL s_clear = g_sel("clearContents");
	SEL s_set_str = g_sel("setString:forType:");
	SEL s_str_for = g_sel("stringForType:");
	SEL s_from_utf8 = g_sel("stringWithUTF8String:");
	SEL s_utf8 = g_sel("UTF8String");
	id c_pb = g_cls("NSPasteboard");
	id c_str = g_cls("NSString");
	id *p_type = (id *)dlsym(appkit, "NSPasteboardTypeString");
	id type_str = (p_type && *p_type) ? *p_type : M(id, const char *)(c_str, s_from_utf8, "public.utf8-plain-text");
	id pb = M(id)(c_pb, s_gen_pb);
	if (!pb || !type_str) {
		fprintf(__stderrp, "ydkclip: NSPasteboard を取れない\n");
		fflush(__stderrp);
		g_pool_pop(outer);
		return 1;
	}

	int64_t seen_seq = host_seq();
	long seen_cc = M(long)(pb, s_cc);
	char *last = NULL;

	id types = M(id)(pb, s_types);
	unsigned char has_str = types ? M(unsigned char, id)(types, s_contains, type_str) : 0;
	if (!has_str) {
		char *t = host_text();
		if (t && t[0]) {
			id nst = M(id, const char *)(c_str, s_from_utf8, t);
			if (nst) {
				M(long)(pb, s_clear);
				M(unsigned char, id, id)(pb, s_set_str, nst, type_str);
				seen_cc = M(long)(pb, s_cc);
				last = t;
				t = NULL;
			}
		}
		free(t);
	}

	fprintf(__stderrp, "ydkclip: 始めた (arm64、ホストの番号 %lld)\n", (long long)seen_seq);
	fflush(__stderrp);

	{
		char b[RUN_MAX + 64];
		int r = run_poll(b, sizeof b);
		if (r >= 0) {
			if (r > 0)
				run_one(b);
			pthread_t t = NULL;
			if (pthread_create(&t, NULL, run_thread, NULL) == 0) {
				pthread_detach(t);
				fprintf(__stderrp, "ydkclip: 外からのコマンドを受ける\n");
				fflush(__stderrp);
			}
		}
	}

	{
		pthread_t st = NULL;
		if (pthread_create(&st, NULL, seamless_thread, NULL) == 0)
			pthread_detach(st);
	}

	for (;;) {
		void *pool = g_pool_push();
		long cc = M(long)(pb, s_cc);
		if (cc != seen_cc) {
			seen_cc = cc;
			id ns = M(id, id)(pb, s_str_for, type_str);
			const char *u = ns ? M(const char *)(ns, s_utf8) : NULL;
			if (u && u[0] && (!last || strcmp(u, last) != 0)) {
				host_set(u);
				free(last);
				last = dup_str(u);
			}
		}
		int64_t hs = host_seq();
		if (hs >= 0 && hs != seen_seq) {
			seen_seq = hs;
			char *t = host_text();
			if (t && (!last || strcmp(t, last) != 0)) {
				id nst = M(id, const char *)(c_str, s_from_utf8, t);
				if (nst) {
					M(long)(pb, s_clear);
					M(unsigned char, id, id)(pb, s_set_str, nst, type_str);
					seen_cc = M(long)(pb, s_cc);
					free(last);
					last = t;
					t = NULL;
				}
			}
			free(t);
		}
		g_pool_pop(pool);
		usleep(300 * 1000);
	}
	g_pool_pop(outer);
	return 0;
}
