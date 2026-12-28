/*
 * SPDX-License-Identifier: MIT
 *
 * ydkmac.exe: yadokari-xnu のランチャー (本家 yadokari の ydk.exe に当たる前面)。ydkd-xnu.exe を直に起こす。
 * - 引数なしで開くと GUI。引数ありはコマンド: --print-args (組み立てた行と環境変数を出すだけ。何も作らない)、start (起こして
 *   ゲストが終わるまで見る)、stop (システム終了を頼む)、status
 * - 起こし方は tools/start-macos.ps1 と build/play-s3/play.ps1 (-InstallStage3 の道) を C に移したもの。boot.efi の役として、
 *   イメージ (APFS) から封印した System、ボリュームグループ、スナップショットを読み (apfs.c。exp/stage3/apfsr.py と同じ値)、
 *   Preboot から root hash と manifest を記録のフォルダの efi に取り出す。正規の AMFI は、GPU を使う時に NVRAM に
 *   AMFITrustedKeys が無ければ代役に落とし、理由を出す。終了コード 12 (macOS の再起動) なら値を読み直して起こし直す
 * - start-macos.ps1 は台本 (guest-cmds、quit-run など) のために残す。2 つの起こし方は、同じ設定の引数を 1 つずつ比べて
 *   ずれを見る (internal/todo/decisions の launcher)。省いたもの: host.tsv (ホストの CPU とメモリの見本)
 * - ydkd-xnu は隠したコンソールで動かし、標準出力を <記録>\console-N.log、標準エラーを <記録>\play-N.log に書かせる
 * - システム終了は <記録>\input.txt に S を足す (ydkd-xnu が読んでゲストに頼む)。強制終了は ydkd-xnu を止める
 * - 設定は download\launcher.ini (UTF-16)。exe は自分の場所から上へたどって tools\start-macos.ps1 のあるリポジトリを探す
 * - -DYDKMAC_CORE で組むと、ダイアログの画面と wWinMain を抜き、新しい画面 (src/launcher/ui、ydkmac2.exe) から呼ぶ口 ydkc_* を足す
 */
#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <commdlg.h>
#include <shellapi.h>
#include <shlobj.h>
#include <tlhelp32.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include "apfs.h"
#include "ydkmac_core.h"

#define CMD_CAP 16384

static struct drive g_drv[MAXDRV];
static int g_ndrv;
#ifdef YDKMAC_CORE
static struct ydkc_target g_targets[MAX_TARGETS];
static int g_ntargets;
#endif

static wchar_t g_root[MAX_PATH], g_play[MAX_PATH], g_arm[MAX_PATH], g_work[MAX_PATH], g_ini[MAX_PATH];
static int g_cli;

/* 今の回 (GUI と start が同じものを使う) */
static struct {
	struct cfg cfg;
	HANDLE proc;
	wchar_t logdir[MAX_PATH];
	int n, quick;
	DWORD t_launch, t_start, shutdown_t0, kill_t0;
	long long last_exit;
	int launched, real_amfi, real_sbx; /* 起こした時の AMFI と Sandbox (ydkmac2.exe の警告に使う) */
	wchar_t note[320]; /* 正規を切った訳など (状態の欄に出す) */
	wchar_t *log;
	size_t loglen, logcap;
	int log_dirty;
} S = {.last_exit = -1};

/* --- 小物 --- */

static int file_exists(const wchar_t *p)
{
	DWORD a = GetFileAttributesW(p);
	return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}

static int dir_exists(const wchar_t *p)
{
	DWORD a = GetFileAttributesW(p);
	return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
}

static HANDLE g_out = INVALID_HANDLE_VALUE;

static void con_puts(const wchar_t *s)
{
	if (g_out == INVALID_HANDLE_VALUE)
		return;
	DWORD w, mode;
	if (GetConsoleMode(g_out, &mode)) {
		WriteConsoleW(g_out, s, (DWORD)wcslen(s), &w, NULL);
		WriteConsoleW(g_out, L"\r\n", 2, &w, NULL);
		return;
	}
	int m = WideCharToMultiByte(CP_UTF8, 0, s, -1, NULL, 0, NULL, NULL);
	char *u = malloc((size_t)m);
	if (!u)
		return;
	WideCharToMultiByte(CP_UTF8, 0, s, -1, u, m, NULL, NULL);
	WriteFile(g_out, u, (DWORD)strlen(u), &w, NULL);
	WriteFile(g_out, "\r\n", 2, &w, NULL);
	free(u);
}

static void file_append_utf8(const wchar_t *path, const wchar_t *s)
{
	HANDLE h = CreateFileW(path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
	if (h == INVALID_HANDLE_VALUE)
		return;
	int m = WideCharToMultiByte(CP_UTF8, 0, s, -1, NULL, 0, NULL, NULL);
	char *u = malloc((size_t)m + 2);
	if (u) {
		WideCharToMultiByte(CP_UTF8, 0, s, -1, u, m, NULL, NULL);
		DWORD w;
		WriteFile(h, u, (DWORD)strlen(u), &w, NULL);
		WriteFile(h, "\r\n", 2, &w, NULL);
		free(u);
	}
	CloseHandle(h);
}

/* ランチャーの記録の 1 行: GUI の欄、<記録>\launcher.txt、コマンドならコンソール */
static void msg(const wchar_t *fmt, ...)
{
	wchar_t line[2048];
	va_list ap;
	va_start(ap, fmt);
	vswprintf(line, sizeof line / sizeof line[0], fmt, ap);
	va_end(ap);
	size_t n = wcslen(line);
	if (S.loglen + n + 3 > S.logcap) {
		size_t cap = (S.logcap ? S.logcap * 2 : 8192) + n + 3;
		wchar_t *p = realloc(S.log, cap * sizeof *p);
		if (!p)
			return;
		S.log = p;
		S.logcap = cap;
	}
	memcpy(S.log + S.loglen, line, n * sizeof *line);
	S.loglen += n;
	S.log[S.loglen++] = L'\r';
	S.log[S.loglen++] = L'\n';
	S.log[S.loglen] = 0;
	S.log_dirty = 1;
	if (S.logdir[0]) {
		wchar_t p[MAX_PATH + 32];
		swprintf(p, sizeof p / sizeof p[0], L"%ls\\launcher.txt", S.logdir);
		file_append_utf8(p, line);
	}
	if (g_cli)
		con_puts(line);
}

/* Windows の決まり (CommandLineToArgvW と同じ) で 1 つの引数を足す */
static void arg_append(wchar_t *buf, size_t cap, const wchar_t *a)
{
	size_t len = wcslen(buf), need = wcslen(a) * 2 + 4;
	if (len + need >= cap)
		return;
	if (len)
		buf[len++] = L' ';
	int quote = *a == 0 || wcspbrk(a, L" \t\"") != NULL;
	if (quote)
		buf[len++] = L'"';
	for (const wchar_t *p = a;; p++) {
		size_t bs = 0;
		while (*p == L'\\') {
			bs++;
			p++;
		}
		if (*p == 0) {
			for (size_t i = 0; i < (quote ? bs * 2 : bs); i++)
				buf[len++] = L'\\';
			break;
		}
		for (size_t i = 0; i < (*p == L'"' ? bs * 2 + 1 : bs); i++)
			buf[len++] = L'\\';
		buf[len++] = *p;
	}
	if (quote)
		buf[len++] = L'"';
	buf[len] = 0;
}

static void argf(wchar_t *buf, size_t cap, const wchar_t *fmt, ...)
{
	/* 起動の引数 (--boot-args=、最大 2048 字) が入る大きさ。前は MAX_PATH * 2 + 64 で、571 字を超えた所が黙って切れていた (12-08) */
	wchar_t a[4096];
	va_list ap;
	va_start(ap, fmt);
	vswprintf(a, sizeof a / sizeof a[0], fmt, ap);
	va_end(ap);
	arg_append(buf, cap, a);
}

/* exe の場所から上へ、tools\start-macos.ps1 のあるフォルダ (リポジトリ) を探す */
static int find_root(void)
{
	wchar_t p[MAX_PATH], t[MAX_PATH + 64];
	DWORD n = GetModuleFileNameW(NULL, p, MAX_PATH);
	if (!n || n >= MAX_PATH)
		return 0;
	for (int up = 0; up < 6; up++) {
		wchar_t *s = wcsrchr(p, L'\\');
		if (!s)
			return 0;
		*s = 0;
		swprintf(t, sizeof t / sizeof t[0], L"%ls\\tools\\start-macos.ps1", p);
		if (file_exists(t)) {
			wcscpy(g_root, p);
			/* 環境変数 YDK_PLAYDIR で x86_64 の一式を替える (試すため。ふだんの一式を置き換える前に、別のフォルダの新しい一式で起こす) */
			const wchar_t *pd = _wgetenv(L"YDK_PLAYDIR");
			if (pd && *pd)
				swprintf(g_play, MAX_PATH, L"%ls", pd);
			else
				swprintf(g_play, MAX_PATH, L"%ls\\build\\play-s3", g_root);
			swprintf(g_arm, MAX_PATH, L"%ls\\build\\play-a64", g_root);
			swprintf(g_work, MAX_PATH, L"%ls\\download\\work", g_root);
			swprintf(g_ini, MAX_PATH, L"%ls\\download\\launcher.ini", g_root);
			return 1;
		}
	}
	return 0;
}

/* ARM 実行バイナリ (play-a64) があるか (IPSW は自分の共有キャッシュを持つため arm64\dyld_shared_cache_arm64e を必須にしない) */
static int arm_bins_ready(void)
{
	static const wchar_t *const need[] = {L"ydkd-xnu.exe", L"ydkproc.exe", L"xnu.dylib", L"xnu.dylib.poison"};
	wchar_t p[MAX_PATH + 64];
	for (size_t i = 0; i < sizeof need / sizeof need[0]; i++) {
		swprintf(p, sizeof p / sizeof p[0], L"%ls\\%ls", g_arm, need[i]);
		if (!file_exists(p))
			return 0;
	}
	return 1;
}

/* アプリを ARM で動かす一式 (g_arm) がそろっているか。作るのは tools/install-arm.ps1 */
static int arm_ready(void)
{
	if (!arm_bins_ready())
		return 0;
	wchar_t p[MAX_PATH + 64];
	swprintf(p, sizeof p / sizeof p[0], L"%ls\\arm64\\dyld_shared_cache_arm64e", g_arm);
	return file_exists(p);
}

#ifdef YDKMAC_CORE
static void host_info(int *cpus, int *ram_gb)
{
	int lc = (int)GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
	if (lc < 1)
		lc = 4;
	MEMORYSTATUSEX ms = {.dwLength = sizeof ms};
	int gb = GlobalMemoryStatusEx(&ms) ? (int)((ms.ullTotalPhys + (512ull << 20)) >> 30) : 16;
	if (cpus)
		*cpus = lc;
	if (ram_gb)
		*ram_gb = gb;
}

static void preset_spec(int preset, int is_arm, int *cpus, int *mem_mb)
{
	int hc = 0, hgb = 0;
	host_info(&hc, &hgb);
	int c = 4, m = 8192;
	if (preset == YDK_PRESET_LIGHT) {
		c = hc / 3;
		if (c < 2)
			c = 2;
		if (c > 4)
			c = 4;
		m = hgb >= 24 ? 8192 : 6144;
	} else if (preset == YDK_PRESET_DEV) {
		c = hc - 4;
		int hi = is_arm ? 8 : 12;
		if (c < 6)
			c = hc >= 6 ? 6 : hc;
		if (c > hi)
			c = hi;
		m = hgb >= 60 ? 24576 : hgb >= 32 ? 16384 : hgb >= 24 ? 12288 : 8192;
	} else { /* YDK_PRESET_STD */
		c = hc - 8;
		if (c < 4)
			c = hc >= 4 ? 4 : hc;
		if (c > 8)
			c = 8;
		m = hgb >= 48 ? 16384 : hgb >= 32 ? 12288 : hgb >= 20 ? 8192 : 6144;
	}
	if (cpus)
		*cpus = c;
	if (mem_mb)
		*mem_mb = m;
}
#endif

/* --- プロセス --- */

static int find_procs(const wchar_t *name, DWORD *pids, int max)
{
	int n = 0;
	HANDLE s = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
	if (s == INVALID_HANDLE_VALUE)
		return 0;
	PROCESSENTRY32W pe = {.dwSize = sizeof pe};
	for (BOOL ok = Process32FirstW(s, &pe); ok; ok = Process32NextW(s, &pe)) {
		if (_wcsicmp(pe.szExeFile, name) == 0) {
			if (pids && n < max)
				pids[n] = pe.th32ProcessID;
			n++;
		}
	}
	CloseHandle(s);
	return n;
}

static int guest_running(void)
{
	return find_procs(L"ydkd-xnu.exe", NULL, 0) > 0;
}

/* path がフォルダ dir の直下のファイルか */
static int directly_in(const wchar_t *path, const wchar_t *dir)
{
	size_t l = wcslen(dir);
	return l && wcslen(path) > l && _wcsnicmp(path, dir, l) == 0 && path[l] == L'\\' && !wcschr(path + l + 1, L'\\');
}

/*
 * 名前の合うプロセスのうち、実行ファイルがこのリポジトリの play-s3 (g_play) か play-a64 (g_arm) にあるものだけを止める。12-08 まで名前だけで止めて
 * いたので、ほかの yadokari (Linux の方。G:\ydk\ydkd.exe などが同じ名前の ydkproc.exe を使う) のプロセスまで止めていた
 */
static void kill_by_name(const wchar_t *name)
{
	DWORD pids[256];
	int n = find_procs(name, pids, 256);
	for (int i = 0; i < n && i < 256; i++) {
		HANDLE h = OpenProcess(PROCESS_TERMINATE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pids[i]);
		if (!h)
			continue;
		wchar_t path[MAX_PATH * 2];
		DWORD len = sizeof path / sizeof path[0];
		if (QueryFullProcessImageNameW(h, 0, path, &len) && (directly_in(path, g_play) || directly_in(path, g_arm)))
			TerminateProcess(h, 1);
		CloseHandle(h);
	}
}

/* --- ドライブ --- */

static void enumerate_drives(void)
{
	g_ndrv = 0;
	DWORD mask = GetLogicalDrives();
	for (int i = 0; i < 26; i++) {
		if (!(mask & (1u << i)))
			continue;
		wchar_t root[4] = {(wchar_t)(L'A' + i), L':', L'\\', 0};
		UINT t = GetDriveTypeW(root);
		if (t != DRIVE_FIXED && t != DRIVE_RAMDISK)
			continue; /* ydkd-xnu の --share-drives も、固定のディスクと RAM ディスクだけを見せる */
		struct drive *d = &g_drv[g_ndrv++];
		memset(d, 0, sizeof *d);
		d->letter = root[0];
		if (!GetVolumeInformationW(root, d->label, 64, NULL, NULL, NULL, d->fs, 16)) {
			d->label[0] = 0;
			d->fs[0] = 0;
		}
		d->ntfs = !_wcsicmp(d->fs, L"NTFS");
		ULARGE_INTEGER total;
		if (GetDiskFreeSpaceExW(root, NULL, &total, NULL))
			d->size = total.QuadPart;
	}
}

/* --- 設定 (download\launcher.ini) --- */

static int ini_has(const wchar_t *key)
{
	wchar_t b[8];
	GetPrivateProfileStringW(L"launcher", key, L"\x01", b, 8, g_ini);
	return b[0] != 1;
}

static void ini_str(const wchar_t *key, wchar_t *out, DWORD cap)
{
	GetPrivateProfileStringW(L"launcher", key, out, out, cap, g_ini);
}

static int ini_int(const wchar_t *key, int def)
{
	return (int)GetPrivateProfileIntW(L"launcher", key, def, g_ini);
}

static void cfg_defaults(struct cfg *c)
{
	memset(c, 0, sizeof *c);
	c->gpu = 1;
	c->clipboard = 1;
	c->audio = 1;
	c->real_amfi = 1;
	c->real_sbx = 1;
	c->preset = YDK_PRESET_STD;
	c->ipsw_auto = 1;
	wcscpy(c->fb, L"1280x800");
	MEMORYSTATUSEX ms = {.dwLength = sizeof ms};
	uint64_t gb = GlobalMemoryStatusEx(&ms) ? ms.ullTotalPhys >> 30 : 0;
	c->mem = gb >= 90 ? 16384 : gb >= 63 ? 12288 : gb >= 31 ? 8192 : 6144;
	wchar_t prof[MAX_PATH];
	if (GetEnvironmentVariableW(L"USERPROFILE", prof, MAX_PATH) && prof[0] && prof[1] == L':') {
		c->drives_hide[0] = (wchar_t)towupper(prof[0]);
		c->drives_hide[1] = 0;
	}
}

static void cfg_load(struct cfg *c)
{
	cfg_defaults(c);
	ini_str(L"image", c->image, MAX_PATH);
	c->gpu = ini_int(L"gpu", c->gpu);
	c->arm = ini_int(L"arm64", c->arm);
	c->preset = ini_int(L"preset", c->preset);
	if (c->preset < 0 || c->preset > YDK_PRESET_CUSTOM)
		c->preset = YDK_PRESET_STD;
	ini_str(L"fb", c->fb, 32);
	if (!c->fb[0])
		wcscpy(c->fb, L"1280x800");
	c->clipboard = ini_int(L"clipboard", c->clipboard);
	c->seamless = ini_int(L"seamless", c->seamless);
	c->audio = ini_int(L"audio", c->audio);
	c->mic = ini_int(L"mic", c->mic);
	c->perf = ini_int(L"perf", c->perf);
	c->no_restart = ini_int(L"no_restart", c->no_restart);
	c->real_amfi = ini_int(L"real_amfi", c->real_amfi);
	c->real_sbx = ini_int(L"real_sandbox", c->real_sbx);
	c->cpus = ini_int(L"cpus", c->cpus);
	c->mem = ini_int(L"mem", c->mem);
	ini_str(L"share", c->share, MAX_PATH);
	ini_str(L"share_name", c->share_name, 64);
	c->share_write = ini_int(L"share_write", c->share_write);
	c->share_on = ini_has(L"share_enabled") ? ini_int(L"share_enabled", 0) : c->share[0] != 0;
	c->drives_on = ini_has(L"drives_enabled") ? ini_int(L"drives_enabled", 0) : ini_int(L"share_drives", 0);
	if (ini_has(L"drives_hide"))
		ini_str(L"drives_hide", c->drives_hide, 32);
	else if (ini_has(L"share_drives_skip"))
		ini_str(L"share_drives_skip", c->drives_hide, 32);
	if (ini_has(L"drives_write"))
		ini_str(L"drives_write", c->drives_write, 32);
	else
		ini_str(L"share_drives_write", c->drives_write, 32);
	c->share_net = ini_int(L"share_network", c->share_net);
}

#ifndef YDKMAC_CLI /* 設定を書くのは GUI だけ */
static void ini_put(const wchar_t *key, const wchar_t *v)
{
	WritePrivateProfileStringW(L"launcher", key, v, g_ini);
}

static void ini_put_int(const wchar_t *key, int v)
{
	wchar_t b[32];
	swprintf(b, 32, L"%d", v);
	ini_put(key, b);
}

static void cfg_save(const struct cfg *c)
{
	if (!file_exists(g_ini)) {
		HANDLE h = CreateFileW(g_ini, GENERIC_WRITE, 0, NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
		if (h != INVALID_HANDLE_VALUE) {
			static const unsigned char bom[2] = {0xff, 0xfe};
			DWORD w;
			WriteFile(h, bom, 2, &w, NULL);
			CloseHandle(h);
		}
	}
	ini_put(L"image", c->image);
	ini_put_int(L"gpu", c->gpu);
	ini_put_int(L"arm64", c->arm);
	ini_put_int(L"preset", c->preset);
	ini_put(L"fb", c->fb[0] ? c->fb : L"1280x800");
	ini_put_int(L"clipboard", c->clipboard);
	ini_put_int(L"seamless", c->seamless);
	ini_put_int(L"audio", c->audio);
	ini_put_int(L"mic", c->mic);
	ini_put_int(L"perf", c->perf);
	ini_put_int(L"no_restart", c->no_restart);
	ini_put_int(L"real_amfi", c->real_amfi);
	ini_put_int(L"real_sandbox", c->real_sbx);
	ini_put_int(L"cpus", c->cpus);
	ini_put_int(L"mem", c->mem);
	ini_put_int(L"share_enabled", c->share_on);
	ini_put(L"share", c->share);
	ini_put(L"share_name", c->share_name);
	ini_put_int(L"share_write", c->share_write);
	ini_put_int(L"drives_enabled", c->drives_on);
	ini_put(L"drives_hide", c->drives_hide);
	ini_put(L"drives_write", c->drives_write);
	ini_put_int(L"share_network", c->share_net);
	ini_put(L"share_drives", NULL);
	ini_put(L"share_drives_skip", NULL);
	ini_put(L"share_drives_write", NULL);
}
#endif

/* char (UTF-8) の文字列をワイド文字に (書式の %hs は mingw の流儀で当てにならないので、変えてから %ls で出す) */
static const wchar_t *W8(const char *s, wchar_t *buf, int cap)
{
	if (!MultiByteToWideChar(CP_UTF8, 0, s, -1, buf, cap))
		buf[0] = 0;
	return buf;
}

/* --- 起こす芯 (start-macos.ps1 と play.ps1 の -InstallStage3 の道) --- */

struct plan {
	wchar_t image[MAX_PATH], nvram[MAX_PATH], gpu_dll[MAX_PATH], exe[MAX_PATH];
	struct apfs_bootinfo bi;
	int real_amfi, real_sbx, gpu, cpus, mem, drives, arm, display_count;
	int ipsw, ipsw_v27, ipsw_has_aot, ipsw_tbfix_ok;
	wchar_t ipsw_a64_dir[MAX_PATH], ipsw_aot_file[MAX_PATH], ipsw_aot_root[MAX_PATH], ipsw_ver[32];
	const wchar_t *play; /* 起こす一式のフォルダ (g_play か g_arm) */
	wchar_t skip[32], write[32];
	wchar_t cmd[CMD_CAP];
};

static void read_image_txt(wchar_t *out)
{
	out[0] = 0;
	wchar_t p[MAX_PATH];
	swprintf(p, MAX_PATH, L"%ls\\download\\macos-image.txt", g_root);
	HANDLE h = CreateFileW(p, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
	if (h == INVALID_HANDLE_VALUE)
		return;
	char b[1024];
	DWORD got = 0;
	ReadFile(h, b, sizeof b - 1, &got, NULL);
	CloseHandle(h);
	b[got] = 0;
	char *s = b;
	if ((unsigned char)s[0] == 0xef && (unsigned char)s[1] == 0xbb && (unsigned char)s[2] == 0xbf)
		s += 3;
	char *e = strpbrk(s, "\r\n");
	if (e)
		*e = 0;
	while (*s == ' ' || *s == '"')
		s++;
	size_t n = strlen(s);
	while (n && (s[n - 1] == ' ' || s[n - 1] == '"'))
		s[--n] = 0;
	MultiByteToWideChar(CP_UTF8, 0, s, -1, out, MAX_PATH);
}

/* meta.json から "key": "value" を読む */
static int read_meta_str(const wchar_t *meta_path, const char *key, wchar_t *out, int cap)
{
	out[0] = 0;
	HANDLE h = CreateFileW(meta_path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
	if (h == INVALID_HANDLE_VALUE)
		return 0;
	char buf[8192];
	DWORD got = 0;
	ReadFile(h, buf, sizeof buf - 1, &got, NULL);
	CloseHandle(h);
	buf[got] = 0;
	char pat[96];
	snprintf(pat, sizeof pat, "\"%s\"", key);
	const char *p = strstr(buf, pat);
	if (!p)
		return 0;
	p += strlen(pat);
	while (*p == ' ' || *p == '\t' || *p == ':')
		p++;
	if (*p != '"')
		return 0;
	p++;
	const char *e = strchr(p, '"');
	if (!e || e == p)
		return 0;
	char val[128];
	size_t len = (size_t)(e - p);
	if (len >= sizeof val)
		len = sizeof val - 1;
	memcpy(val, p, len);
	val[len] = 0;
	W8(val, out, cap);
	return out[0] != 0;
}

/* a64aot.exe --root <root> where を呼んで現在の JIT_ABI フォルダを得る */
static int a64aot_where(const wchar_t *root, wchar_t *out, size_t cap)
{
	out[0] = 0;
	wchar_t tool[MAX_PATH];
	swprintf(tool, MAX_PATH, L"%ls\\a64aot.exe", g_arm);
	if (!file_exists(tool))
		return 0;
	SECURITY_ATTRIBUTES sa = {sizeof sa, NULL, TRUE};
	HANDLE rd = NULL, wr = NULL;
	if (!CreatePipe(&rd, &wr, &sa, 0))
		return 0;
	SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
	wchar_t cmd[MAX_PATH * 2 + 64];
	cmd[0] = 0;
	arg_append(cmd, sizeof cmd / sizeof cmd[0], tool);
	arg_append(cmd, sizeof cmd / sizeof cmd[0], L"--root");
	arg_append(cmd, sizeof cmd / sizeof cmd[0], root);
	arg_append(cmd, sizeof cmd / sizeof cmd[0], L"where");
	STARTUPINFOW si = {.cb = sizeof si, .dwFlags = STARTF_USESTDHANDLES, .hStdOutput = wr, .hStdError = wr};
	PROCESS_INFORMATION pi = {0};
	BOOL ok = CreateProcessW(tool, cmd, NULL, NULL, TRUE, CREATE_NO_WINDOW, NULL, g_arm, &si, &pi);
	CloseHandle(wr);
	char buf[1024];
	DWORD tot = 0, got = 0;
	if (ok) {
		while (tot < sizeof buf - 1 && ReadFile(rd, buf + tot, (DWORD)(sizeof buf - 1 - tot), &got, NULL) && got)
			tot += got;
		WaitForSingleObject(pi.hProcess, 3000);
		CloseHandle(pi.hThread);
		CloseHandle(pi.hProcess);
	}
	CloseHandle(rd);
	if (!ok || !tot)
		return 0;
	buf[tot] = 0;
	char *last = buf;
	for (char *p = buf; *p; p++) {
		if (*p == '\r' || *p == '\n') {
			*p = 0;
			if (p[1] && p[1] != '\r' && p[1] != '\n')
				last = p + 1;
		}
	}
	while (*last == ' ' || *last == '\t')
		last++;
	if (!*last)
		return 0;
	W8(last, out, (int)cap);
	return out[0] != 0;
}

/* IPSW フォルダに対応する .dmaot ルートを探す (<dir>\aot → <dir>\aot-<ver> → 親\aot-<ver> → repo\build\aot\ipsw-<ver>) */
static int find_ipsw_aot(const wchar_t *ipsw_dir, const wchar_t *ver, wchar_t *root_out)
{
	root_out[0] = 0;
	wchar_t dsc[MAX_PATH + 64];
	swprintf(dsc, sizeof dsc / sizeof dsc[0], L"%ls\\arm64\\dyld_shared_cache_arm64e", ipsw_dir);
	HANDLE h = CreateFileW(dsc, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
	if (h == INVALID_HANDLE_VALUE)
		return 0;
	unsigned char hd[0x68];
	DWORD got = 0;
	BOOL ok = ReadFile(h, hd, sizeof hd, &got, NULL);
	CloseHandle(h);
	if (!ok || got < 0x68)
		return 0;
	wchar_t uuid[40];
	for (int i = 0; i < 16; i++)
		swprintf(uuid + i * 2, 4, L"%02x", hd[0x58 + i]);
	uuid[32] = 0;

	wchar_t parent[MAX_PATH];
	wcsncpy(parent, ipsw_dir, MAX_PATH - 1);
	parent[MAX_PATH - 1] = 0;
	wchar_t *sl = wcsrchr(parent, L'\\');
	if (sl)
		*sl = 0;
	wchar_t cands[4][MAX_PATH];
	swprintf(cands[0], MAX_PATH, L"%ls\\aot", ipsw_dir);
	swprintf(cands[1], MAX_PATH, L"%ls\\aot-%ls", ipsw_dir, ver);
	swprintf(cands[2], MAX_PATH, L"%ls\\aot-%ls", parent, ver);
	swprintf(cands[3], MAX_PATH, L"%ls\\build\\aot\\ipsw-%ls", g_root, ver);
	for (int i = 0; i < 4; i++) {
		if (!dir_exists(cands[i]))
			continue;
		wchar_t vdir[MAX_PATH], dm[MAX_PATH + 64];
		if (!a64aot_where(cands[i], vdir, MAX_PATH))
			continue;
		swprintf(dm, sizeof dm / sizeof dm[0], L"%ls\\%ls.dmaot", vdir, uuid);
		if (file_exists(dm)) {
			wcsncpy(root_out, cands[i], MAX_PATH - 1);
			root_out[MAX_PATH - 1] = 0;
			return 1;
		}
	}
	return 0;
}

static int nvram_has_amfi_keys(const wchar_t *path);

static void fill_target_stats(struct ydkc_target *t)
{
	t->disk_logical = 0;
	t->disk_actual = 0;
	t->has_nvram_amfi = 0;
	if (!t->image[0])
		return;
	WIN32_FILE_ATTRIBUTE_DATA fad;
	if (GetFileAttributesExW(t->image, GetFileExInfoStandard, &fad)) {
		ULARGE_INTEGER u = {.LowPart = fad.nFileSizeLow, .HighPart = fad.nFileSizeHigh};
		t->disk_logical = u.QuadPart;
	}
	DWORD hi = 0;
	DWORD lo = GetCompressedFileSizeW(t->image, &hi);
	if (lo != INVALID_FILE_SIZE || GetLastError() == NO_ERROR) {
		ULARGE_INTEGER u = {.LowPart = lo, .HighPart = hi};
		t->disk_actual = u.QuadPart;
	} else {
		t->disk_actual = t->disk_logical;
	}
	wchar_t nv[MAX_PATH + 16];
	swprintf(nv, sizeof nv / sizeof nv[0], L"%ls.nvram", t->image);
	t->has_nvram_amfi = nvram_has_amfi_keys(nv);
}

static int probe_ipsw(const wchar_t *img_or_dir, struct ydkc_target *out)
{
	memset(out, 0, sizeof *out);
	if (!img_or_dir || !img_or_dir[0])
		return 0;
	wchar_t dir[MAX_PATH];
	wcsncpy(dir, img_or_dir, MAX_PATH - 1);
	dir[MAX_PATH - 1] = 0;
	if (!dir_exists(dir)) {
		wchar_t *sl = wcsrchr(dir, L'\\');
		if (!sl)
			return 0;
		*sl = 0;
	}
	wchar_t meta[MAX_PATH + 32], img[MAX_PATH + 32], dsc[MAX_PATH + 64];
	swprintf(meta, sizeof meta / sizeof meta[0], L"%ls\\meta.json", dir);
	swprintf(img, sizeof img / sizeof img[0], L"%ls\\target.img", dir);
	swprintf(dsc, sizeof dsc / sizeof dsc[0], L"%ls\\arm64\\dyld_shared_cache_arm64e", dir);
	if (!file_exists(meta) || !file_exists(img) || !file_exists(dsc))
		return 0;
	out->is_ipsw = 1;
	wcsncpy(out->ipsw_dir, dir, MAX_PATH - 1);
	wcsncpy(out->image, dir_exists(img_or_dir) ? img : img_or_dir, MAX_PATH - 1);
	if (!read_meta_str(meta, "version", out->version, 32))
		wcscpy(out->version, L"27.0");
	wchar_t bld[32] = L"";
	read_meta_str(meta, "build", bld, 32);
	out->tbfix_ok = (!wcscmp(bld, L"26C62") || !wcscmp(bld, L"26C91") || !wcscmp(bld, L"25G342"));
	out->major_ver = _wtoi(out->version);
	if (out->major_ver >= 27)
		out->has_aot = find_ipsw_aot(dir, out->version, out->aot_root);
	const wchar_t *base = wcsrchr(dir, L'\\');
	base = base ? base + 1 : dir;
	int is_xc = wcsstr(base, L"xcode") != NULL || wcsstr(base, L"Xcode") != NULL;
	swprintf(out->short_name, 96, L"macOS %ls%ls", out->version, is_xc ? L" (Xcode)" : L"");
	swprintf(out->badge, 64, L"ARM64e%ls", out->has_aot ? L"・高速AOT" : L"");
	swprintf(out->label, 160, L"%ls  [%ls]", out->short_name, out->badge);
	fill_target_stats(out);
	return 1;
}

#ifdef YDKMAC_CORE
static void add_target_if_new(const struct ydkc_target *t)
{
	if (g_ntargets >= MAX_TARGETS)
		return;
	for (int i = 0; i < g_ntargets; i++)
		if (!_wcsicmp(g_targets[i].image, t->image))
			return;
	g_targets[g_ntargets++] = *t;
}

static void scan_ipsw_parent(const wchar_t *parent)
{
	if (!parent || !parent[0] || !dir_exists(parent))
		return;
	wchar_t pat[MAX_PATH + 16];
	swprintf(pat, sizeof pat / sizeof pat[0], L"%ls\\ipsw-*", parent);
	WIN32_FIND_DATAW fd;
	HANDLE h = FindFirstFileW(pat, &fd);
	if (h == INVALID_HANDLE_VALUE)
		return;
	do {
		if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY))
			continue;
		wchar_t d[MAX_PATH];
		swprintf(d, MAX_PATH, L"%ls\\%ls", parent, fd.cFileName);
		struct ydkc_target t;
		if (probe_ipsw(d, &t))
			add_target_if_new(&t);
	} while (FindNextFileW(h, &fd));
	FindClose(h);
}

static int target_cmp(const void *a, const void *b)
{
	const struct ydkc_target *x = a, *y = b;
	if (x->is_ipsw != y->is_ipsw)
		return y->is_ipsw - x->is_ipsw;
	if (x->major_ver != y->major_ver)
		return y->major_ver - x->major_ver;
	return _wcsicmp(y->label, x->label);
}

static void rescan_targets(void)
{
	g_ntargets = 0;
	wchar_t def_img[MAX_PATH] = L"";
	read_image_txt(def_img);
	if (def_img[0]) {
		wchar_t parent[MAX_PATH];
		wcsncpy(parent, def_img, MAX_PATH - 1);
		parent[MAX_PATH - 1] = 0;
		wchar_t *sl = wcsrchr(parent, L'\\');
		if (sl) {
			*sl = 0;
			scan_ipsw_parent(parent);
		}
	}
	wchar_t dl[MAX_PATH];
	swprintf(dl, MAX_PATH, L"%ls\\download", g_root);
	scan_ipsw_parent(dl);
	scan_ipsw_parent(g_work);
	if (g_ntargets > 1)
		qsort(g_targets, (size_t)g_ntargets, sizeof g_targets[0], target_cmp);
	if (!def_img[0]) {
		wchar_t wimg[MAX_PATH];
		swprintf(wimg, MAX_PATH, L"%ls\\target.img", g_work);
		if (file_exists(wimg))
			wcscpy(def_img, wimg);
	}
	if (def_img[0] && file_exists(def_img)) {
		struct ydkc_target t = {0};
		if (!probe_ipsw(def_img, &t)) {
			wcsncpy(t.image, def_img, MAX_PATH - 1);
			wcscpy(t.short_name, L"macOS 26 (既定ディスク)");
			wcscpy(t.badge, arm_ready() ? L"x86_64 / ARM64" : L"x86_64");
			swprintf(t.label, 160, L"%ls  [%ls]", t.short_name, t.badge);
			fill_target_stats(&t);
		}
		add_target_if_new(&t);
	}
}
#endif

/* download\reims の下で一番新しい reims_vgpu_c.dll (start-macos.ps1 と同じ) */
static void find_newest(const wchar_t *dir, const wchar_t *name, wchar_t *best, FILETIME *bt, int depth)
{
	if (depth > 4)
		return;
	wchar_t pat[MAX_PATH];
	swprintf(pat, MAX_PATH, L"%ls\\*", dir);
	WIN32_FIND_DATAW fd;
	HANDLE h = FindFirstFileW(pat, &fd);
	if (h == INVALID_HANDLE_VALUE)
		return;
	do {
		if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L".."))
			continue;
		wchar_t p[MAX_PATH];
		swprintf(p, MAX_PATH, L"%ls\\%ls", dir, fd.cFileName);
		if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
			if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT))
				find_newest(p, name, best, bt, depth + 1);
		} else if (!_wcsicmp(fd.cFileName, name) && (!best[0] || CompareFileTime(&fd.ftLastWriteTime, bt) > 0)) {
			wcscpy(best, p);
			*bt = fd.ftLastWriteTime;
		}
	} while (FindNextFileW(h, &fd));
	FindClose(h);
}

static int nvram_has_amfi_keys(const wchar_t *path)
{
	HANDLE h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
	if (h == INVALID_HANDLE_VALUE)
		return 0;
	DWORD size = GetFileSize(h, NULL), got = 0;
	int found = 0;
	if (size != INVALID_FILE_SIZE && size < (16u << 20)) {
		char *b = malloc(size + 1);
		if (b && ReadFile(h, b, size, &got, NULL)) {
			static const char key[] = "AMFITrustedKeys=";
			for (DWORD i = 0; i + sizeof key - 1 <= got && !found; i++)
				found = !memcmp(b + i, key, sizeof key - 1);
		}
		free(b);
	}
	CloseHandle(h);
	return found;
}

/* フォルダを下まで消す (つなぎの点はたどらず、点そのものだけ外す) */
static void remove_tree(const wchar_t *dir)
{
	DWORD a = GetFileAttributesW(dir);
	if (a == INVALID_FILE_ATTRIBUTES)
		return;
	if (a & FILE_ATTRIBUTE_REPARSE_POINT) {
		RemoveDirectoryW(dir);
		return;
	}
	wchar_t pat[MAX_PATH];
	swprintf(pat, MAX_PATH, L"%ls\\*", dir);
	WIN32_FIND_DATAW fd;
	HANDLE h = FindFirstFileW(pat, &fd);
	if (h != INVALID_HANDLE_VALUE) {
		do {
			if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L".."))
				continue;
			wchar_t p[MAX_PATH];
			swprintf(p, MAX_PATH, L"%ls\\%ls", dir, fd.cFileName);
			if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
				remove_tree(p);
			else {
				SetFileAttributesW(p, FILE_ATTRIBUTE_NORMAL);
				DeleteFileW(p);
			}
		} while (FindNextFileW(h, &fd));
		FindClose(h);
	}
	RemoveDirectoryW(dir);
}

static int copy_tree(const wchar_t *src, const wchar_t *dst)
{
	if (!CreateDirectoryW(dst, NULL) && GetLastError() != ERROR_ALREADY_EXISTS)
		return -1;
	wchar_t pat[MAX_PATH];
	swprintf(pat, MAX_PATH, L"%ls\\*", src);
	WIN32_FIND_DATAW fd;
	HANDLE h = FindFirstFileW(pat, &fd);
	if (h == INVALID_HANDLE_VALUE)
		return -1;
	int r = 0;
	do {
		if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L".."))
			continue;
		wchar_t s[MAX_PATH], d[MAX_PATH];
		swprintf(s, MAX_PATH, L"%ls\\%ls", src, fd.cFileName);
		swprintf(d, MAX_PATH, L"%ls\\%ls", dst, fd.cFileName);
		if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
			r |= copy_tree(s, d);
		else if (!CopyFileW(s, d, FALSE))
			r = -1;
	} while (FindNextFileW(h, &fd));
	FindClose(h);
	return r;
}

/* 書ける欄と見せない欄を、今あるドライブで組み立てる (無くなったドライブの文字は捨てる) */
static void drive_lists(const struct cfg *c, wchar_t *skip, wchar_t *write, int *any)
{
	size_t ns = 0, nw = 0;
	*any = 0;
	for (int i = 0; i < g_ndrv; i++) {
		wchar_t L = g_drv[i].letter;
		int shown = g_drv[i].ntfs && !wcschr(c->drives_hide, L) && !wcschr(c->drives_hide, (wchar_t)towlower(L));
		if (!shown) {
			if (ns < 30)
				skip[ns++] = L;
			continue;
		}
		*any = 1;
		if ((wcschr(c->drives_write, L) || wcschr(c->drives_write, (wchar_t)towlower(L))) && nw < 30)
			write[nw++] = L;
	}
	skip[ns] = 0;
	write[nw] = 0;
}

/*
 * ba から、extra の項目と名前 (= の前まで。= が無ければ全体) が同じ項目を抜く (12-12)。XNU の PE_parse_boot_argn は先に出た方を
 * 使うので、--boot-args を後ろに足すだけでは前にある同じ名前の値を上書きできない
 */
static void ba_drop_same(wchar_t *ba, const wchar_t *extra)
{
	for (const wchar_t *e = extra; *e;) {
		while (*e == L' ')
			e++;
		if (!*e)
			break;
		const wchar_t *t = e;
		while (*e && *e != L' ')
			e++;
		size_t tl = (size_t)(e - t), nl = 0;
		while (nl < tl && t[nl] != L'=')
			nl++;
		for (wchar_t *q = ba; *q;) {
			while (*q == L' ')
				q++;
			if (!*q)
				break;
			wchar_t *s = q;
			while (*q && *q != L' ')
				q++;
			size_t sl = (size_t)(q - s), sn = 0;
			while (sn < sl && s[sn] != L'=')
				sn++;
			if (sn == nl && wcsncmp(s, t, nl) == 0) {
				wchar_t *r = *q == L' ' ? q + 1 : q;
				memmove(s, r, (wcslen(r) + 1) * sizeof(wchar_t));
				q = s;
			}
		}
	}
}

struct mon_scan {
	int count;
	int max_w, max_h;
};

static BOOL CALLBACK seamless_mon_cb(HMONITOR hm, HDC hdc, LPRECT r, LPARAM data)
{
	(void)hm;
	(void)hdc;
	struct mon_scan *ms = (struct mon_scan *)data;
	int w = r->right - r->left;
	int h = r->bottom - r->top;
	if (w >= 640 && h >= 480) {
		ms->count++;
		if (w > ms->max_w)
			ms->max_w = w;
		if (h > ms->max_h)
			ms->max_h = h;
	}
	return TRUE;
}

static void probe_seamless_monitors(int *out_cnt, int *out_w, int *out_h)
{
	/* Per-Monitor DPI v2 コンテキストで一時的に物理解像度とモニタ数を取得 */
	HMODULE u32 = GetModuleHandleW(L"user32.dll");
	typedef void *(WINAPI *pfn_dpi)(void *);
	pfn_dpi set_dpi = u32 ? (pfn_dpi)(void *)GetProcAddress(u32, "SetThreadDpiAwarenessContext") : NULL;
	void *prev = set_dpi ? set_dpi((void *)(intptr_t)-4) : NULL;
	struct mon_scan ms = {0};
	EnumDisplayMonitors(NULL, NULL, seamless_mon_cb, (LPARAM)&ms);
	if (set_dpi && prev)
		set_dpi(prev);
	int cnt = ms.count > 0 ? ms.count : 1;
	if (cnt > 4)
		cnt = 4;
	int w = ms.max_w >= 1280 ? ms.max_w : 1920;
	int h = ms.max_h >= 720 ? ms.max_h : 1080;
	if (w > 3840)
		w = 3840;
	if (h > 2160)
		h = 2160;
	w &= ~15;
	h &= ~1;
	*out_cnt = cnt;
	*out_w = w;
	*out_h = h;
}

/*
 * 起こす行を組み立てる (並びは play.ps1 と同じ)。dry なら何も作らず書かない (--print-args)。誤りなら -1 と err
 */
static int make_plan(const struct cfg *c, const wchar_t *logdir, int dry, struct plan *p, wchar_t *err, size_t errcap)
{
	memset(p, 0, sizeof *p);
	if (c->image[0])
		wcscpy(p->image, c->image);
	else
		read_image_txt(p->image);
	if (!p->image[0] || !file_exists(p->image)) {
		swprintf(err, errcap, L"イメージが無い: %ls", p->image[0] ? p->image : L"(download\\macos-image.txt が無いか空)");
		return -1;
	}
	struct ydkc_target ti = {0};
	if (c->ipsw_auto && probe_ipsw(p->image, &ti) && ti.is_ipsw) {
		p->ipsw = 1;
		p->ipsw_v27 = ti.major_ver >= 27;
		p->ipsw_has_aot = ti.has_aot;
		p->ipsw_tbfix_ok = ti.tbfix_ok;
		wcscpy(p->ipsw_ver, ti.version);
		swprintf(p->ipsw_a64_dir, MAX_PATH, L"%ls\\arm64", ti.ipsw_dir);
		swprintf(p->ipsw_aot_file, MAX_PATH, L"%ls\\jit.aot", ti.ipsw_dir);
		wcscpy(p->ipsw_aot_root, ti.aot_root);
	}
	if (p->ipsw) {
		if (!arm_bins_ready()) {
			swprintf(err, errcap, L"%ls に ARM64 用の実行ファイルがそろっていない", g_arm);
			return -1;
		}
		p->arm = 2;
	} else {
		p->arm = (c->arm && arm_ready()) ? c->arm : 0;
	}
	const wchar_t *play = p->play = p->arm ? g_arm : g_play;
	swprintf(p->exe, MAX_PATH, L"%ls\\ydkd-xnu.exe", play);
	wchar_t dylib[MAX_PATH];
	swprintf(dylib, MAX_PATH, L"%ls\\xnu.dylib", play);
	if (p->ipsw_v27) {
		wchar_t bk[MAX_PATH], bp[MAX_PATH + 16];
		swprintf(bk, MAX_PATH, L"%ls\\build\\xnu.dylib", g_root);
		swprintf(bp, sizeof bp / sizeof bp[0], L"%ls.poison", bk);
		if (file_exists(bk) && file_exists(bp))
			wcscpy(dylib, bk);
	}
	if (!file_exists(p->exe) || !file_exists(dylib)) {
		swprintf(err, errcap, L"%ls に ydkd-xnu.exe か xnu.dylib が無い", play);
		return -1;
	}
	if (c->nvram[0])
		wcscpy(p->nvram, c->nvram);
	else
		swprintf(p->nvram, MAX_PATH, L"%ls.nvram", p->image);
	/* boot.efi の役: System、グループ、スナップショット。Preboot の root hash と manifest を記録の efi に */
	struct apfs a;
	if (apfs_open(&a, p->image) < 0 || apfs_bootinfo(&a, &p->bi) < 0) {
		wchar_t we[512];
		swprintf(err, errcap, L"イメージから起動の値を読めない: %ls", W8(a.err, we, 512));
		apfs_close(&a);
		return -1;
	}
	if (!dry) {
		wchar_t efi[MAX_PATH], out[MAX_PATH + 32];
		swprintf(efi, MAX_PATH, L"%ls\\efi", logdir);
		CreateDirectoryW(efi, NULL);
		static const char *src[2] = {"OS.dmg.root_hash", "OS.dmg.root_hash.x86legacyap.im4m"};
		static const wchar_t *dst[2] = {L"root_hash", L"manifest"};
		for (int i = 0; i < 2; i++) {
			char path[512];
			snprintf(path, sizeof path, "/%s/usr/standalone/%s", p->bi.group, src[i]);
			swprintf(out, sizeof out / sizeof out[0], L"%ls\\%ls", efi, dst[i]);
			if (apfs_get(&a, p->bi.preboot, path, out) < 0) {
				/* Apple Silicon IPSW から作ったディスクには x86legacyap.im4m が無い。ydk_unauth_root=1 では manifest なしでも起動できる */
				if (i == 1)
					continue;
				wchar_t wp[512], we[512];
				swprintf(err, errcap, L"Preboot の %ls を取り出せない: %ls", W8(path, wp, 512), W8(a.err, we, 512));
				apfs_close(&a);
				return -1;
			}
		}
	}
	apfs_close(&a);
	/* GPU: 一番新しい reims_vgpu_c.dll と、ゲストの kext の置き場 (フル ARM64 は arm64 向け kexts-gpu-arm を優先) */
	wchar_t reims[MAX_PATH], gpukx[MAX_PATH];
	swprintf(reims, MAX_PATH, L"%ls\\download\\reims", g_root);
	swprintf(gpukx, MAX_PATH, L"%ls\\kexts-gpu", reims);
	if (p->arm == 2) {
		wchar_t ag1[MAX_PATH], ag2[MAX_PATH];
		swprintf(ag1, MAX_PATH, L"%ls\\kexts-gpu-arm", g_arm);
		swprintf(ag2, MAX_PATH, L"%ls\\build\\a64\\kexts-gpu-arm", g_root);
		if (dir_exists(ag1))
			swprintf(gpukx, MAX_PATH, L"%ls", ag1);
		else if (dir_exists(ag2))
			swprintf(gpukx, MAX_PATH, L"%ls", ag2);
	}
	if (c->gpu) {
		FILETIME bt = {0};
		find_newest(reims, L"reims_vgpu_c.dll", p->gpu_dll, &bt, 0);
		if (!p->gpu_dll[0]) {
			wchar_t alt[MAX_PATH];
			swprintf(alt, MAX_PATH, L"%ls\\reims_vgpu_c.dll", g_arm);
			if (file_exists(alt))
				wcscpy(p->gpu_dll, alt);
		}
		if (!dir_exists(gpukx)) {
			wchar_t altkx[MAX_PATH];
			swprintf(altkx, MAX_PATH, L"%ls\\kexts-gpu-arm", g_arm);
			if (p->arm == 2 && dir_exists(altkx))
				wcscpy(gpukx, altkx);
		}
		p->gpu = p->gpu_dll[0] && dir_exists(gpukx);
	}
	/* 正規の AMFI: 正規の kext が要り、GPU を使う時は NVRAM の AMFITrustedKeys が要る (こちらの GPU の bundle を通すため) */
	wchar_t amfi[MAX_PATH], sbx[MAX_PATH], qtn[MAX_PATH], t[MAX_PATH + 64];
	swprintf(amfi, MAX_PATH, L"%ls\\kdk26-amfi", g_work);
	swprintf(sbx, MAX_PATH, L"%ls\\kdk26-sbx", g_work);
	swprintf(qtn, MAX_PATH, L"%ls\\kdk26-qtn", g_work);
	p->real_amfi = c->real_amfi;
	S.note[0] = 0;
	swprintf(t, sizeof t / sizeof t[0], L"%ls\\AppleMobileFileIntegrity.kext", amfi);
	if (p->real_amfi && !dir_exists(t)) {
		p->real_amfi = 0;
		swprintf(S.note, 320, L"正規の AMFI の kext をロードできない (%ls に無い。tools/mkseckexts.sh で作る)。署名を確かめない形で起こす", amfi);
	} else if (p->real_amfi && p->gpu && !nvram_has_amfi_keys(p->nvram)) {
		p->real_amfi = 0;
		swprintf(S.note, 320, L"正規の AMFI の kext をロードしない (NVRAM に AMFITrustedKeys が無く、GPU の bundle を正規の AMFI が通せない。署名を確かめない形で起こす。"
				      L"tools/install-gpu-bundle.ps1 -NvramInPlace で入れる)");
	}
	if (c->arm && !p->arm && !S.note[0])
		swprintf(S.note, 320, L"ARM の一式が %ls にそろっていない (tools/install-arm.ps1 で作る)。アプリは今までどおり x86 で動く", g_arm);
	p->real_sbx = p->real_amfi && c->real_sbx;
	wchar_t t2[MAX_PATH + 64];
	swprintf(t, sizeof t / sizeof t[0], L"%ls\\Sandbox.kext", sbx);
	swprintf(t2, sizeof t2 / sizeof t2[0], L"%ls\\Quarantine.kext", qtn);
	if (p->real_sbx && (!dir_exists(t) || !dir_exists(t2))) {
		p->real_sbx = 0;
		if (!S.note[0])
			swprintf(S.note, 320, L"正規の Sandbox と Quarantine の kext をロードできない (%ls か %ls に無い)。Sandbox と隔離の確かめをしない形で起こす", sbx, qtn);
	}
	/* CPU: 指定が無ければ、IPSW 27+ は 6〜8、それ以外は 4〜12 (start-macos.ps1 と同じ) */
	p->cpus = c->cpus;
	if (p->cpus <= 0) {
		int lc = (int)GetActiveProcessorCount(ALL_PROCESSOR_GROUPS) - 8;
		if (p->ipsw_v27)
			p->cpus = lc < 6 ? 6 : lc > 8 ? 8 : lc;
		else
			p->cpus = lc < 4 ? 4 : lc > 12 ? 12 : lc;
	}
	p->mem = c->mem > 0 ? c->mem : 6144;
	if (c->drives_on)
		drive_lists(c, p->skip, p->write, &p->drives);
	/* 本物の AMFI のモードの AppleUSBTDM の代わりだけの置き場 (play.ps1 と同じく毎回作り直す) */
	wchar_t aks[MAX_PATH], aksr[MAX_PATH];
	swprintf(aks, MAX_PATH, L"%ls\\aks-kexts", play);
	swprintf(aksr, MAX_PATH, L"%ls\\aks-kexts-realamfi", play);
	swprintf(t, sizeof t / sizeof t[0], L"%ls\\YdkUSBTDM.kext", aks);
	int use_aksr = p->real_amfi && dir_exists(t);
	if (use_aksr && !dry) {
		remove_tree(aksr);
		wchar_t d[MAX_PATH + 32];
		CreateDirectoryW(aksr, NULL);
		swprintf(d, sizeof d / sizeof d[0], L"%ls\\YdkUSBTDM.kext", aksr);
		if (copy_tree(t, d) < 0) {
			swprintf(err, errcap, L"%ls を作れない", aksr);
			return -1;
		}
	}

	/* シームレスモード: 接続モニタ数と最大物理解像度を先に取得して boot-args (ydk_displays) と --fb の両方に使う */
	p->display_count = 1;
	int sm_mw = 1920, sm_mh = 1080;
	if (c->seamless)
		probe_seamless_monitors(&p->display_count, &sm_mw, &sm_mh);

	/* 起動の引数 (play.ps1 の段 3 の形に、start-macos.ps1 の足すもの、正規の AMFI と Sandbox) */
	wchar_t ba[2048];
	wchar_t wsnap[256], wgrp[40], wsys[40];
	swprintf(ba, 2048, L"ydk_unauth_root=1 ydk_rootsnap=%ls ydk_bootuuid=%ls -no_panic_dialog ydk_rootuuid=%ls%ls%ls%ls",
		 W8(p->bi.snap, wsnap, 256), W8(p->bi.group, wgrp, 40), W8(p->bi.system, wsys, 40), p->gpu ? L" ydk_gpu=1" : L"",
		 p->real_amfi ? L" ydk_realamfi=1" : L"", p->real_sbx ? L" ydk_realsbx=1" : L"");
	/* 速さの記録: 全部のプロセスの名前ごとにフォルトの種類 (共有キャッシュ / ファイル / 無名) も数える (replay_ydk.c の ydk_pfkind=*) */
	if (c->perf && wcslen(ba) + 16 < 2048)
		wcscat(ba, L" ydk_pfkind=*");
	/*
	 * ARM で動かす範囲:
	 * - arm == 1 (--arm64): 利用者の開くアプリだけ (@apps,-Music,-TV)。共有キャッシュは /Volumes/.ydk-arm64
	 * - arm == 2 (--arm64-full): launchd / WindowServer / デーモン / アプリのフル ARM64。共有キャッシュは
	 *   起動直前に付く /System/Volumes/FieldServiceDiagnostic
	 */
	if (p->arm == 2)
		wcscat(ba, p->ipsw_v27
				   ? (p->ipsw_tbfix_ok
					      ? L" ydk_a64=1 ydk_a64_ok=* ydk_a64_dsc=/System/Volumes/FieldServiceDiagnostic ydk_a64_shadow=1 ydk_a64_tbfix_k=1 ydk_a64_fast=1"
					      : L" ydk_a64=1 ydk_a64_ok=* ydk_a64_dsc=/System/Volumes/FieldServiceDiagnostic ydk_a64_shadow=1 ydk_a64_fast=1")
				   : L" ydk_a64=1 ydk_a64_ok=@apps,-Music,-TV,@agents,@daemons,launchd ydk_a64_dsc=/System/Volumes/FieldServiceDiagnostic ydk_a64_shadow=1 ydk_a64_tbfix_k=1 ydk_a64_fast=1");
	else if (p->arm)
		wcscat(ba, L" ydk_a64=1 ydk_a64_ok=@apps,-Music,-TV ydk_a64_dsc=/Volumes/.ydk-arm64 ydk_a64_shadow=1 ydk_a64_tbfix_k=1 ydk_a64_fast=1");
	if (p->arm == 2 && p->display_count >= 2 && wcslen(ba) + 20 < 2048) {
		wchar_t dbuf[24];
		swprintf(dbuf, 24, L" ydk_displays=%d", p->display_count);
		wcscat(ba, dbuf);
	}
	if (c->extra_ba[0] && wcslen(ba) + wcslen(c->extra_ba) + 2 < 2048) {
		ba_drop_same(ba, c->extra_ba);
		wcscat(ba, L" ");
		wcscat(ba, c->extra_ba);
	}
	wchar_t *cmd = p->cmd;
	size_t cap = CMD_CAP;
	cmd[0] = 0;
	arg_append(cmd, cap, p->exe);
	arg_append(cmd, cap, L"--boot");
	arg_append(cmd, cap, L"--watchdog=0");
	argf(cmd, cap, L"--mem=%d", p->mem);
	argf(cmd, cap, L"--cpus=%d", p->cpus);
	argf(cmd, cap, L"--boot-args=%ls", ba);
	/* --with-basesystem: Recovery の BaseSystem を 1 つ目のディスクに読むだけで付ける (firmware.ps1 のインストールの段。play.ps1 と同じ並び) */
	if (c->with_bs) {
		wchar_t bs[MAX_PATH], bsp[MAX_PATH];
		swprintf(bs, MAX_PATH, L"%ls\\basesystem26.img", g_work);
		swprintf(bsp, MAX_PATH, L"%ls\\bs26", g_work);
		if (!file_exists(bs) || !dir_exists(bsp)) {
			swprintf(err, errcap, L"Recovery のイメージが無い: %ls と %ls (tools/mkrecovery.sh で作る)", bs, bsp);
			return -1;
		}
		argf(cmd, cap, L"--disk=%ls:ro", bs);
		argf(cmd, cap, L"--patchdir=%ls", bsp);
	}
	argf(cmd, cap, L"--rtpatch=%ls\\rtpatch", g_work);
	argf(cmd, cap, L"--nvram=%ls", p->nvram);
	if (!c->with_bs) {
		/* 環境変数 YDK_SHADOWDIR で影の置き場を替える (試すため。12-11 のメモリの影の測りで、今の影を触らずに空から始める) */
		const wchar_t *sdo = _wgetenv(L"YDK_SHADOWDIR");
		if (sdo && *sdo)
			argf(cmd, cap, L"--shadowdir=%ls", sdo);
		else
			argf(cmd, cap, L"--shadowdir=%ls\\shadow", g_work);
	}
	argf(cmd, cap, L"--disk=%ls%ls", p->image, c->disk_ro ? L":ro" : L"");
	/* 27.3 IPSW + 本物の Sandbox 時は EndpointSecurity.kext / FairPlayIOKit.kext / kext27 / build\xnu-kexts を自動選択 */
	wchar_t sb27[MAX_PATH], fp27[MAX_PATH], es27[MAX_PATH], bxk[MAX_PATH];
	swprintf(sb27, MAX_PATH, L"%ls\\build\\a64\\kext27", g_root);
	swprintf(fp27, MAX_PATH, L"%ls\\build\\a64\\kext27fp", g_root);
	swprintf(es27, MAX_PATH, L"%ls\\kdk27-es\\System\\Library\\Extensions", g_work);
	swprintf(bxk, MAX_PATH, L"%ls\\build\\xnu-kexts", g_root);
	int use_sb27 = 0, use_fp27 = 0, use_es27 = 0;
	if (p->ipsw_v27 && p->real_sbx) {
		wchar_t ck[MAX_PATH + 48];
		swprintf(ck, sizeof ck / sizeof ck[0], L"%ls\\Sandbox.kext", sb27);
		if (dir_exists(ck)) {
			use_sb27 = 1;
			swprintf(ck, sizeof ck / sizeof ck[0], L"%ls\\FairPlayIOKit.kext", fp27);
			if (dir_exists(ck))
				use_fp27 = 1;
			swprintf(ck, sizeof ck / sizeof ck[0], L"%ls\\EndpointSecurity.kext", es27);
			if (dir_exists(ck) && dir_exists(bxk))
				use_es27 = 1;
		}
	}
	static const wchar_t *kx1[] = {L"P\\xnu-kexts", L"P\\gfx-kexts", L"P\\hid-kexts", L"W\\hid26", L"W\\kdk26-kc", L"W\\kdk26-apfs",
				       L"W\\kdk26-di", L"W\\kdk26-fsc"};
	for (size_t i = 0; i < sizeof kx1 / sizeof kx1[0]; i++) {
		wchar_t d[MAX_PATH];
		if (i == 0 && use_es27)
			wcscpy(d, bxk);
		else
			swprintf(d, MAX_PATH, L"%ls\\%ls", kx1[i][0] == L'P' ? play : g_work, kx1[i] + 2);
		if (dir_exists(d))
			argf(cmd, cap, L"--kextdir=%ls", d);
	}
	if (p->gpu) {
		argf(cmd, cap, L"--kextdir=%ls", gpukx);
		argf(cmd, cap, L"--gpu=%ls", p->gpu_dll);
	}
	{
		wchar_t d[MAX_PATH];
		const wchar_t *ak = use_aksr ? aksr : aks;
		if (dir_exists(ak))
			argf(cmd, cap, L"--kextdir=%ls", ak);
		swprintf(d, MAX_PATH, L"%ls\\kdk26-aks", g_work);
		if (dir_exists(d))
			argf(cmd, cap, L"--kextdir=%ls", d);
	}
	if (p->real_amfi)
		argf(cmd, cap, L"--kextdir=%ls", amfi);
	if (p->arm) {
		const wchar_t *a64o = _wgetenv(L"YDK_A64_DIR");
		if (p->ipsw && p->ipsw_a64_dir[0])
			argf(cmd, cap, L"--a64=%ls", p->ipsw_a64_dir);
		else if (a64o && *a64o)
			argf(cmd, cap, L"--a64=%ls", a64o);
		else
			argf(cmd, cap, L"--a64=%ls\\arm64", g_arm);
	}
	int share = c->share_on && c->share[0];
	if (share) {
		argf(cmd, cap, L"--share=%ls", c->share);
		if (c->share_name[0])
			argf(cmd, cap, L"--share-name=%ls", c->share_name);
		if (c->share_write)
			arg_append(cmd, cap, L"--share-write");
	}
	if (p->drives) {
		arg_append(cmd, cap, L"--share-drives");
		if (p->skip[0])
			argf(cmd, cap, L"--share-drives-skip=%ls", p->skip);
		if (p->write[0])
			argf(cmd, cap, L"--share-drives-write=%ls", p->write);
	}
	if ((share || p->drives) && !c->share_net)
		arg_append(cmd, cap, L"--share-local");
	if (c->clipboard || c->seamless)
		arg_append(cmd, cap, L"--clipboard");
	if (p->real_sbx) {
		argf(cmd, cap, L"--kextdir=%ls", use_sb27 ? sb27 : sbx);
		argf(cmd, cap, L"--kextdir=%ls", qtn);
	}
	swprintf(t, sizeof t / sizeof t[0], L"%ls\\download\\smc-keys.txt", g_root);
	if (file_exists(t)) {
		argf(cmd, cap, L"--smc-keys=%ls", t);
		argf(cmd, cap, L"--kextdir=%ls\\smc-kexts", play);
		argf(cmd, cap, L"--kextdir=%ls\\kdk26-smc", g_work);
	}
	argf(cmd, cap, L"--hostdir=/.ydk-efi=%ls\\efi", logdir);
	swprintf(t, sizeof t / sizeof t[0], L"%ls\\download\\smbios.txt", g_root);
	if (file_exists(t)) {
		wchar_t d[MAX_PATH];
		argf(cmd, cap, L"--smbios=%ls", t);
		swprintf(d, MAX_PATH, L"%ls\\kdk26-smbios", g_work);
		if (dir_exists(d))
			argf(cmd, cap, L"--kextdir=%ls", d);
	}
	{
		wchar_t slirp[MAX_PATH], nk[MAX_PATH], kn[MAX_PATH];
		swprintf(slirp, MAX_PATH, L"%ls\\libslirp-0.dll", play);
		swprintf(nk, MAX_PATH, L"%ls\\net-kexts", play);
		swprintf(kn, MAX_PATH, L"%ls\\kdk26-net", g_work);
		if (file_exists(slirp) && dir_exists(nk) && dir_exists(kn)) {
			arg_append(cmd, cap, L"--net");
			argf(cmd, cap, L"--kextdir=%ls", nk);
			argf(cmd, cap, L"--kextdir=%ls", kn);
		}
	}
	if (c->audio || c->mic) {
		wchar_t ak[MAX_PATH], ka[MAX_PATH];
		swprintf(ak, MAX_PATH, L"%ls\\audio-kexts", play);
		swprintf(ka, MAX_PATH, L"%ls\\kdk26-audio", g_work);
		if (dir_exists(ak) && dir_exists(ka)) {
			if (c->audio)
				arg_append(cmd, cap, L"--audio");
			if (c->mic)
				arg_append(cmd, cap, L"--audio-in");
			argf(cmd, cap, L"--kextdir=%ls", ak);
			argf(cmd, cap, L"--kextdir=%ls", ka);
		}
	}
	if (p->ipsw_v27) {
		wchar_t ts[MAX_PATH], tsk[MAX_PATH + 48];
		swprintf(ts, MAX_PATH, L"%ls\\kdk26-ts", g_work);
		swprintf(tsk, sizeof tsk / sizeof tsk[0], L"%ls\\IOTimeSyncFamily.kext", ts);
		if (dir_exists(tsk))
			argf(cmd, cap, L"--kextdir=%ls", ts);
		if (use_fp27)
			argf(cmd, cap, L"--kextdir=%ls", fp27);
		if (use_es27)
			argf(cmd, cap, L"--kextdir=%ls", es27);
	}
	wchar_t fb_val[32];
	if (c->seamless && !c->fb_explicit)
		swprintf(fb_val, 32, L"%dx%d", sm_mw, sm_mh);
	else
		swprintf(fb_val, 32, L"%ls", c->fb[0] ? c->fb : L"1280x800");
	argf(cmd, cap, L"--fb=%ls", fb_val);
	arg_append(cmd, cap, dylib);
	return 0;
}

/* 子の環境変数: 今の環境に、常に置くもの (入力のファイル、YDK_TRAP など) を足す。速さの値は ydkd-xnu が自分で決める (defaults.c)。
 * 並びは名前の順 (CreateProcess の決まり) */
static int env_name_cmp(const void *a, const void *b)
{
	const wchar_t *x = *(const wchar_t *const *)a, *y = *(const wchar_t *const *)b;
	/* 名前 (= の前) で、大文字小文字を区別せずに比べる。= で始まるもの (ドライブごとの今のフォルダ) は先に */
	const wchar_t *ex = wcschr(x + 1, L'='), *ey = wcschr(y + 1, L'=');
	size_t lx = ex ? (size_t)(ex - x) : wcslen(x), ly = ey ? (size_t)(ey - y) : wcslen(y);
	int r = CompareStringOrdinal(x, (int)lx, y, (int)ly, TRUE);
	return r - 2;
}

/* 足すものを出す (print なら 1 行ずつ msg に)。block が NULL でなければ環境のかたまりを作って返す */
static wchar_t *build_env(const struct cfg *c, const struct plan *p, const wchar_t *logdir, int print)
{
	wchar_t input[MAX_PATH + 32];
	swprintf(input, sizeof input / sizeof input[0], L"%ls\\input.txt", logdir);
	const wchar_t *always[][2] = {{L"YDK_INPUT_FILE", input}, {L"YDK_DSCVIEW_DC", L"1"}, {L"YDK_TRAP", L"debug"}};
	wchar_t *base = GetEnvironmentStringsW();
	size_t nbase = 0;
	for (wchar_t *e = base; *e; e += wcslen(e) + 1)
		nbase++;
	size_t cap = nbase + 64 + (size_t)c->nenv, n = 0;
	wchar_t **v = calloc(cap, sizeof *v);
	for (wchar_t *e = base; *e && v; e += wcslen(e) + 1)
		v[n++] = _wcsdup(e);
	FreeEnvironmentStringsW(base);
	if (!v)
		return NULL;
	/* name=value を置く。if_unset なら、もうあれば置かない */
#define SETVAR(nm, val, if_unset)                                                                                              \
	do {                                                                                                                   \
		size_t ln = wcslen(nm), k;                                                                                     \
		for (k = 0; k < n; k++)                                                                                        \
			if (!_wcsnicmp(v[k], nm, ln) && v[k][ln] == L'=')                                                      \
				break;                                                                                         \
		if (k < n && (if_unset))                                                                                       \
			break;                                                                                                 \
		wchar_t *s = malloc((ln + wcslen(val) + 2) * sizeof *s);                                                       \
		swprintf(s, ln + wcslen(val) + 2, L"%ls=%ls", nm, val);                                                        \
		if (print)                                                                                                     \
			msg(L"  %ls", s);                                                                                      \
		if (k < n) {                                                                                                   \
			free(v[k]);                                                                                            \
			v[k] = s;                                                                                              \
		} else if (n < cap) {                                                                                          \
			v[n++] = s;                                                                                            \
		}                                                                                                              \
	} while (0)
	for (size_t i = 0; i < sizeof always / sizeof always[0]; i++)
		SETVAR(always[i][0], always[i][1], 0);
	if (c->perf)
		SETVAR(L"YDK_PERF", L"1", 0);
	if (c->seamless) {
		SETVAR(L"YDK_SEAMLESS", L"1", 0);
		SETVAR(L"YDK_GPU_WINDOW", L"0", 0);
		if (p && p->display_count > 1) {
			wchar_t dc[16];
			swprintf(dc, 16, L"%d", p->display_count);
			SETVAR(L"YDK_DISPLAY_COUNT", dc, 1);
		}
	}
	if (p && p->arm == 2)
		SETVAR(L"YDK_GPU_GUEST_ARCH", L"arm64", 1);
	if (p && p->ipsw) {
		SETVAR(L"YDK_A64_DIR", p->ipsw_a64_dir, 0);
		SETVAR(L"YDK_A64_AOT", p->ipsw_aot_file, 0);
		if (p->ipsw_v27) {
			SETVAR(L"YDK_A64_TBFIX", p->ipsw_tbfix_ok ? L"1" : L"0", 0);
			if (p->ipsw_has_aot && p->ipsw_aot_root[0])
				SETVAR(L"YDK_A64_AOTROOT", p->ipsw_aot_root, 0);
			else
				SETVAR(L"YDK_A64_DSC", L"0", 0);
		} else {
			SETVAR(L"YDK_A64_TBFIX", p->ipsw_tbfix_ok ? L"1" : L"0", 0);
		}
	}
	if (c->trap[0])
		SETVAR(L"YDK_TRAP", c->trap, 0);
	/* --env 名前=値 (スクリプトが足すもの。値が空なら消す) */
	for (int i = 0; i < c->nenv; i++) {
		const wchar_t *eq = wcschr(c->env[i], L'=');
		if (!eq || eq == c->env[i] || eq - c->env[i] >= 255)
			continue;
		wchar_t name[256];
		size_t nl = (size_t)(eq - c->env[i]);
		wmemcpy(name, c->env[i], nl);
		name[nl] = 0;
		if (eq[1]) {
			SETVAR(name, eq + 1, 0);
			continue;
		}
		for (size_t k = 0; k < n; k++) {
			if (!_wcsnicmp(v[k], name, nl) && v[k][nl] == L'=') {
				if (print)
					msg(L"  %ls (消す)", name);
				free(v[k]);
				v[k] = v[--n];
				break;
			}
		}
	}
#undef SETVAR
	qsort(v, n, sizeof *v, env_name_cmp);
	size_t total = 1;
	for (size_t k = 0; k < n; k++)
		total += wcslen(v[k]) + 1;
	wchar_t *blk = malloc(total * sizeof *blk), *q = blk;
	for (size_t k = 0; k < n; k++) {
		if (blk) {
			size_t l = wcslen(v[k]) + 1;
			memcpy(q, v[k], l * sizeof *q);
			q += l;
		}
		free(v[k]);
	}
	free(v);
	if (blk)
		*q = 0;
	return blk;
}

static const wchar_t *exit_meaning(long long c)
{
	switch (c) {
	case 0:
		return L"終わった";
	case 11:
		return L"ふつうの電源断";
	case 12:
		return L"macOS の再起動";
	case 6:
		return L"XNU の panic";
	case 4:
		return L"XNU の中で例外";
	case 3:
		return L"arch 層に無い記号に触れた";
	case 8:
		return L"見張りの時間切れ";
	case 9:
		return L"出力が止まった";
	case 10:
		return L"ydkproc が勝手に終わった";
	case 1:
		return L"強制終了か、起こせなかった";
	default:
		return L"そのほか";
	}
}

/* 1 回起こす (終了コード 12 の起こし直しも、値を読み直してここを通る) */
static int session_launch(void)
{
	S.n++;
	struct plan *p = calloc(1, sizeof *p);
	wchar_t err[1024];
	if (!p)
		return -1;
	if (make_plan(&S.cfg, S.logdir, 0, p, err, 1024) < 0) {
		msg(L"起こせない: %ls", err);
		free(p);
		return -1;
	}
	wchar_t wn[260], wsy[40], wg[40], ws[256];
	msg(L"イメージ: %ls (System「%ls」%ls、グループ %ls)", p->image, W8(p->bi.name, wn, 260), W8(p->bi.system, wsy, 40), W8(p->bi.group, wg, 40));
	msg(L"スナップショット: %ls%ls", W8(p->bi.snap, ws, 256), p->bi.nsnap > 1 ? L" (2 つ以上あるので新しい方)" : L"");
	msg(L"NVRAM: %ls%ls", p->nvram, file_exists(p->nvram) ? L"" : L" (まだ無い。空の NVRAM で起こす)");
	msg(L"AMFI: %ls、Sandbox と Quarantine: %ls", p->real_amfi ? L"正規の kext" : L"ロードしない (署名を確かめない)",
	    p->real_sbx ? L"正規の kext" : L"ロードしない (Sandbox と隔離の確かめをしない)");
	if (p->arm == 2)
		msg(L"ユーザーランド: フル ARM64 で動かす (%ls の版。launchd / WindowServer / デーモン / アプリ)", p->play);
	else if (p->arm)
		msg(L"アプリ: ARM で動かす (%ls の版。ARM 版の無いものと macOS 本体は x86)", p->play);
	S.launched = 1;
	S.real_amfi = p->real_amfi;
	S.real_sbx = p->real_sbx;
	if (S.note[0])
		msg(L"注意: %ls", S.note);
	if (S.cfg.gpu && !p->gpu)
		msg(L"注意: GPU のライブラリか kext が無いので、GPU なしで起こす");
	if (S.cfg.share_on && S.cfg.share[0])
		msg(L"共有: %ls (/Volumes/%ls、%ls)", S.cfg.share, S.cfg.share_name[0] ? S.cfg.share_name : L"既定の名前",
		    S.cfg.share_write ? L"読み書き" : L"読むだけ");
	if (p->drives)
		msg(L"ドライブ: 見せない %ls、書ける %ls", p->skip[0] ? p->skip : L"なし", p->write[0] ? p->write : L"なし");
	wchar_t *env = build_env(&S.cfg, p, S.logdir, 0);
	wchar_t con[MAX_PATH + 32], ply[MAX_PATH + 32];
	swprintf(con, sizeof con / sizeof con[0], L"%ls\\console-%d.log", S.logdir, S.n);
	swprintf(ply, sizeof ply / sizeof ply[0], L"%ls\\play-%d.log", S.logdir, S.n);
	SECURITY_ATTRIBUTES sa = {sizeof sa, NULL, TRUE};
	HANDLE out = CreateFileW(con, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
	HANDLE er = CreateFileW(ply, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
	HANDLE in = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, NULL);
	STARTUPINFOW si = {.cb = sizeof si, .dwFlags = STARTF_USESTDHANDLES, .hStdInput = in, .hStdOutput = out, .hStdError = er};
	PROCESS_INFORMATION pi;
	BOOL ok = out != INVALID_HANDLE_VALUE && er != INVALID_HANDLE_VALUE && env &&
		  CreateProcessW(p->exe, p->cmd, NULL, NULL, TRUE, CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT, env, p->play, &si, &pi);
	DWORD e = GetLastError();
	if (out != INVALID_HANDLE_VALUE)
		CloseHandle(out);
	if (er != INVALID_HANDLE_VALUE)
		CloseHandle(er);
	if (in != INVALID_HANDLE_VALUE)
		CloseHandle(in);
	free(env);
	if (!ok) {
		msg(L"ydkd-xnu を起こせない (%lu)", e);
		free(p);
		return -1;
	}
	CloseHandle(pi.hThread);
	S.proc = pi.hProcess;
	S.t_launch = GetTickCount();
	msg(L"macOS を起こした (%d 回目、CPU %d 個、メモリ %d MB%ls)。記録: %ls", S.n, p->cpus, p->mem, p->gpu ? L"、GPU あり" : L"",
	    S.logdir);
	free(p);
	return 0;
}

static int session_start(const struct cfg *c, wchar_t *err, size_t errcap)
{
	if (!c->allow_parallel && guest_running()) {
		swprintf(err, errcap, L"ゲスト (ydkd-xnu) がもう動いている");
		return -1;
	}
	/* WSL2 と並べる時は、コミットの残りで見る (start-macos.ps1 と同じ。24 GB 未満なら起こさない) */
	if (find_procs(L"vmmemWSL", NULL, 0) || find_procs(L"vmmemWSL.exe", NULL, 0)) {
		MEMORYSTATUSEX ms = {.dwLength = sizeof ms};
		if (GlobalMemoryStatusEx(&ms) && ms.ullAvailPageFile < (24ull << 30)) {
			swprintf(err, errcap, L"WSL2 が動いていて、コミットの残りが %llu GB しかない。wsl --shutdown してから起こす",
				 ms.ullAvailPageFile >> 30);
			return -1;
		}
	}
	S.cfg = *c;
	S.n = 0;
	S.quick = 0;
	S.last_exit = -1;
	S.shutdown_t0 = S.kill_t0 = 0;
	S.launched = 0;
	S.loglen = 0;
	if (S.log)
		S.log[0] = 0;
	S.log_dirty = 1;
	S.note[0] = 0;
	/* 記録のフォルダ build\logs\daily\<時刻> */
	wchar_t daily[MAX_PATH];
	swprintf(daily, MAX_PATH, L"%ls\\build\\logs", g_root);
	CreateDirectoryW(daily, NULL);
	swprintf(daily, MAX_PATH, L"%ls\\build\\logs\\daily", g_root);
	CreateDirectoryW(daily, NULL);
	if (c->logdir[0]) {
		/* --logdir: 呼び手 (start-macos.ps1 やスクリプト) が決めたフォルダ。無ければ作る */
		wcscpy(S.logdir, c->logdir);
		if (!CreateDirectoryW(S.logdir, NULL) && GetLastError() != ERROR_ALREADY_EXISTS) {
			swprintf(err, errcap, L"記録のフォルダを作れない: %ls (%lu)", S.logdir, GetLastError());
			S.logdir[0] = 0;
			return -1;
		}
	} else {
		for (int tries = 0; tries < 5; tries++) {
			SYSTEMTIME st;
			GetLocalTime(&st);
			swprintf(S.logdir, MAX_PATH, L"%ls\\%04u%02u%02u-%02u%02u%02u", daily, st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute,
				 st.wSecond);
			if (CreateDirectoryW(S.logdir, NULL))
				break;
			Sleep(1100);
		}
	}
	wchar_t in[MAX_PATH + 32];
	swprintf(in, sizeof in / sizeof in[0], L"%ls\\input.txt", S.logdir);
	HANDLE h = CreateFileW(in, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
	if (h != INVALID_HANDLE_VALUE)
		CloseHandle(h);
	S.t_start = GetTickCount();
	if (session_launch() < 0) {
		swprintf(err, errcap, L"起こせない (下の出力を見る)");
		S.logdir[0] = S.logdir[0]; /* 記録は残す */
		return -1;
	}
	return 0;
}

/* 子の終わりを見る。動いているか起こし直したら 1、終わったら 0 */
static int session_poll(DWORD wait_ms)
{
	if (!S.proc)
		return 0;
	if (WaitForSingleObject(S.proc, wait_ms) != WAIT_OBJECT_0)
		return 1;
	DWORD code = 0;
	GetExitCodeProcess(S.proc, &code);
	CloseHandle(S.proc);
	S.proc = NULL;
	S.shutdown_t0 = S.kill_t0 = 0;
	msg(L"ydkd-xnu が終わった: 終了コード %lu (%ls)", code, exit_meaning(code));
	/* 前の回の作り置きの ydkproc が残っていれば止める */
	Sleep(300);
	if (!guest_running())
		kill_by_name(L"ydkproc.exe");
	if (code == 12 && !S.cfg.no_restart) {
		DWORD dur = GetTickCount() - S.t_launch;
		S.quick = dur < 30000 ? S.quick + 1 : 0;
		if (S.quick >= 3 || S.n >= 10) {
			msg(L"再起動がすぐ終わるのが続くので止める (%d 回)", S.n);
			S.last_exit = code;
			return 0;
		}
		msg(L"macOS が再起動した。起こし直す");
		if (session_launch() < 0) {
			S.last_exit = code;
			return 0;
		}
		return 1;
	}
	S.last_exit = code;
	return 0;
}

/* 一番新しい記録のフォルダ (ほかから起こしたゲストを止める時) */
static int newest_logdir(wchar_t *out)
{
	wchar_t pat[MAX_PATH], best[64] = L"";
	swprintf(pat, MAX_PATH, L"%ls\\build\\logs\\daily\\*", g_root);
	WIN32_FIND_DATAW fd;
	HANDLE h = FindFirstFileW(pat, &fd);
	if (h == INVALID_HANDLE_VALUE)
		return 0;
	do {
		if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && wcslen(fd.cFileName) == 15 && fd.cFileName[8] == L'-' &&
		    wcscmp(fd.cFileName, best) > 0)
			wcscpy(best, fd.cFileName);
	} while (FindNextFileW(h, &fd));
	FindClose(h);
	if (!best[0])
		return 0;
	swprintf(out, MAX_PATH, L"%ls\\build\\logs\\daily\\%ls", g_root, best);
	return 1;
}

static int request_shutdown(void)
{
	wchar_t dir[MAX_PATH], p[MAX_PATH + 32];
	if (S.proc && S.logdir[0])
		wcscpy(dir, S.logdir);
	else if (!newest_logdir(dir))
		return 0;
	swprintf(p, sizeof p / sizeof p[0], L"%ls\\input.txt", dir);
	HANDLE h = CreateFileW(p, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING,
			       FILE_ATTRIBUTE_NORMAL, NULL);
	if (h == INVALID_HANDLE_VALUE)
		return 0;
	DWORD w;
	WriteFile(h, "S\r\n", 3, &w, NULL);
	CloseHandle(h);
	S.shutdown_t0 = GetTickCount();
	msg(L"システム終了を頼んだ (%ls)", p);
	return 1;
}

static void force_stop(void)
{
	msg(L"強制終了する");
	if (S.proc)
		TerminateProcess(S.proc, 1);
	kill_by_name(L"ydkd-xnu.exe");
	S.kill_t0 = GetTickCount();
}

#ifndef YDKMAC_CLI
static void open_logs(void)
{
	wchar_t p[MAX_PATH];
	if (S.logdir[0])
		wcscpy(p, S.logdir);
	else if (!newest_logdir(p))
		swprintf(p, MAX_PATH, L"%ls\\build\\logs\\daily", g_root);
	ShellExecuteW(NULL, L"open", p, NULL, NULL, SW_SHOWNORMAL);
}
#endif

#if !defined(YDKMAC_CLI) && !defined(YDKMAC_CORE)
#error "Build ydkmac.c with -DYDKMAC_CLI (CLI) or -DYDKMAC_CORE (linked with ydkmac_gui.c)"
#endif

/* --- コマンド (引数あり。ydkmac-cli.exe はこちらだけ) --- */

static void con_open(void)
{
	HANDLE h = GetStdHandle(STD_OUTPUT_HANDLE);
	if (h && h != INVALID_HANDLE_VALUE && GetFileType(h) != FILE_TYPE_UNKNOWN) {
		g_out = h;
		return;
	}
	if (AttachConsole(ATTACH_PARENT_PROCESS))
		g_out = CreateFileW(L"CONOUT$", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
}

static void wcopy(wchar_t *dst, size_t cap, const wchar_t *src)
{
	wcsncpy(dst, src, cap - 1);
	dst[cap - 1] = 0;
}

/* ini (か既定) の上に、引数を重ねる。誤りは -1 と err */
static int parse_opts(int argc, wchar_t **argv, int i, struct cfg *c, wchar_t *err, size_t errcap)
{
	for (; i < argc; i++) {
		const wchar_t *a = argv[i];
		const wchar_t *v = i + 1 < argc ? argv[i + 1] : NULL;
#define TAKE()                                                                                                                 \
	do {                                                                                                                   \
		if (!v) {                                                                                                      \
			swprintf(err, errcap, L"%ls の後に値が要る", a);                                                        \
			return -1;                                                                                             \
		}                                                                                                              \
		i++;                                                                                                           \
	} while (0)
		if (!wcscmp(a, L"--defaults"))
			continue; /* 先に見た (ini を読まない) */
		else if (!wcscmp(a, L"--image")) {
			TAKE();
			wcopy(c->image, MAX_PATH, v);
		} else if (!wcscmp(a, L"--nvram")) {
			TAKE();
			wcopy(c->nvram, MAX_PATH, v);
		} else if (!wcscmp(a, L"--cpus")) {
			TAKE();
			c->cpus = _wtoi(v);
		} else if (!wcscmp(a, L"--mem")) {
			TAKE();
			c->mem = _wtoi(v);
		} else if (!wcscmp(a, L"--fb")) {
			TAKE();
			wcopy(c->fb, 32, v);
			c->fb_explicit = 1;
		} else if (!wcscmp(a, L"--seamless")) {
			c->seamless = 1;
			c->clipboard = 1;
		} else if (!wcscmp(a, L"--no-seamless")) {
			c->seamless = 0;
		} else if (!wcscmp(a, L"--gpu"))
			c->gpu = 1;
		else if (!wcscmp(a, L"--no-gpu"))
			c->gpu = 0;
		else if (!wcscmp(a, L"--arm64-full"))
			c->arm = 2;
		else if (!wcscmp(a, L"--arm64"))
			c->arm = 1;
		else if (!wcscmp(a, L"--no-arm64"))
			c->arm = 0;
		else if (!wcscmp(a, L"--clipboard"))
			c->clipboard = 1;
		else if (!wcscmp(a, L"--no-clipboard"))
			c->clipboard = 0;
		else if (!wcscmp(a, L"--audio"))
			c->audio = 1;
		else if (!wcscmp(a, L"--no-audio"))
			c->audio = 0;
		else if (!wcscmp(a, L"--mic"))
			c->mic = 1;
		else if (!wcscmp(a, L"--no-mic"))
			c->mic = 0;
		else if (!wcscmp(a, L"--real-amfi"))
			c->real_amfi = 1;
		else if (!wcscmp(a, L"--no-real-amfi"))
			c->real_amfi = 0;
		else if (!wcscmp(a, L"--real-sandbox"))
			c->real_sbx = 1;
		else if (!wcscmp(a, L"--no-real-sandbox"))
			c->real_sbx = 0;
		else if (!wcscmp(a, L"--no-restart"))
			c->no_restart = 1;
		else if (!wcscmp(a, L"--restart"))
			c->no_restart = 0;
		else if (!wcscmp(a, L"--share")) {
			TAKE();
			wcopy(c->share, MAX_PATH, v);
			c->share_on = 1;
		} else if (!wcscmp(a, L"--share-name")) {
			TAKE();
			wcopy(c->share_name, 64, v);
		} else if (!wcscmp(a, L"--share-write"))
			c->share_write = 1;
		else if (!wcscmp(a, L"--no-share"))
			c->share_on = 0;
		else if (!wcscmp(a, L"--drives"))
			c->drives_on = 1;
		else if (!wcscmp(a, L"--no-drives"))
			c->drives_on = 0;
		else if (!wcscmp(a, L"--drives-hide")) {
			TAKE();
			wcopy(c->drives_hide, 32, v);
		} else if (!wcscmp(a, L"--drives-write")) {
			TAKE();
			wcopy(c->drives_write, 32, v);
		} else if (!wcscmp(a, L"--share-network"))
			c->share_net = 1;
		else if (!wcscmp(a, L"--boot-args")) {
			TAKE();
			if (wcslen(c->extra_ba) + wcslen(v) + 2 < 1024) {
				if (c->extra_ba[0])
					wcscat(c->extra_ba, L" ");
				wcscat(c->extra_ba, v);
			}
		} else if (!wcscmp(a, L"--env")) {
			TAKE();
			if (!wcschr(v, L'=') || c->nenv >= 32) {
				swprintf(err, errcap, L"--env は 名前=値 の形で (32 個まで): %ls", v);
				return -1;
			}
			wcopy(c->env[c->nenv++], 512, v);
		} else if (!wcscmp(a, L"--perf"))
			c->perf = 1;
		else if (!wcscmp(a, L"--no-perf"))
			c->perf = 0;
		else if (!wcscmp(a, L"--trap")) {
			TAKE();
			wcopy(c->trap, 16, v);
		} else if (!wcscmp(a, L"--disk-ro"))
			c->disk_ro = 1;
		else if (!wcscmp(a, L"--allow-parallel"))
			c->allow_parallel = 1;
		else if (!wcscmp(a, L"--logdir")) {
			TAKE();
			wcopy(c->logdir, MAX_PATH, v);
		} else if (!wcscmp(a, L"--with-basesystem"))
			c->with_bs = 1;
		else if (!wcscmp(a, L"--ipsw-auto"))
			c->ipsw_auto = 1;
		else if (!wcscmp(a, L"--no-ipsw-auto"))
			c->ipsw_auto = 0;
		else {
			swprintf(err, errcap, L"知らない引数: %ls (ydkmac --help)", a);
			return -1;
		}
#undef TAKE
	}
	return 0;
}

/* start の間の Ctrl+C: 1 回目はゲストにシステム終了を頼み、2 回目で強制終了 (ゲストを置き去りにしない) */
static BOOL WINAPI ctrl_handler(DWORD type)
{
	static volatile LONG count;
	if (type != CTRL_C_EVENT && type != CTRL_BREAK_EVENT)
		return FALSE;
	if (InterlockedIncrement(&count) == 1) {
		con_puts(L"Ctrl+C: ゲストにシステム終了を頼む (もう 1 回で強制終了)");
		request_shutdown();
	} else {
		force_stop();
	}
	return TRUE;
}

static const wchar_t *const usage =
	L"使い方: ydkmac [GUI]、ydkmac-cli <コマンド> [引数]\r\n"
	L"  --print-args [引数]   組み立てた ydkd-xnu の行と環境変数を出す (何も作らない)\r\n"
	L"  prepare [引数]        --print-args と同じものを出し、起こす前に要るファイルも作る (起こさない。--logdir が要る)\r\n"
	L"  start [引数]          起こし、ゲストが終わるまで見る (macOS の再起動なら起こし直す)。終了コードは ydkd-xnu のもの\r\n"
	L"                        (11 = ふつうの電源断)。Ctrl+C 1 回でシステム終了を頼み、2 回で強制終了\r\n"
	L"  stop                  動いているゲストにシステム終了を頼む\r\n"
	L"  status                動いているか\r\n"
	L"引数 (download\\launcher.ini の設定の上に重ねる):\r\n"
	L"  --defaults            ini を読まず既定から (スクリプト用)\r\n"
	L"  --image <img>  --nvram <file>  --cpus <n>  --mem <MB>  --fb <WxH>\r\n"
	L"  --[no-]gpu  --[no-]real-amfi  --[no-]real-sandbox  --[no-]restart (--no-restart)  --[no-]clipboard\r\n"
	L"  --[no-]seamless       シームレスモード (macOS を裏で動かしアプリ窓だけ Windows デスクトップに表示)\r\n"
	L"  --[no-]audio (音を鳴らす。既定は入)  --[no-]mic (マイクをゲストに見せる。既定は切)\r\n"
	L"  --[no-]arm64          開くアプリを ARM で動かす (build\\play-a64。tools/install-arm.ps1 で作る)\r\n"
	L"  --arm64-full          ユーザーランド全体をフル ARM64 で動かす (launchd / WindowServer / デーモン含む)\r\n"
	L"  --share <dir> --share-name <名前> --share-write  --no-share\r\n"
	L"  --drives  --drives-hide <文字>  --drives-write <文字>  --no-drives  --share-network\r\n"
	L"  --boot-args \"...\"  --env 名前=値 (値が空なら消す)  --[no-]perf (速さの記録)  --trap debug|veh\r\n"
	L"  --logdir <dir>  --disk-ro  --allow-parallel  --with-basesystem";

static int run_cli(int argc, wchar_t **argv)
{
	g_cli = 1;
	con_open();
	if (argc < 2) {
		con_puts(usage);
		return 2;
	}
	const wchar_t *a = argv[1];
	if (!wcscmp(a, L"--help") || !wcscmp(a, L"-h") || !wcscmp(a, L"/?")) {
		con_puts(usage);
		return 0;
	}
	enumerate_drives();
	struct cfg c;
	int defaults = 0;
	for (int i = 2; i < argc; i++)
		if (!wcscmp(argv[i], L"--defaults"))
			defaults = 1;
	if (defaults) {
		cfg_defaults(&c);
		c.ipsw_auto = 0; /* start-macos.ps1 が自分で Edit-GuestLine する既存経路を壊さない */
	} else {
		cfg_load(&c);
	}
	wchar_t err[1024];
	if (!wcscmp(a, L"--print-args") || !wcscmp(a, L"prepare") || !wcscmp(a, L"start")) {
		if (parse_opts(argc, argv, 2, &c, err, 1024) < 0) {
			con_puts(err);
			return 2;
		}
	} else if (argc > 2) {
		swprintf(err, 1024, L"%ls は引数を取らない", a);
		con_puts(err);
		return 2;
	}
	/*
	 * prepare (12-08): --print-args と同じものを出し、起こす前に要るファイル (記録の efi の root_hash と manifest、play-s3 の
	 * aks-kexts-realamfi) も作る。プロセスは起こさず止めない (tools/start-macos.ps1 がこれを読んで ydkd-xnu.exe を直に起こす)。
	 * --logdir が要る
	 */
	int prepare = !wcscmp(a, L"prepare");
	if (prepare && !c.logdir[0]) {
		con_puts(L"prepare には --logdir が要る");
		return 2;
	}
	if (!wcscmp(a, L"--print-args") || prepare) {
		/* --print-args は何も作らない。記録のフォルダは --logdir か仮の名前 */
		wchar_t logdir[MAX_PATH];
		if (c.logdir[0])
			wcscpy(logdir, c.logdir);
		else
			swprintf(logdir, MAX_PATH, L"%ls\\build\\logs\\daily\\<時刻>", g_root);
		struct plan *p = calloc(1, sizeof *p);
		if (!p || make_plan(&c, logdir, !prepare, p, err, 1024) < 0) {
			con_puts(p ? err : L"メモリが足りない");
			free(p);
			return 1;
		}
		if (S.note[0])
			msg(L"注意: %ls", S.note);
		msg(L"環境変数 (足すもの):");
		free(build_env(&c, p, logdir, 1));
		msg(L"作業のフォルダ: %ls", p->play);
		/* 行は msg (2048 字で切る) を通さずに出す。12-08 まで切れていて、tools/start-macos.ps1 が読んで起こすと kext のフォルダが欠けた */
		con_puts(p->cmd);
		free(p);
		return 0;
	}
	if (!wcscmp(a, L"start")) {
		SetConsoleCtrlHandler(ctrl_handler, TRUE);
		if (session_start(&c, err, 1024) < 0) {
			con_puts(err);
			return 1;
		}
		while (session_poll(1000))
			;
		return (int)S.last_exit;
	}
	if (!wcscmp(a, L"stop")) {
		if (!guest_running()) {
			con_puts(L"ゲストは動いていない");
			return 1;
		}
		if (!request_shutdown()) {
			con_puts(L"記録のフォルダの input.txt が見つからない");
			return 1;
		}
		return 0;
	}
	if (!wcscmp(a, L"status")) {
		wchar_t dir[MAX_PATH], s[MAX_PATH + 64];
		if (guest_running()) {
			if (newest_logdir(dir))
				swprintf(s, sizeof s / sizeof s[0], L"動いている (記録 %ls)", dir);
			else
				swprintf(s, sizeof s / sizeof s[0], L"動いている");
			con_puts(s);
			return 0;
		}
		con_puts(L"止まっている");
		return 1;
	}
	con_puts(usage);
	return 2;
}

static int no_root(int cli)
{
	const wchar_t *m = L"tools\\start-macos.ps1 が見つからない。ydkmac はリポジトリの中 (build\\ など) に置く";
	if (cli) {
		con_open();
		con_puts(m);
	} else {
		MessageBoxW(NULL, m, L"yadokari-xnu ランチャー", MB_OK | MB_ICONERROR);
	}
	return 1;
}

#ifdef YDKMAC_CLI
int wmain(int argc, wchar_t **argv)
{
	if (!find_root())
		return no_root(1);
	return run_cli(argc, argv);
}
#endif

#ifdef YDKMAC_CORE
/* --- ネイティブ Win32 GUI (src/launcher/ydkmac_gui.c) から呼ぶ口 --- */

int ydkc_init(const wchar_t *ini_override)
{
	if (!find_root())
		return 0;
	if (ini_override && ini_override[0])
		wcopy(g_ini, MAX_PATH, ini_override);
	enumerate_drives();
	rescan_targets();
	return 1;
}

const wchar_t *ydkc_root(void) { return g_root; }
const wchar_t *ydkc_play(void) { return g_play; }
const wchar_t *ydkc_ini(void) { return g_ini; }
int ydkc_arm_ready(void) { return arm_ready(); }
void ydkc_host_info(int *cpus, int *ram_gb) { host_info(cpus, ram_gb); }
void ydkc_preset_spec(int preset, int is_arm, int *cpus, int *mem_mb) { preset_spec(preset, is_arm, cpus, mem_mb); }
void ydkc_rescan_targets(void) { rescan_targets(); }
int ydkc_ntargets(void) { return g_ntargets; }
const struct ydkc_target *ydkc_target(int i) { return i >= 0 && i < g_ntargets ? &g_targets[i] : NULL; }
int ydkc_probe_ipsw(const wchar_t *img_or_dir, struct ydkc_target *out) { return probe_ipsw(img_or_dir, out); }
void ydkc_fill_target_stats(struct ydkc_target *t) { fill_target_stats(t); }

static void env_push(struct ydkc_env_item *arr, int *n, int max_n, int *miss, int req, int ok, const wchar_t *name, const wchar_t *ok_msg,
		     const wchar_t *ng_msg, const wchar_t *guide)
{
	if (*n >= max_n)
		return;
	struct ydkc_env_item *it = &arr[(*n)++];
	it->required = req;
	it->status = ok ? YDK_ENV_OK : (req ? YDK_ENV_MISSING : YDK_ENV_OPTIONAL);
	if (!ok && req && miss)
		(*miss)++;
	wcopy(it->name, 64, name);
	wcopy(it->detail, 160, ok ? ok_msg : ng_msg);
	wcopy(it->guide, 320, guide ? guide : L"");
}

int ydkc_check_env(struct ydkc_env_item *items, int max_items, int *missing_req)
{
	int n = 0, miss = 0;
	wchar_t p[MAX_PATH + 64], p2[MAX_PATH + 64], p3[MAX_PATH + 64];

	/* 1. SMC 鍵 (実機 Mac 由来・必須 — 初心者が最初に確認すべき項目を上段に配置) */
	swprintf(p, sizeof p / sizeof p[0], L"%ls\\download\\smc-keys.txt", g_root);
	env_push(items, &n, max_items, &miss, 1, file_exists(p), L"SMC 鍵 (smc-keys.txt)",
		 L"download\\smc-keys.txt (配置済み)", L"必須: 下の「smc-keys 導入」から実機 Mac の smc-keys.txt を指定してください",
		 L"【必須】実機 Mac の SMC 鍵（OSK0 / OSK1）。無いと macOS 起動時に DSMOS で停止します。実機 Mac から取得した smc-keys.txt を「smc-keys 導入」ボタンで配置してください。");

	/* 2. 機種情報 (SMBIOS・推奨) */
	swprintf(p, sizeof p / sizeof p[0], L"%ls\\download\\smbios.txt", g_root);
	env_push(items, &n, max_items, &miss, 0, file_exists(p), L"機種情報 (smbios.txt)",
		 L"download\\smbios.txt (Apple Account / App Store 対応)", L"推奨: Apple Account・App Store・iCloud を使う場合は「smbios 導入」から指定",
		 L"【推奨】実機 Mac の機種情報（シリアル番号・MLB・ROM 等）。無くても起動できますが、Apple Account サインイン・App Store・iCloud を使う場合に必要です。");

	/* 3. ローカル AMFI 署名鍵 (amfikeys.txt / AMFITrustedKeys.xml・推奨) */
	swprintf(p, sizeof p / sizeof p[0], L"%ls\\download\\amfi-key\\amfikeys.txt", g_root);
	swprintf(p2, sizeof p2 / sizeof p2[0], L"%ls\\download\\amfi-key\\AMFITrustedKeys.xml", g_root);
	int has_amfi_txt = file_exists(p);
	int has_amfi_xml = file_exists(p2);
	env_push(items, &n, max_items, &miss, 0, has_amfi_txt && has_amfi_xml, L"ローカル AMFI 署名鍵 (amfikeys.txt)",
		 L"download\\amfi-key (amfikeys.txt / XML 配置済み)",
		 (has_amfi_txt || has_amfi_xml) ? L"片方のみ検出: 「amfikeys 導入」で再指定すると両方を自動同期します"
						: L"推奨: 正規 AMFI で Metal GPU を動かす場合に必要（「amfikeys 導入」または mkamfikey.sh）",
		 L"【推奨】ローカル署名した GPU バンドルを正規 AMFI + Sandbox に通す鍵です。新規インストール時に NVRAM へ自動書き込みされます。「amfikeys 導入」で取り込むか、WSL で bash tools/mkamfikey.sh download/amfi-key を実行してください。");

	/* 4. ARM64 実行エンジン */
	int arm_ok = arm_bins_ready();
	env_push(items, &n, max_items, &miss, 1, arm_ok, L"ARM64 実行エンジン", L"build\\play-a64 (ydkd-xnu / ydkproc / xnu.dylib)",
		 L"必須: build\\play-a64 が不足しています (tools/install-arm.ps1)",
		 L"【必須】macOS 27 (ARM64e) を動かす実行バイナリ一式です。不足時は PowerShell で pwsh -File tools\\install-arm.ps1 を実行してください。");

	/* 5. x86_64 / Recovery 実行エンジン */
	swprintf(p, sizeof p / sizeof p[0], L"%ls\\ydkd-xnu.exe", g_play);
	swprintf(p2, sizeof p2 / sizeof p2[0], L"%ls\\xnu.dylib", g_play);
	env_push(items, &n, max_items, &miss, 1, file_exists(p) && file_exists(p2), L"x86_64 / Recovery エンジン",
		 L"build\\play-s3 (ydkd-xnu / xnu.dylib)", L"必須: build\\play-s3 が不足しています (tools/mkplay.sh)",
		 L"【必須】新規インストール時の Recovery 起動や x86_64 macOS 起動に使う実行バイナリです。不足時は tools/mkplay.sh を実行してください。");

	/* 6. GPU ホスト DLL */
	wchar_t reims[MAX_PATH], dll[MAX_PATH] = L"";
	swprintf(reims, MAX_PATH, L"%ls\\download\\reims", g_root);
	FILETIME bt = {0};
	find_newest(reims, L"reims_vgpu_c.dll", dll, &bt, 0);
	if (!dll[0]) {
		swprintf(p, sizeof p / sizeof p[0], L"%ls\\reims_vgpu_c.dll", g_arm);
		if (file_exists(p))
			wcscpy(dll, p);
	}
	env_push(items, &n, max_items, &miss, 0, dll[0] != 0, L"Metal GPU ホスト DLL", L"reims_vgpu_c.dll (Vulkan 描画有効)",
		 L"未検出 (ソフトウェア描画または GPU 無効で動作)",
		 L"【任意】Metal GPU アクセラレーションをホストの Vulkan で処理する DLL です。download\\reims または build\\play-a64 に配置します。");

	/* 7. GPU ゲストバンドル */
	swprintf(p, sizeof p / sizeof p[0], L"%ls\\download\\arm64\\reims-graphics.bundle", g_root);
	env_push(items, &n, max_items, &miss, 0, dir_exists(p), L"GPU ゲストバンドル (ARM64)", L"download\\arm64\\reims-graphics.bundle",
		 L"未検出 (IPSW 新規作成時の Metal 描画に必要)",
		 L"【新規インストール時必要】macOS 内に配置される Metal ドライババンドルです。download\\arm64\\reims-graphics.bundle に配置します。");

	/* 8. KDK セキュリティ kext (AMFI/Sandbox/Quarantine) */
	swprintf(p, sizeof p / sizeof p[0], L"%ls\\kdk26-amfi\\AppleMobileFileIntegrity.kext", g_work);
	swprintf(p2, sizeof p2 / sizeof p2[0], L"%ls\\kdk26-sbx\\Sandbox.kext", g_work);
	swprintf(p3, sizeof p3 / sizeof p3[0], L"%ls\\kdk26-qtn\\Quarantine.kext", g_work);
	env_push(items, &n, max_items, &miss, 0, dir_exists(p) && dir_exists(p2) && dir_exists(p3), L"KDK セキュリティ kext",
		 L"AMFI / Sandbox / Quarantine 抽出済み", L"未抽出 (代役 AMFI/Sandbox にフォールバック)",
		 L"【任意】正規の AMFI / Sandbox / Quarantine カーネル拡張です。無い場合は簡易モードへ自動フォールバックします（tools/mkseckexts.sh）。");

	/* 9. macOS 27 用 kext 一式 */
	swprintf(p, sizeof p / sizeof p[0], L"%ls\\build\\a64\\kext27\\Sandbox.kext", g_root);
	swprintf(p2, sizeof p2 / sizeof p2[0], L"%ls\\build\\a64\\kext27fp\\FairPlayIOKit.kext", g_root);
	swprintf(p3, sizeof p3 / sizeof p3[0], L"%ls\\kdk27-es\\System\\Library\\Extensions\\EndpointSecurity.kext", g_work);
	env_push(items, &n, max_items, &miss, 0, dir_exists(p) && dir_exists(p2) && dir_exists(p3), L"macOS 27.3 拡張 kext",
		 L"kext27 / FairPlay / EndpointSecurity 準備済み", L"一部未配置 (27.3 の一部機能が制限されます)",
		 L"【任意】macOS 27.3 の App Store / FairPlay / EndpointSecurity 用 kext です。配置済みだとフル機能で動作します。");

	/* 10. 新規インストール用ツール (Recovery + aeadec) */
	swprintf(p, sizeof p / sizeof p[0], L"%ls\\basesystem26.img", g_work);
	swprintf(p2, sizeof p2 / sizeof p2[0], L"%ls\\build\\aeadec.exe", g_root);
	swprintf(p3, sizeof p3 / sizeof p3[0], L"%ls\\build\\zbmdec.exe", g_root);
	env_push(items, &n, max_items, &miss, 0, file_exists(p) && file_exists(p2) && file_exists(p3), L"新規インストール基盤",
		 L"Recovery (basesystem26.img) + aeadec / zbmdec", L"未準備 (「新規 macOS をインストール」を使う際に必要)",
		 L"【新規インストール時必要】IPSW の復号・展開・ディスク初期化に使う基盤です。既存イメージを起動するだけなら不要です。");

	if (missing_req)
		*missing_req = miss;
	return n;
}

static int read_small_text(const wchar_t *path, char **out_buf, size_t *out_len, size_t max_bytes, wchar_t *err, size_t errcap)
{
	*out_buf = NULL;
	*out_len = 0;
	HANDLE h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
	if (h == INVALID_HANDLE_VALUE) {
		if (err)
			swprintf(err, errcap, L"ファイルを開けませんでした: %ls", path);
		return -1;
	}
	LARGE_INTEGER sz;
	if (!GetFileSizeEx(h, &sz) || sz.QuadPart <= 0 || (uint64_t)sz.QuadPart > max_bytes) {
		CloseHandle(h);
		if (err)
			swprintf(err, errcap, L"ファイルが空、または大きすぎます (%ls)", path);
		return -1;
	}
	char *b = malloc((size_t)sz.QuadPart + 1);
	if (!b) {
		CloseHandle(h);
		if (err)
			swprintf(err, errcap, L"メモリが不足しています");
		return -1;
	}
	DWORD got = 0;
	BOOL ok = ReadFile(h, b, (DWORD)sz.QuadPart, &got, NULL);
	CloseHandle(h);
	if (!ok || got == 0) {
		free(b);
		if (err)
			swprintf(err, errcap, L"ファイルを読み込めませんでした: %ls", path);
		return -1;
	}
	b[got] = 0;
	*out_buf = b;
	*out_len = got;
	return 0;
}

int ydkc_import_download(const wchar_t *src, const wchar_t *rel_dst, wchar_t *err, size_t errcap)
{
	char *txt = NULL;
	size_t tlen = 0;
	if (read_small_text(src, &txt, &tlen, 256u << 10, err, errcap) < 0)
		return -1;
	int looks_ok = 1;
	if (!_wcsicmp(rel_dst, L"smc-keys.txt")) {
		looks_ok = strstr(txt, "OSK0") != NULL || strstr(txt, "OSK1") != NULL || strchr(txt, '=') != NULL || strchr(txt, ':') != NULL;
		if (!looks_ok && err)
			swprintf(err, errcap, L"smc-keys.txt の形式ではないようです（OSK0 / OSK1 等のキー行が見つかりません）。");
	} else if (!_wcsicmp(rel_dst, L"smbios.txt")) {
		looks_ok = strchr(txt, '=') != NULL || strchr(txt, ':') != NULL;
		if (!looks_ok && err)
			swprintf(err, errcap, L"smbios.txt の形式ではないようです（キー=値 の行が見つかりません）。");
	}
	free(txt);
	if (!looks_ok)
		return -1;

	wchar_t dir[MAX_PATH], dst[MAX_PATH + 64];
	swprintf(dir, MAX_PATH, L"%ls\\download", g_root);
	CreateDirectoryW(dir, NULL);
	swprintf(dst, sizeof dst / sizeof dst[0], L"%ls\\%ls", dir, rel_dst);
	wchar_t fsrc[MAX_PATH] = L"", fdst[MAX_PATH] = L"";
	GetFullPathNameW(src, MAX_PATH, fsrc, NULL);
	GetFullPathNameW(dst, MAX_PATH, fdst, NULL);
	if (fsrc[0] && fdst[0] && !_wcsicmp(fsrc, fdst))
		return 0;
	SetFileAttributesW(dst, FILE_ATTRIBUTE_NORMAL);
	if (!CopyFileW(src, dst, FALSE)) {
		if (err)
			swprintf(err, errcap, L"%ls へコピーできませんでした (エラー %lu)", dst, GetLastError());
		return -1;
	}
	return 0;
}

int ydkc_import_amfikeys(const wchar_t *src, wchar_t *err, size_t errcap)
{
	char *txt = NULL;
	size_t tlen = 0;
	if (read_small_text(src, &txt, &tlen, 1u << 20, err, errcap) < 0)
		return -1;
	const char *d0 = strstr(txt, "<dict>");
	const char *d1 = d0 ? strstr(d0, "</dict>") : NULL;
	/* 最後の </dict> までを取る (入れ子の dict を含むため) */
	if (d0 && d1) {
		const char *scan = d1;
		while ((scan = strstr(scan + 7, "</dict>")) != NULL)
			d1 = scan;
	}
	if (!d0 || !d1 || !strstr(d0, "trustedKeys")) {
		free(txt);
		if (err)
			swprintf(err, errcap,
				 L"AMFI 署名鍵の形式ではないようです。\n"
				 L"amfikeys.txt または AMFITrustedKeys.xml（trustedKeys を含むファイル）を選択してください。");
		return -1;
	}
	size_t xlen = (size_t)((d1 + 7) - d0);
	/* 改行を省いた 1 行 XML を作る (AMFI の OSUnserializeXML / nvram -f 要件) */
	char *xml = malloc(xlen + 1);
	if (!xml) {
		free(txt);
		if (err)
			swprintf(err, errcap, L"メモリが不足しています");
		return -1;
	}
	size_t xn = 0;
	for (size_t i = 0; i < xlen; i++) {
		if (d0[i] != '\r' && d0[i] != '\n')
			xml[xn++] = d0[i];
	}
	xml[xn] = 0;
	free(txt);

	wchar_t dir[MAX_PATH], p_xml[MAX_PATH + 64], p_txt[MAX_PATH + 64];
	swprintf(dir, MAX_PATH, L"%ls\\download", g_root);
	CreateDirectoryW(dir, NULL);
	swprintf(dir, MAX_PATH, L"%ls\\download\\amfi-key", g_root);
	CreateDirectoryW(dir, NULL);
	swprintf(p_xml, sizeof p_xml / sizeof p_xml[0], L"%ls\\AMFITrustedKeys.xml", dir);
	swprintf(p_txt, sizeof p_txt / sizeof p_txt[0], L"%ls\\amfikeys.txt", dir);

	FILE *fx = _wfopen(p_xml, L"wb");
	FILE *ft = _wfopen(p_txt, L"wb");
	int ok = fx != NULL && ft != NULL;
	if (fx) {
		ok &= fwrite(xml, 1, xn, fx) == xn;
		ok &= fclose(fx) == 0;
	}
	if (ft) {
		static const char pfx[] = "AMFITrustedKeys\t";
		static const char sfx[] = "%00\n";
		ok &= fwrite(pfx, 1, sizeof pfx - 1, ft) == sizeof pfx - 1;
		ok &= fwrite(xml, 1, xn, ft) == xn;
		ok &= fwrite(sfx, 1, sizeof sfx - 1, ft) == sizeof sfx - 1;
		ok &= fclose(ft) == 0;
	}
	free(xml);
	if (!ok) {
		if (err)
			swprintf(err, errcap, L"download\\amfi-key へ書き込めませんでした");
		return -1;
	}
	return 0;
}

static const wchar_t *const kCleanupNames[] = {
	L"os.dmg",
	L"os.dmg.aea",
	L"cryptex-os.dmg",
	L"cryptex-os.dmg.aea",
	L"cryptex-app.dmg",
	L"BuildManifest.plist",
	L"os.root_hash",
	L"os.trustcache",
	L"cryptex-os.root_hash",
	L"cryptex-os.trustcache",
	L"cryptex-app.root_hash",
	L"cryptex-app.trustcache",
	L"_payload.img",
	L"_payload.img.ydkread",
};

static int cleanup_target_safe(const wchar_t *ipsw_dir)
{
	if (!ipsw_dir || !ipsw_dir[0] || !dir_exists(ipsw_dir))
		return 0;
	wchar_t img[MAX_PATH + 32], meta[MAX_PATH + 32], dsc[MAX_PATH + 64];
	swprintf(img, sizeof img / sizeof img[0], L"%ls\\target.img", ipsw_dir);
	swprintf(meta, sizeof meta / sizeof meta[0], L"%ls\\meta.json", ipsw_dir);
	swprintf(dsc, sizeof dsc / sizeof dsc[0], L"%ls\\arm64\\dyld_shared_cache_arm64e", ipsw_dir);
	if (!file_exists(img) || !file_exists(meta) || !file_exists(dsc))
		return 0;
	struct apfs a;
	struct apfs_bootinfo bi;
	int ok = (apfs_open(&a, img) == 0 && apfs_bootinfo(&a, &bi) == 0 && bi.nsnap >= 1);
	apfs_close(&a);
	return ok;
}

static void fmt_bytes_short(ULONGLONG b, wchar_t *out, size_t cap)
{
	if (b >= (1ull << 30))
		swprintf(out, cap, L"%.2f GB", (double)b / (double)(1ull << 30));
	else if (b >= (1ull << 20))
		swprintf(out, cap, L"%.1f MB", (double)b / (double)(1ull << 20));
	else if (b >= (1ull << 10))
		swprintf(out, cap, L"%.1f KB", (double)b / (double)(1ull << 10));
	else
		swprintf(out, cap, L"%llu B", (unsigned long long)b);
}

static void cleanup_append_line(struct ydkc_cleanup_info *out, const wchar_t *name, ULONGLONG sz)
{
	out->nfiles++;
	out->total_bytes += sz;
	size_t cur = wcslen(out->summary);
	if (cur + 96 >= sizeof out->summary / sizeof out->summary[0])
		return;
	wchar_t sb[32];
	fmt_bytes_short(sz, sb, 32);
	swprintf(out->summary + cur, sizeof out->summary / sizeof out->summary[0] - cur, L"  • %ls (%ls)\n", name, sb);
}

int ydkc_scan_cleanup(const wchar_t *ipsw_dir, struct ydkc_cleanup_info *out)
{
	memset(out, 0, sizeof *out);
	if (!ipsw_dir || !ipsw_dir[0] || !dir_exists(ipsw_dir))
		return 0;
	out->safe_ok = cleanup_target_safe(ipsw_dir);
	for (size_t i = 0; i < sizeof kCleanupNames / sizeof kCleanupNames[0]; i++) {
		wchar_t p[MAX_PATH + 48];
		swprintf(p, sizeof p / sizeof p[0], L"%ls\\%ls", ipsw_dir, kCleanupNames[i]);
		WIN32_FILE_ATTRIBUTE_DATA fad;
		if (GetFileAttributesExW(p, GetFileExInfoStandard, &fad) && !(fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
			ULARGE_INTEGER u = {.LowPart = fad.nFileSizeLow, .HighPart = fad.nFileSizeHigh};
			cleanup_append_line(out, kCleanupNames[i], u.QuadPart);
		}
	}
	/* ダウンロード中断時の一時ファイル (*.part, *.done) */
	static const wchar_t *const pats[2] = {L"*.part", L"*.done"};
	for (int pi = 0; pi < 2; pi++) {
		wchar_t pat[MAX_PATH + 32];
		swprintf(pat, sizeof pat / sizeof pat[0], L"%ls\\%ls", ipsw_dir, pats[pi]);
		WIN32_FIND_DATAW fd;
		HANDLE h = FindFirstFileW(pat, &fd);
		if (h == INVALID_HANDLE_VALUE)
			continue;
		do {
			if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
				continue;
			ULARGE_INTEGER u = {.LowPart = fd.nFileSizeLow, .HighPart = fd.nFileSizeHigh};
			cleanup_append_line(out, fd.cFileName, u.QuadPart);
		} while (FindNextFileW(h, &fd));
		FindClose(h);
	}
	return out->nfiles;
}

int ydkc_run_cleanup(const wchar_t *ipsw_dir, int *deleted_files, ULONGLONG *freed_bytes, wchar_t *err, size_t errcap)
{
	if (deleted_files)
		*deleted_files = 0;
	if (freed_bytes)
		*freed_bytes = 0;
	if (!cleanup_target_safe(ipsw_dir)) {
		if (err)
			swprintf(err, errcap, L"完成済みの target.img を確認できなかったため、安全のため削除を中止しました。");
		return -1;
	}
	int ndel = 0, nfail = 0;
	ULONGLONG freed = 0;
	for (size_t i = 0; i < sizeof kCleanupNames / sizeof kCleanupNames[0]; i++) {
		wchar_t p[MAX_PATH + 48];
		swprintf(p, sizeof p / sizeof p[0], L"%ls\\%ls", ipsw_dir, kCleanupNames[i]);
		WIN32_FILE_ATTRIBUTE_DATA fad;
		if (!GetFileAttributesExW(p, GetFileExInfoStandard, &fad) || (fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY))
			continue;
		ULARGE_INTEGER u = {.LowPart = fad.nFileSizeLow, .HighPart = fad.nFileSizeHigh};
		SetFileAttributesW(p, FILE_ATTRIBUTE_NORMAL);
		if (DeleteFileW(p)) {
			ndel++;
			freed += u.QuadPart;
		} else {
			nfail++;
		}
	}
	static const wchar_t *const pats[2] = {L"*.part", L"*.done"};
	for (int pi = 0; pi < 2; pi++) {
		wchar_t pat[MAX_PATH + 32];
		swprintf(pat, sizeof pat / sizeof pat[0], L"%ls\\%ls", ipsw_dir, pats[pi]);
		WIN32_FIND_DATAW fd;
		HANDLE h = FindFirstFileW(pat, &fd);
		if (h == INVALID_HANDLE_VALUE)
			continue;
		do {
			if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
				continue;
			wchar_t p[MAX_PATH + 64];
			swprintf(p, sizeof p / sizeof p[0], L"%ls\\%ls", ipsw_dir, fd.cFileName);
			ULARGE_INTEGER u = {.LowPart = fd.nFileSizeLow, .HighPart = fd.nFileSizeHigh};
			SetFileAttributesW(p, FILE_ATTRIBUTE_NORMAL);
			if (DeleteFileW(p)) {
				ndel++;
				freed += u.QuadPart;
			} else {
				nfail++;
			}
		} while (FindNextFileW(h, &fd));
		FindClose(h);
	}
	if (deleted_files)
		*deleted_files = ndel;
	if (freed_bytes)
		*freed_bytes = freed;
	if (nfail > 0 && err) {
		swprintf(err, errcap, L"%d 個のファイルを削除できませんでした（他プロセスが使用中の可能性があります）。", nfail);
		return -1;
	}
	return 0;
}

void ydkc_open_dir(const wchar_t *path)
{
	if (path && path[0])
		ShellExecuteW(NULL, L"open", path, NULL, NULL, SW_SHOWNORMAL);
}
void ydkc_cfg_defaults(struct cfg *c) { cfg_defaults(c); }
void ydkc_cfg_load(struct cfg *c) { cfg_load(c); }
void ydkc_cfg_save(const struct cfg *c) { cfg_save(c); }
int ydkc_ndrives(void) { return g_ndrv; }
const struct drive *ydkc_drive(int i) { return i >= 0 && i < g_ndrv ? &g_drv[i] : NULL; }
int ydkc_start(const struct cfg *c, wchar_t *err, size_t errcap) { return session_start(c, err, errcap); }
int ydkc_request_shutdown(void) { return request_shutdown(); }
void ydkc_force_stop(void) { force_stop(); }
void ydkc_open_logs(void) { open_logs(); }
int ydkc_run_cli(int argc, wchar_t **argv) { return run_cli(argc, argv); }
int ydkc_no_root(int cli) { return no_root(cli); }
int ydkc_parse_opts(int argc, wchar_t **argv, int i, struct cfg *c, wchar_t *err, size_t errcap) { return parse_opts(argc, argv, i, c, err, errcap); }

void ydkc_poll(void)
{
	if (S.proc)
		session_poll(0);
}

void ydkc_state(struct ydkc_state *st)
{
	st->own = S.proc != NULL;
	st->running = S.proc != NULL || guest_running(); /* 自分の子が動いていれば数えない (プロセスの一覧を取るのは重い) */
	st->n = S.n;
	st->t_start = S.t_start;
	st->shutdown_t0 = S.shutdown_t0;
	st->last_exit = S.last_exit;
	st->launched = S.launched;
	st->real_amfi = S.real_amfi;
	st->real_sbx = S.real_sbx;
	st->note = S.note;
	st->logdir = S.logdir;
}

const wchar_t *ydkc_log(int *dirty)
{
	if (dirty)
		*dirty = S.log_dirty;
	S.log_dirty = 0;
	return S.log ? S.log : L"";
}

/* 一番新しい記録の launcher.txt の終わりの「ydkd-xnu が終わった: 終了コード N」と、そのファイルの時刻 */
int ydkc_last_run(SYSTEMTIME *when, long long *code)
{
	wchar_t dir[MAX_PATH], p[MAX_PATH + 32];
	if (!newest_logdir(dir))
		return 0;
	swprintf(p, sizeof p / sizeof p[0], L"%ls\\launcher.txt", dir);
	HANDLE h = CreateFileW(p, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING, 0, NULL);
	if (h == INVALID_HANDLE_VALUE)
		return 0;
	int found = 0;
	DWORD size = GetFileSize(h, NULL), got = 0;
	FILETIME ft, lt;
	if (size != INVALID_FILE_SIZE && size < (4u << 20) && GetFileTime(h, NULL, NULL, &ft)) {
		char *b = malloc(size + 1);
		if (b && ReadFile(h, b, size, &got, NULL)) {
			b[got] = 0;
			static const char key[] = "ydkd-xnu \xe3\x81\x8c\xe7\xb5\x82\xe3\x82\x8f\xe3\x81\xa3\xe3\x81\x9f: \xe7\xb5\x82\xe4\xba\x86\xe3\x82\xb3\xe3\x83\xbc\xe3\x83\x89 "; /* ydkd-xnu が終わった: 終了コード  */
			for (char *q = strstr(b, key); q; q = strstr(q + 1, key)) {
				*code = strtoll(q + sizeof key - 1, NULL, 10);
				found = 1;
			}
			if (found && FileTimeToLocalFileTime(&ft, &lt))
				FileTimeToSystemTime(&lt, when);
		}
		free(b);
	}
	CloseHandle(h);
	return found;
}
#endif /* YDKMAC_CORE */
