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
#include "resource.h"
#include "ydkmac_core.h" /* struct cfg、struct drive、MAXDRV (新しい画面の ydkmac2.exe と共に使う) */

#define CMD_CAP 16384

static struct drive g_drv[MAXDRV];
static int g_ndrv;

static wchar_t g_root[MAX_PATH], g_play[MAX_PATH], g_work[MAX_PATH], g_ini[MAX_PATH];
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
			swprintf(g_play, MAX_PATH, L"%ls\\build\\play-s3", g_root);
			swprintf(g_work, MAX_PATH, L"%ls\\download\\work", g_root);
			swprintf(g_ini, MAX_PATH, L"%ls\\download\\launcher.ini", g_root);
			return 1;
		}
	}
	return 0;
}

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

/*
 * 名前の合うプロセスのうち、実行ファイルがこのリポジトリの play-s3 (g_play) にあるものだけを止める。12-08 まで名前だけで止めて
 * いたので、ほかの yadokari (Linux の方。G:\ydk\ydkd.exe などが同じ名前の ydkproc.exe を使う) のプロセスまで止めていた
 */
static void kill_by_name(const wchar_t *name)
{
	DWORD pids[256];
	int n = find_procs(name, pids, 256);
	size_t pl = wcslen(g_play);
	for (int i = 0; i < n && i < 256; i++) {
		HANDLE h = OpenProcess(PROCESS_TERMINATE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pids[i]);
		if (!h)
			continue;
		wchar_t path[MAX_PATH * 2];
		DWORD len = sizeof path / sizeof path[0];
		if (pl && QueryFullProcessImageNameW(h, 0, path, &len) && len > pl && _wcsnicmp(path, g_play, pl) == 0 &&
		    path[pl] == L'\\' && !wcschr(path + pl + 1, L'\\'))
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
	c->fast = 1;
	c->gpu = 1;
	c->clipboard = 1; /* Windows とゲストでクリップボードの文字を行き来させる (ydkd-xnu の --clipboard) */
	c->real_amfi = 1;
	c->real_sbx = 1;
	/*
	 * メモリの既定はホストのメモリから (12-05: 6 GB では Xcode や App Store を開いた後に一杯になり、圧縮と追い出しの中で
	 * システム設定が落ちた)。90 GB 以上なら 16 GB (利用者「このマシンでは16GB割り当ててもいいよ」。今の PC は 95 GB)、64 GB 以上なら 12 GB、32 GB 以上なら 8 GB、ほかは 6 GB
	 */
	MEMORYSTATUSEX ms = {.dwLength = sizeof ms};
	uint64_t gb = GlobalMemoryStatusEx(&ms) ? ms.ullTotalPhys >> 30 : 0;
	c->mem = gb >= 90 ? 16384 : gb >= 63 ? 12288 : gb >= 31 ? 8192 : 6144;
	/* 既定で見せないドライブ: 利用者のプロファイルのあるドライブ (読むだけでも ~/.ssh などが読める) */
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
	c->fast = ini_int(L"fast", c->fast);
	c->gpu = ini_int(L"gpu", c->gpu);
	c->clipboard = ini_int(L"clipboard", c->clipboard);
	/* 速さの記録 (YDK_PERF=1): プロセスの名前ごとのフォルトとトラップの時間を数え、システム終了の時に記録 (play-1.log) に出す。
	 * ふだん使いながら、重いと感じた所を後で記録と突き合わせる (利用者「実際に触ってとかになると思う」12-06) */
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
	/* ドライブ: 前の版の鍵 (share_drives、share_drives_skip、share_drives_write) も読む */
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
	/* 無いファイルに書くと ANSI になって日本語のパスが崩れるので、先に UTF-16 の BOM だけのファイルを作る */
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
	ini_put_int(L"fast", c->fast);
	ini_put_int(L"gpu", c->gpu);
	ini_put_int(L"clipboard", c->clipboard);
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
	/* 前の版の鍵は消す (読み違えないように) */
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
	int real_amfi, real_sbx, gpu, cpus, mem, drives;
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
 * 使うので、--boot-args を後ろに足すだけでは Fast mode の値 (例 ydk_faround_exec=16) を上書きできなかった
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

/*
 * 起こす行を組み立てる (並びは play.ps1 と同じ)。dry なら何も作らず書かない (--print-args)。誤りなら -1 と err
 */
static int make_plan(const struct cfg *c, const wchar_t *logdir, int dry, struct plan *p, wchar_t *err, size_t errcap)
{
	memset(p, 0, sizeof *p);
	swprintf(p->exe, MAX_PATH, L"%ls\\ydkd-xnu.exe", g_play);
	wchar_t dylib[MAX_PATH];
	swprintf(dylib, MAX_PATH, L"%ls\\xnu.dylib", g_play);
	if (!file_exists(p->exe) || !file_exists(dylib)) {
		swprintf(err, errcap, L"%ls に ydkd-xnu.exe か xnu.dylib が無い", g_play);
		return -1;
	}
	/* イメージ (既定は download\macos-image.txt の 1 行目) と NVRAM (<イメージ>.nvram) */
	if (c->image[0])
		wcscpy(p->image, c->image);
	else
		read_image_txt(p->image);
	if (!p->image[0] || !file_exists(p->image)) {
		swprintf(err, errcap, L"イメージが無い: %ls", p->image[0] ? p->image : L"(download\\macos-image.txt が無いか空)");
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
				wchar_t wp[512], we[512];
				swprintf(err, errcap, L"Preboot の %ls を取り出せない: %ls", W8(path, wp, 512), W8(a.err, we, 512));
				apfs_close(&a);
				return -1;
			}
		}
	}
	apfs_close(&a);
	/* GPU: 一番新しい reims_vgpu_c.dll と、ゲストの kext の置き場 */
	wchar_t reims[MAX_PATH], gpukx[MAX_PATH];
	swprintf(reims, MAX_PATH, L"%ls\\download\\reims", g_root);
	swprintf(gpukx, MAX_PATH, L"%ls\\kexts-gpu", reims);
	if (c->gpu) {
		FILETIME bt = {0};
		find_newest(reims, L"reims_vgpu_c.dll", p->gpu_dll, &bt, 0);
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
	p->real_sbx = p->real_amfi && c->real_sbx;
	wchar_t t2[MAX_PATH + 64];
	swprintf(t, sizeof t / sizeof t[0], L"%ls\\Sandbox.kext", sbx);
	swprintf(t2, sizeof t2 / sizeof t2[0], L"%ls\\Quarantine.kext", qtn);
	if (p->real_sbx && (!dir_exists(t) || !dir_exists(t2))) {
		p->real_sbx = 0;
		if (!S.note[0])
			swprintf(S.note, 320, L"正規の Sandbox と Quarantine の kext をロードできない (%ls か %ls に無い)。Sandbox と隔離の確かめをしない形で起こす", sbx, qtn);
	}
	/* CPU: 指定が無ければ、論理コアの数 - 8 を 4〜12 に (start-macos.ps1 と同じ) */
	p->cpus = c->cpus;
	if (p->cpus <= 0) {
		int lc = (int)GetActiveProcessorCount(ALL_PROCESSOR_GROUPS) - 8;
		p->cpus = lc < 4 ? 4 : lc > 12 ? 12 : lc;
	}
	p->mem = c->mem > 0 ? c->mem : 6144;
	if (c->drives_on)
		drive_lists(c, p->skip, p->write, &p->drives);
	/* 本物の AMFI のモードの AppleUSBTDM の代わりだけの置き場 (play.ps1 と同じく毎回作り直す) */
	wchar_t aks[MAX_PATH], aksr[MAX_PATH];
	swprintf(aks, MAX_PATH, L"%ls\\aks-kexts", g_play);
	swprintf(aksr, MAX_PATH, L"%ls\\aks-kexts-realamfi", g_play);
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

	/* 起動の引数 (play.ps1 の段 3 の形に、start-macos.ps1 の足すもの、正規の AMFI と Sandbox) */
	wchar_t ba[2048];
	wchar_t wsnap[256], wgrp[40], wsys[40];
	swprintf(ba, 2048, L"ydk_unauth_root=1 ydk_rootsnap=%ls ydk_bootuuid=%ls -no_panic_dialog ydk_rootuuid=%ls%ls%ls%ls%ls",
		 W8(p->bi.snap, wsnap, 256), W8(p->bi.group, wgrp, 40), W8(p->bi.system, wsys, 40), p->gpu ? L" ydk_gpu=1" : L"",
		 c->fast ? L" ydk_srreplay_file=1 ydk_faround_file=1 ydk_srreplay_fork=1 ydk_contig=1 ydk_famax=256 ydk_resfast=1"
			   /* ydk_stackfault=3 (12-13。前は 1 = 頭の 4 枚): 小さな環境の pthread_create_join 74 → 69〜71 µs。2 枚ではフォルトが戻り 82〜88 µs */
			   L" ydk_protfault=1 ydk_mmapfault=1 ydk_stackfault=3 ydk_srreplay_probe=32 ydk_bigrun=1"
			   /* __DATA_CONST を写しに替えても影を外さない (パッチ 0037。Safari の更新の WebKit を読む WebContent の立ち上げのフォルト。利用者「入れちゃっていいよ」12-06) */
			   L" ydk_dckeep=1"
			   /* ファイルの私的な写しへの書きの先置き (user_ydk.c。利用者「フォルトを減らしまくって」12-06)。
			    * ファイルのコードの実行の先置き (ydk_faround_exec=16) は 12-12 に外した: 置いたページの約 27% しか使われず、ubench の spawn、
			    * clang --version (約 3 割遅い)、Safari の主スレッドの trap (温かい回 65〜83 ms、初回 181 ms 多い) のどれでも損 (internal/todo/review-claude-2026-12-12.md) */
			   L" ydk_facow=1 ydk_forkcow=1"
			   /* 名前ごとに前に踏んだ共有キャッシュの単位をまとめて置く (shadow_ydk.c。12-06) */
			   L" ydk_shadow_byname=1"
			   /* 初めて動くファイルの依存を裏で先に取り込む (ingest_ydk.c。todo の firstrun、12-06) */
			   L" ydk_ingest_deps=1"
			   /* 返された大きいデータ用バッファを使い回す (パッチ 0039。Apple の zlib の kext が展開のたびに取っては返す。1 回目の Safari 4.32 → 3.87 秒、
			    * 3 回ずつ。todo の coldlaunch、12-09 に入れた) */
			   L" ydk_klcache=1"
			   /* iOS シミュレーターの process で、dyld_sim が貼った iPad の共有キャッシュにも影を置く (shadow_ydk.c の simshadow。
			    * iPad の起動 29.3 / 29.7 → 21.4〜26.2 秒。12-11 に入れた) */
			   L" ydk_simshadow=1"
			   /* dyld_sim から見た macOS 側の libsystem_kernel / platform / pthread の st_dev を dyld_sim のものに合わせ、キャッシュの上書きと
			    * 見られないようにする (user_ydk.c の sd_leave。xpcproxy_sim 1 回の読み / 書きのフォルト 547 / 574 → 84 / 102、
			    * iPad の起動 28.3 → 23.5 / 25.2 秒。利用者「入れちゃっていいよ」12-15) */
			   L" ydk_simdev=1"
			   /* macOS の共有キャッシュを band に page-in し、影のファイルを使わない (band_ydk.c、パッチ 0040。ydkd-xnu の YDK_DSCBAND=1 と組。
			    * 影の回と同じ条件で交互に測って同じ所: Safari 3.47 / 2.64 秒 (影 3.72 / 2.71)、umap 530 万 (影 538 万)。12-11) */
			   L" ydk_band=1"
			   /* vCPU と ydkproc のやり取りの競合・空回りを削る (todo の simcpu、12-13〜14):
			    * - ydk_kslot=1: 共通 mailbox を取り合わずスレッドの枠の state だけを見る (busybox 8 並列で syscall 160 → 880 万回/秒)
			    * - ydk_kspin_adapt=1: urun 後の空回りを早く戻りそうなスレッドだけにする (空回り 38% → 12%)
			    * - ydk_pollclaim=1: 数の変化ごとに cmpxchg で取った 1 CPU だけ upoll (YDK_IDLE_CLAIM=1・YDK_IDLE_SPINNERS=2 と組。
			    *   iPad 起動 37.6 秒 638 コア秒 → 34.1 秒 543 コア秒) */
			   L" ydk_kslot=1 ydk_kspin_adapt=1 ydk_pollclaim=1"
			 : L"",
		 p->real_amfi ? L" ydk_realamfi=1" : L"", p->real_sbx ? L" ydk_realsbx=1" : L"");
	/* 速さの記録: 全部のプロセスの名前ごとにフォルトの種類 (共有キャッシュ / ファイル / 無名) も数える (replay_ydk.c の ydk_pfkind=*) */
	if (c->perf && wcslen(ba) + 16 < 2048)
		wcscat(ba, L" ydk_pfkind=*");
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
	static const wchar_t *kx1[] = {L"P\\xnu-kexts", L"P\\gfx-kexts", L"P\\hid-kexts", L"W\\hid26", L"W\\kdk26-kc", L"W\\kdk26-apfs",
				       L"W\\kdk26-di", L"W\\kdk26-fsc"};
	for (size_t i = 0; i < sizeof kx1 / sizeof kx1[0]; i++) {
		wchar_t d[MAX_PATH];
		swprintf(d, MAX_PATH, L"%ls\\%ls", kx1[i][0] == L'P' ? g_play : g_work, kx1[i] + 2);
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
	if (c->clipboard)
		arg_append(cmd, cap, L"--clipboard");
	if (p->real_sbx) {
		argf(cmd, cap, L"--kextdir=%ls", sbx);
		argf(cmd, cap, L"--kextdir=%ls", qtn);
	}
	swprintf(t, sizeof t / sizeof t[0], L"%ls\\download\\smc-keys.txt", g_root);
	if (file_exists(t)) {
		argf(cmd, cap, L"--smc-keys=%ls", t);
		argf(cmd, cap, L"--kextdir=%ls\\smc-kexts", g_play);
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
		swprintf(slirp, MAX_PATH, L"%ls\\libslirp-0.dll", g_play);
		swprintf(nk, MAX_PATH, L"%ls\\net-kexts", g_play);
		swprintf(kn, MAX_PATH, L"%ls\\kdk26-net", g_work);
		if (file_exists(slirp) && dir_exists(nk) && dir_exists(kn)) {
			arg_append(cmd, cap, L"--net");
			argf(cmd, cap, L"--kextdir=%ls", nk);
			argf(cmd, cap, L"--kextdir=%ls", kn);
		}
	}
	argf(cmd, cap, L"--fb=%ls", c->fb[0] ? c->fb : L"1280x800");
	arg_append(cmd, cap, dylib);
	return 0;
}

/* 子の環境変数: 今の環境に、常に置くもの (入力のファイル、YDK_DSCVIEW_DC、YDK_TRAP) と、Fast mode の値 (前もって決めて
 * あるものはそのまま。start-macos.ps1 と同じ) を足す。並びは名前の順 (CreateProcess の決まり) */
static const wchar_t *fast_env[][2] = {
	{L"YDK_UNMAP_KNOWN", L"1"}, {L"YDK_PH_KNOWN", L"1"}, {L"YDK_UPROT", L"1"}, {L"YDK_BIGVIEW", L"2"}, {L"YDK_BIGPH", L"1"},
	{L"YDK_SPARE_THREAD", L"1"}, {L"YDK_RAM_TOUCH", L"2"},
	/* ydkproc の作り置きと使い回し:
	 * - 12-06: 4 個ではログイン前後の XPC 同時起動で尽きていた (093014)。
	 * - 12-13: 並列 cptest で Windows の CreateProcess が直列化 (10〜15 ms/個) していることを確認。作り手 24 本は待ち行列と
	 *   CPU 競合を増やすだけなので 6 本 + 低優先度 (YDK_SPARE_LOWPRIO=1) に抑え、短命・単一スレッドの ydkproc を非同期に掃除して
	 *   再利用する (YDK_PROC_REUSE=2)。macOS 全体で fork_exit 9.1 → 2.4 ms、fork_exec 21.7 → 11.0 ms、posix_spawn 12.2 → 8.0 ms */
	{L"YDK_SPARE", L"32"}, {L"YDK_SPARE_WORKERS", L"6"}, {L"YDK_SPARE_LOWPRIO", L"1"}, {L"YDK_PROC_REUSE", L"2"},
	{L"YDK_HOST_CURSOR", L"1"}, {L"YDK_GPU_HIRES", L"1"}, {L"YDK_GPU_WINDOW", L"1"}, {L"YDK_GPU_WINDOW_CAPTURE", L"0"},
	{L"YDK_GS_MOVE", L"1"}, {L"YDK_THREAD_POOL", L"4"},
	/* 置き場所が足りない %gs を低い番地の置き場で受ける (src/ydkd-xnu/gsabs.h。Safari の更新の WebKit で、ページのロードが 11 秒 → 2.9 秒) */
	{L"YDK_GS_ABS", L"1"},
	/* 共有キャッシュの影を疎なファイルにし、触った粒だけゲストに埋めさせる (src/ydkd-xnu/shadow.c の sparse_create。影 4.88 → 1.97 GB。12-06) */
	{L"YDK_DSCFILL", L"sparse"},
	/* ディスクの先読みの記録を前の起動と混ぜず、上限 (4 GB) までの印にする (src/ydkd-xnu/hostdisk.c の rd_save。混ぜ続けて 24.5 GB に
	 * 積み上がり、先読みが効いていなかった。1 回目の Safari の区間のディスクの待ち 500 → 110 ms。12-08、todo の coldlaunch)。
	 * 12-09: fresh → recent (直近 3 回の起動の記録を、2 つ以上に出る所 → 直前だけ → 古いだけの順に先読み。直前の起動で Safari を
	 * 開かなかった次の起動でも、1 回目の Safari の区間のディスクの待ち 1,317 → 95 ms) */
	{L"YDK_DISK_RECORD", L"recent"},
	/*
	 * macOS の共有キャッシュの band (起動の引数 ydk_band=1 と組。影のファイルを使わない。12-11。decisions の「shadow file を外す」)。
	 * iOS シミュレーターのキャッシュの直の map (YDK_DSCDIRECT=1) はまだ入れない (iPad の起動 25.6 / 28.0 秒で影の温まった回 24.8 / 25.2 秒に
	 * 届かず、起動の時の先読みが macOS の Dock までを数秒遅くする)
	 */
	{L"YDK_DSCBAND", L"1"},
	/* idle の群れの起こしと空回り見張りの上限 (起動の引数 ydk_pollclaim=1 と組。12-13〜14、todo の simcpu) */
	{L"YDK_IDLE_CLAIM", L"1"},
	{L"YDK_IDLE_SPINNERS", L"2"},
	/* img_scan の busy_lo..hi を使い、初回 64KB 確保と uproc_busy の VirtualQueryEx を省く (12-14。衝突時は -2 で従来の道にフォールバック) */
	{L"YDK_VAD_TRACK", L"1"},
};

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
static wchar_t *build_env(const struct cfg *c, const wchar_t *logdir, int print)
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
	if (c->fast)
		for (size_t i = 0; i < sizeof fast_env / sizeof fast_env[0]; i++)
			SETVAR(fast_env[i][0], fast_env[i][1], 1);
	if (c->perf)
		SETVAR(L"YDK_PERF", L"1", 0);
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
	wchar_t *env = build_env(&S.cfg, S.logdir, 0);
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
		  CreateProcessW(p->exe, p->cmd, NULL, NULL, TRUE, CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT, env, g_play, &si, &pi);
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

#if !defined(YDKMAC_CLI) && !defined(YDKMAC_CORE) /* ydkmac2.exe (YDKMAC_CORE) は画面を src/launcher/ui に持つ */
/* --- GUI --- */

static int g_rows_made;

static void cfg_to_dialog(HWND d, const struct cfg *c)
{
	wchar_t n[32];
	SetDlgItemTextW(d, IDC_IMAGE, c->image);
	CheckDlgButton(d, IDC_FAST, c->fast ? BST_CHECKED : BST_UNCHECKED);
	CheckDlgButton(d, IDC_GPU, c->gpu ? BST_CHECKED : BST_UNCHECKED);
	CheckDlgButton(d, IDC_CLIPBOARD, c->clipboard ? BST_CHECKED : BST_UNCHECKED);
	CheckDlgButton(d, IDC_PERF, c->perf ? BST_CHECKED : BST_UNCHECKED);
	CheckDlgButton(d, IDC_NORESTART, c->no_restart ? BST_CHECKED : BST_UNCHECKED);
	CheckDlgButton(d, IDC_REALAMFI, c->real_amfi ? BST_CHECKED : BST_UNCHECKED);
	CheckDlgButton(d, IDC_REALSBX, c->real_sbx ? BST_CHECKED : BST_UNCHECKED);
	swprintf(n, 32, L"%d", c->cpus);
	SetDlgItemTextW(d, IDC_CPUS, n);
	swprintf(n, 32, L"%d", c->mem);
	SetDlgItemTextW(d, IDC_MEM, n);
	CheckDlgButton(d, IDC_SHAREON, c->share_on ? BST_CHECKED : BST_UNCHECKED);
	SetDlgItemTextW(d, IDC_SHARE, c->share);
	SetDlgItemTextW(d, IDC_SHARENAME, c->share_name);
	CheckDlgButton(d, IDC_SHAREWRITE, c->share_write ? BST_CHECKED : BST_UNCHECKED);
	CheckDlgButton(d, IDC_DRIVESON, c->drives_on ? BST_CHECKED : BST_UNCHECKED);
	for (int i = 0; i < g_ndrv; i++) {
		wchar_t L = g_drv[i].letter, l = (wchar_t)towlower(L);
		int shown = !wcschr(c->drives_hide, L) && !wcschr(c->drives_hide, l);
		int write = wcschr(c->drives_write, L) || wcschr(c->drives_write, l);
		CheckDlgButton(d, IDC_DRV_SHOW + i, shown && g_drv[i].ntfs ? BST_CHECKED : BST_UNCHECKED);
		CheckDlgButton(d, IDC_DRV_WRITE + i, write && g_drv[i].ntfs ? BST_CHECKED : BST_UNCHECKED);
	}
	CheckDlgButton(d, IDC_SHARENET, c->share_net ? BST_CHECKED : BST_UNCHECKED);
}

static void cfg_from_dialog(HWND d, struct cfg *c)
{
	cfg_defaults(c);
	GetDlgItemTextW(d, IDC_IMAGE, c->image, MAX_PATH);
	c->fast = IsDlgButtonChecked(d, IDC_FAST) == BST_CHECKED;
	c->gpu = IsDlgButtonChecked(d, IDC_GPU) == BST_CHECKED;
	c->clipboard = IsDlgButtonChecked(d, IDC_CLIPBOARD) == BST_CHECKED;
	c->perf = IsDlgButtonChecked(d, IDC_PERF) == BST_CHECKED;
	c->no_restart = IsDlgButtonChecked(d, IDC_NORESTART) == BST_CHECKED;
	c->real_amfi = IsDlgButtonChecked(d, IDC_REALAMFI) == BST_CHECKED;
	c->real_sbx = IsDlgButtonChecked(d, IDC_REALSBX) == BST_CHECKED;
	c->cpus = (int)GetDlgItemInt(d, IDC_CPUS, NULL, FALSE);
	c->mem = (int)GetDlgItemInt(d, IDC_MEM, NULL, FALSE);
	c->share_on = IsDlgButtonChecked(d, IDC_SHAREON) == BST_CHECKED;
	GetDlgItemTextW(d, IDC_SHARE, c->share, MAX_PATH);
	GetDlgItemTextW(d, IDC_SHARENAME, c->share_name, 64);
	c->share_write = IsDlgButtonChecked(d, IDC_SHAREWRITE) == BST_CHECKED;
	c->drives_on = IsDlgButtonChecked(d, IDC_DRIVESON) == BST_CHECKED;
	size_t nh = 0, nw = 0;
	for (int i = 0; i < g_ndrv; i++) {
		if (!g_drv[i].ntfs)
			continue;
		int shown = IsDlgButtonChecked(d, IDC_DRV_SHOW + i) == BST_CHECKED;
		if (!shown && nh < 30)
			c->drives_hide[nh++] = g_drv[i].letter;
		if (shown && IsDlgButtonChecked(d, IDC_DRV_WRITE + i) == BST_CHECKED && nw < 30)
			c->drives_write[nw++] = g_drv[i].letter;
	}
	c->drives_hide[nh] = 0;
	c->drives_write[nw] = 0;
	c->share_net = IsDlgButtonChecked(d, IDC_SHARENET) == BST_CHECKED;
}

/* 選べない組み合わせを灰色に */
static void update_enables(HWND d)
{
	EnableWindow(GetDlgItem(d, IDC_REALSBX), IsDlgButtonChecked(d, IDC_REALAMFI) == BST_CHECKED);
	int sh = IsDlgButtonChecked(d, IDC_SHAREON) == BST_CHECKED;
	static const int share_ids[] = {IDC_SHARE, IDC_SHARE_BROWSE, IDC_SHARENAME, IDC_SHAREWRITE, IDC_SHARE_L, IDC_SHARENAME_L};
	for (size_t i = 0; i < sizeof share_ids / sizeof share_ids[0]; i++)
		EnableWindow(GetDlgItem(d, share_ids[i]), sh);
	int dr = IsDlgButtonChecked(d, IDC_DRIVESON) == BST_CHECKED;
	EnableWindow(GetDlgItem(d, IDC_DRIVENOTE), dr);
	for (int i = 0; i < g_ndrv; i++) {
		int ok = dr && g_drv[i].ntfs;
		EnableWindow(GetDlgItem(d, IDC_DRV_LABEL + i), dr);
		EnableWindow(GetDlgItem(d, IDC_DRV_SHOW + i), ok);
		EnableWindow(GetDlgItem(d, IDC_DRV_WRITE + i), ok && IsDlgButtonChecked(d, IDC_DRV_SHOW + i) == BST_CHECKED);
	}
	EnableWindow(GetDlgItem(d, IDC_SHARENET), sh || dr);
}

static RECT dlu_rect(HWND d, int x, int y, int w, int h)
{
	RECT r = {x, y, x + w, y + h};
	MapDialogRect(d, &r);
	return r;
}

/* ドライブの行を作り、その分だけドライブの枠と、その下の部品と、窓を下へ伸ばす */
static void make_drive_rows(HWND d)
{
	const int top = 169, rowh = 13;
	HFONT font = (HFONT)SendMessageW(d, WM_GETFONT, 0, 0);
	for (int i = 0; i < g_ndrv; i++) {
		struct drive *v = &g_drv[i];
		wchar_t text[160];
		wchar_t sz[32] = L"";
		if (v->size)
			swprintf(sz, 32, v->size >= (1ull << 40) ? L"、%.1f TB" : L"、%.0f GB",
				 v->size >= (1ull << 40) ? (double)v->size / (1ull << 40) : (double)v->size / (1ull << 30));
		swprintf(text, 160, L"%lc:  %ls  (%ls%ls%ls)", v->letter, v->label[0] ? v->label : L"名前なし", v->fs[0] ? v->fs : L"?", sz,
			 v->ntfs ? L"" : L"。NTFS でないので見せられない");
		RECT r = dlu_rect(d, 24, top + i * rowh, 182, 10);
		HWND c = CreateWindowExW(0, L"STATIC", text, WS_CHILD | WS_VISIBLE | SS_LEFTNOWORDWRAP | SS_ENDELLIPSIS, r.left, r.top,
					 r.right - r.left, r.bottom - r.top, d, (HMENU)(INT_PTR)(IDC_DRV_LABEL + i), NULL, NULL);
		SendMessageW(c, WM_SETFONT, (WPARAM)font, TRUE);
		r = dlu_rect(d, 212, top + i * rowh - 1, 46, 10);
		c = CreateWindowExW(0, L"BUTTON", L"見せる", WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_AUTOCHECKBOX, r.left, r.top,
				    r.right - r.left, r.bottom - r.top, d, (HMENU)(INT_PTR)(IDC_DRV_SHOW + i), NULL, NULL);
		SendMessageW(c, WM_SETFONT, (WPARAM)font, TRUE);
		r = dlu_rect(d, 262, top + i * rowh - 1, 50, 10);
		c = CreateWindowExW(0, L"BUTTON", L"書ける", WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_AUTOCHECKBOX, r.left, r.top,
				    r.right - r.left, r.bottom - r.top, d, (HMENU)(INT_PTR)(IDC_DRV_WRITE + i), NULL, NULL);
		SendMessageW(c, WM_SETFONT, (WPARAM)font, TRUE);
	}
	g_rows_made = g_ndrv;
	int delta_dlu = g_ndrv * rowh + 4;
	RECT dr = dlu_rect(d, 0, 0, 0, delta_dlu);
	int delta = dr.bottom;
	/* 枠を伸ばす */
	HWND grp = GetDlgItem(d, IDC_DRIVEGROUP);
	RECT gr;
	GetWindowRect(grp, &gr);
	MapWindowPoints(NULL, d, (POINT *)&gr, 2);
	SetWindowPos(grp, NULL, 0, 0, gr.right - gr.left, gr.bottom - gr.top + delta, SWP_NOMOVE | SWP_NOZORDER);
	/* 下の部品をずらす */
	static const int below[] = {IDC_SHARENET, IDC_START, IDC_SHUTDOWN, IDC_KILL, IDC_LOGS, IDC_STATUS, IDC_OUTPUT};
	for (size_t i = 0; i < sizeof below / sizeof below[0]; i++) {
		HWND c = GetDlgItem(d, below[i]);
		RECT r;
		GetWindowRect(c, &r);
		MapWindowPoints(NULL, d, (POINT *)&r, 2);
		SetWindowPos(c, NULL, r.left, r.top + delta, 0, 0, SWP_NOSIZE | SWP_NOZORDER);
	}
	RECT wr;
	GetWindowRect(d, &wr);
	SetWindowPos(d, NULL, 0, 0, wr.right - wr.left, wr.bottom - wr.top + delta, SWP_NOMOVE | SWP_NOZORDER);
}

static void refresh_output(HWND d)
{
	if (!S.log_dirty)
		return;
	S.log_dirty = 0;
	HWND e = GetDlgItem(d, IDC_OUTPUT);
	SetWindowTextW(e, S.log ? S.log : L"");
	int len = GetWindowTextLengthW(e);
	SendMessageW(e, EM_SETSEL, (WPARAM)len, (LPARAM)len);
	SendMessageW(e, EM_SCROLLCARET, 0, 0);
}

static void on_timer(HWND d)
{
	if (S.proc)
		session_poll(0);
	int running = guest_running();
	refresh_output(d);
	wchar_t s[640];
	const wchar_t *note = S.note[0] ? S.note : NULL;
	if (S.proc) {
		DWORD sec = (GetTickCount() - S.t_start) / 1000;
		if (S.shutdown_t0)
			swprintf(s, 640, L"システム終了を頼んだ。止まるのを待っている (%lu 秒)", (GetTickCount() - S.shutdown_t0) / 1000);
		else
			swprintf(s, 640, L"動いている (%d 回目、起動を押してから %lu 分 %02lu 秒)%ls%ls", S.n, sec / 60, sec % 60, note ? L"  " : L"",
				 note ? note : L"");
	} else if (running) {
		if (S.shutdown_t0)
			swprintf(s, 640, L"ほかから起こしたゲスト: システム終了を頼んだ (%lu 秒)", (GetTickCount() - S.shutdown_t0) / 1000);
		else
			swprintf(s, 640, L"ほかから起こしたゲストが動いている");
	} else if (S.last_exit >= 0) {
		swprintf(s, 640, L"終わった: 終了コード %lld (%ls)", S.last_exit, exit_meaning(S.last_exit));
	} else {
		swprintf(s, 640, L"止まっている");
	}
	SetDlgItemTextW(d, IDC_STATUS, s);
	int busy = S.proc != NULL || running;
	EnableWindow(GetDlgItem(d, IDC_START), !busy);
	EnableWindow(GetDlgItem(d, IDC_SHUTDOWN), running);
	EnableWindow(GetDlgItem(d, IDC_KILL), running);
}

static void browse_image(HWND d)
{
	wchar_t f[MAX_PATH];
	GetDlgItemTextW(d, IDC_IMAGE, f, MAX_PATH);
	OPENFILENAMEW of = {.lStructSize = sizeof of, .hwndOwner = d, .lpstrFilter = L"ディスクのイメージ (*.img)\0*.img\0すべて (*.*)\0*.*\0",
			    .lpstrFile = f, .nMaxFile = MAX_PATH, .Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR};
	if (GetOpenFileNameW(&of))
		SetDlgItemTextW(d, IDC_IMAGE, f);
}

static void browse_folder(HWND d)
{
	BROWSEINFOW bi = {.hwndOwner = d, .lpszTitle = L"ゲストに見せる Windows のフォルダ",
			  .ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE | BIF_USENEWUI};
	PIDLIST_ABSOLUTE pidl = SHBrowseForFolderW(&bi);
	if (!pidl)
		return;
	wchar_t p[MAX_PATH];
	if (SHGetPathFromIDListW(pidl, p)) {
		SetDlgItemTextW(d, IDC_SHARE, p);
		CheckDlgButton(d, IDC_SHAREON, BST_CHECKED);
		/* 名前が空なら、フォルダの名前を英数字だけにして入れる (/Volumes/<名前>) */
		wchar_t nm[64];
		GetDlgItemTextW(d, IDC_SHARENAME, nm, 64);
		if (!nm[0]) {
			const wchar_t *base = wcsrchr(p, L'\\');
			base = base ? base + 1 : p;
			size_t k = 0;
			for (; *base && k < 30; base++)
				if ((*base >= L'A' && *base <= L'Z') || (*base >= L'a' && *base <= L'z') || (*base >= L'0' && *base <= L'9'))
					nm[k++] = *base;
			nm[k] = 0;
			SetDlgItemTextW(d, IDC_SHARENAME, k ? nm : L"Host");
		}
		update_enables(d);
	}
	CoTaskMemFree(pidl);
}

static INT_PTR CALLBACK dlg_proc(HWND d, UINT msgid, WPARAM wp, LPARAM lp)
{
	(void)lp;
	switch (msgid) {
	case WM_INITDIALOG: {
		HICON ic = LoadIconW(NULL, IDI_APPLICATION);
		SendMessageW(d, WM_SETICON, ICON_BIG, (LPARAM)ic);
		SendMessageW(d, WM_SETICON, ICON_SMALL, (LPARAM)ic);
		enumerate_drives();
		make_drive_rows(d);
		struct cfg c;
		cfg_load(&c);
		cfg_to_dialog(d, &c);
		update_enables(d);
		SendDlgItemMessageW(d, IDC_OUTPUT, EM_SETLIMITTEXT, 0, 0);
		SetTimer(d, 1, 1000, NULL);
		on_timer(d);
		return TRUE;
	}
	case WM_TIMER:
		on_timer(d);
		return TRUE;
	case WM_COMMAND: {
		int id = LOWORD(wp);
		if ((id >= IDC_DRV_SHOW && id < IDC_DRV_SHOW + MAXDRV) || id == IDC_REALAMFI || id == IDC_SHAREON || id == IDC_DRIVESON) {
			update_enables(d);
			return TRUE;
		}
		switch (id) {
		case IDC_IMAGE_BROWSE:
			browse_image(d);
			return TRUE;
		case IDC_SHARE_BROWSE:
			browse_folder(d);
			return TRUE;
		case IDC_START: {
			struct cfg c;
			cfg_from_dialog(d, &c);
			cfg_save(&c);
			wchar_t err[512];
			if (session_start(&c, err, 512) < 0)
				MessageBoxW(d, err, L"起動できない", MB_OK | MB_ICONERROR);
			on_timer(d);
			return TRUE;
		}
		case IDC_SHUTDOWN:
			if (!request_shutdown())
				MessageBoxW(d, L"記録のフォルダの input.txt が見つからない", L"システム終了", MB_OK | MB_ICONWARNING);
			on_timer(d);
			return TRUE;
		case IDC_KILL:
			if (MessageBoxW(d,
					L"ゲストを強制終了します。保存していないものは失われ、ディスクのイメージが書きかけになることがあります。\n"
					L"先に「システム終了」を試してください。強制終了しますか？",
					L"強制終了", MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) == IDYES)
				force_stop();
			on_timer(d);
			return TRUE;
		case IDC_LOGS:
			open_logs();
			return TRUE;
		case IDCANCEL:
			PostMessageW(d, WM_CLOSE, 0, 0);
			return TRUE;
		}
		break;
	}
	case WM_CLOSE: {
		struct cfg c;
		cfg_from_dialog(d, &c);
		cfg_save(&c);
		if (S.proc &&
		    MessageBoxW(d,
				L"ゲストは動き続けますが、ランチャーを閉じると、macOS が再起動した時 (終了コード 12) に起こし直せず、"
				L"終わった時の記録も残りません。閉じますか？",
				L"yadokari-xnu ランチャー", MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2) != IDYES)
			return TRUE;
		KillTimer(d, 1);
		EndDialog(d, 0);
		return TRUE;
	}
	}
	return FALSE;
}

#endif /* !YDKMAC_CLI && !YDKMAC_CORE */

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
		} else if (!wcscmp(a, L"--fast"))
			c->fast = 1;
		else if (!wcscmp(a, L"--no-fast"))
			c->fast = 0;
		else if (!wcscmp(a, L"--gpu"))
			c->gpu = 1;
		else if (!wcscmp(a, L"--no-gpu"))
			c->gpu = 0;
		else if (!wcscmp(a, L"--clipboard"))
			c->clipboard = 1;
		else if (!wcscmp(a, L"--no-clipboard"))
			c->clipboard = 0;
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
	L"  --[no-]fast  --[no-]gpu  --[no-]real-amfi  --[no-]real-sandbox  --[no-]restart (--no-restart)  --[no-]clipboard\r\n"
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
	if (defaults)
		cfg_defaults(&c);
	else
		cfg_load(&c);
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
		free(build_env(&c, logdir, 1));
		msg(L"作業のフォルダ: %ls", g_play);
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
#elif !defined(YDKMAC_CORE)
int WINAPI wWinMain(HINSTANCE inst, HINSTANCE prev, PWSTR cmdline, int show)
{
	(void)prev, (void)cmdline, (void)show;
	int argc = 0;
	wchar_t **argv = CommandLineToArgvW(GetCommandLineW(), &argc);
	if (!find_root())
		return no_root(argc > 1);
	if (argc > 1)
		return run_cli(argc, argv);
	CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
	DialogBoxParamW(inst, MAKEINTRESOURCEW(IDD_MAIN), NULL, dlg_proc, 0);
	CoUninitialize();
	return 0;
}
#endif

#ifdef YDKMAC_CORE
/* --- 新しい画面 (src/launcher/ui/ydkmac2.cpp) から呼ぶ口。中身は上の関数をそのまま呼ぶ --- */

int ydkc_init(const wchar_t *ini_override)
{
	if (!find_root())
		return 0;
	if (ini_override && ini_override[0])
		wcopy(g_ini, MAX_PATH, ini_override);
	enumerate_drives();
	return 1;
}

const wchar_t *ydkc_root(void) { return g_root; }
const wchar_t *ydkc_play(void) { return g_play; }
const wchar_t *ydkc_ini(void) { return g_ini; }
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
