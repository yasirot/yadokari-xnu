/*
 * SPDX-License-Identifier: MIT
 *
 * 起動時の kext (bootkext.h)。本物の Intel Mac の boot.efi と同じく、kext ごとに Info.plist (0 で終わる)、実行ファイル、
 * バンドルの置き場所を物理メモリに置き、それらを指す _BooterKextFileInfo を前に付ける。
 *
 * --kextdir=DIR の下の X.kext が、ゲストの /System/Library/Extensions/<DIR からの相対パス> の kext になる
 * (System.kext/PlugIns/BSDKernel.kext など)。Info.plist は Contents/Info.plist か直下の Info.plist、実行ファイルは
 * CFBundleExecutable の名前で Contents/MacOS/ の下か直下。実行ファイルが無い kext (KPI の仮の kext など) も渡す
 */
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "bootkext.h"
#include "../xnu-arch/include/ydk_xnu/host.h"
#include "../xnu-arch/include/ydk_xnu/window.h"

struct bkext {
	char *guest;            /* ゲストのバンドルの置き場所 */
	char *plist;            /* Info.plist の中身 (0 で終わる) */
	size_t plist_len;       /* 0 を含む */
	char *exec;             /* 実行ファイルの中身 (無ければ NULL) */
	size_t exec_len;
	uint8_t uuid[16];       /* 実行ファイルの LC_UUID (無ければ 0。例外の報告で kext の名前を引く) */
};

static struct bkext *kexts;
static unsigned nkexts, capkexts;

unsigned bootkext_count(void)
{
	return nkexts;
}

static char *read_file(const char *path, size_t *len, int nul)
{
	FILE *f = fopen(path, "rb");
	if (!f)
		return NULL;
	fseek(f, 0, SEEK_END);
	long n = ftell(f);
	fseek(f, 0, SEEK_SET);
	if (n < 0) {
		fclose(f);
		return NULL;
	}
	char *b = malloc((size_t)n + 1);
	if (b && fread(b, 1, (size_t)n, f) != (size_t)n) {
		free(b);
		b = NULL;
	}
	fclose(f);
	if (!b)
		return NULL;
	b[n] = 0;
	*len = (size_t)n + (nul ? 1 : 0);
	return b;
}

static int is_file(const char *path)
{
	DWORD a = GetFileAttributesA(path);
	return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}

/* Info.plist の CFBundleExecutable の値 (無ければ 0) */
static int plist_exec_name(const char *plist, char *out, size_t outlen)
{
	const char *k = strstr(plist, "<key>CFBundleExecutable</key>");
	if (!k)
		return 0;
	const char *s = strstr(k, "<string>");
	if (!s)
		return 0;
	s += 8;
	const char *e = strstr(s, "</string>");
	if (!e || (size_t)(e - s) >= outlen || e == s)
		return 0;
	memcpy(out, s, (size_t)(e - s));
	out[e - s] = 0;
	return 1;
}

static uint32_t be32(const uint8_t *p)
{
	return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

/*
 * 実行ファイルが fat (KDK の Apple の kext は x86_64 と arm64e の 2 つ入り) なら、x86_64 の部分だけにする。本物の Mac でも
 * boot.efi が kext を渡す前に自分の CPU の部分を取り出す (XNU の kxld は fat を読まない)。ディスクのファイルは
 * 変えず、読み込んだメモリの写しだけを切り詰める。fat でなければ何もしない。x86_64 が無ければ -1
 */
static int thin_x86_64(char **exec, size_t *len)
{
	const uint8_t *b = (const uint8_t *)*exec;
	if (*len < 8)
		return 0;
	uint32_t magic = be32(b);
	if (magic != 0xcafebabe && magic != 0xcafebabf)
		return 0;
	int is64 = magic == 0xcafebabf;
	uint32_t n = be32(b + 4);
	size_t esz = is64 ? 32 : 20;
	for (uint32_t i = 0; i < n && 8 + (size_t)(i + 1) * esz <= *len; i++) {
		const uint8_t *a = b + 8 + i * esz;
		if (be32(a) != 0x01000007)   /* CPU_TYPE_X86_64 */
			continue;
		uint64_t off = is64 ? ((uint64_t)be32(a + 8) << 32 | be32(a + 12)) : be32(a + 8);
		uint64_t sz = is64 ? ((uint64_t)be32(a + 16) << 32 | be32(a + 20)) : be32(a + 12);
		if (off > *len || sz > *len - off)
			return -1;
		memmove(*exec, *exec + off, (size_t)sz);
		*len = (size_t)sz;
		return 0;
	}
	return -1;
}

/* 64 ビットの Mach-O (b、len バイト) の LC_UUID を uuid に写す。見つかれば 1 */
static int macho_uuid(const uint8_t *b, size_t len, uint8_t uuid[16])
{
	uint32_t magic, ncmds, sizeofcmds;
	if (len < 32)
		return 0;
	memcpy(&magic, b, 4);
	memcpy(&ncmds, b + 16, 4);
	memcpy(&sizeofcmds, b + 20, 4);
	if (magic != 0xfeedfacf || sizeofcmds > len - 32)
		return 0;
	size_t off = 32;
	for (uint32_t i = 0; i < ncmds && off + 8 <= 32 + (size_t)sizeofcmds; i++) {
		uint32_t cmd, cmdsize;
		memcpy(&cmd, b + off, 4);
		memcpy(&cmdsize, b + off + 4, 4);
		if (cmdsize < 8)
			return 0;
		if (cmd == 0x1b /* LC_UUID */ && cmdsize >= 24 && off + 24 <= len) {
			memcpy(uuid, b + off + 8, 16);
			return 1;
		}
		off += cmdsize;
	}
	return 0;
}

int bootkext_uuid_find(const uint8_t *hdr, size_t len, const char **path)
{
	uint8_t u[16];
	static const uint8_t zero[16];
	if (!macho_uuid(hdr, len, u) || !memcmp(u, zero, 16))
		return 0;
	for (unsigned i = 0; i < nkexts; i++)
		if (!memcmp(kexts[i].uuid, u, 16)) {
			*path = kexts[i].guest;
			return 1;
		}
	*path = NULL;
	return 1;
}

static int add_kext(const char *guest, const char *win, char *err, size_t errlen)
{
	char p[MAX_PATH * 2], contents[MAX_PATH * 2];
	snprintf(contents, sizeof contents, "%s\\Contents", win);
	int flat = 0;
	snprintf(p, sizeof p, "%s\\Info.plist", contents);
	if (!is_file(p)) {
		snprintf(p, sizeof p, "%s\\Info.plist", win);
		flat = 1;
		if (!is_file(p)) {
			snprintf(err, errlen, "kext に Info.plist が無い: %s", win);
			return -1;
		}
	}
	struct bkext k = {0};
	k.plist = read_file(p, &k.plist_len, 1);
	if (!k.plist) {
		snprintf(err, errlen, "Info.plist を読めない: %s", p);
		return -1;
	}
	char name[256];
	if (plist_exec_name(k.plist, name, sizeof name)) {
		if (flat)
			snprintf(p, sizeof p, "%s\\%s", win, name);
		else
			snprintf(p, sizeof p, "%s\\MacOS\\%s", contents, name);
		if (is_file(p)) {
			k.exec = read_file(p, &k.exec_len, 0);
			if (!k.exec) {
				snprintf(err, errlen, "kext の実行ファイルを読めない: %s", p);
				return -1;
			}
			if (thin_x86_64(&k.exec, &k.exec_len) < 0) {
				snprintf(err, errlen, "kext の fat の実行ファイルに x86_64 が無い: %s", p);
				return -1;
			}
		}
	}
	if (k.exec)
		macho_uuid((const uint8_t *)k.exec, k.exec_len, k.uuid);
	k.guest = _strdup(guest);
	if (nkexts == capkexts) {
		capkexts = capkexts ? capkexts * 2 : 32;
		kexts = realloc(kexts, sizeof *kexts * capkexts);
	}
	kexts[nkexts++] = k;
	return 0;
}

/* win の下を歩き、X.kext を見つけたら足し、その中 (PlugIns) も歩く */
static int walk(const char *guest, const char *win, char *err, size_t errlen)
{
	char pat[MAX_PATH * 2];
	snprintf(pat, sizeof pat, "%s\\*", win);
	WIN32_FIND_DATAA fd;
	HANDLE fh = FindFirstFileA(pat, &fd);
	if (fh == INVALID_HANDLE_VALUE) {
		snprintf(err, errlen, "kext のディレクトリを読めない: %s", win);
		return -1;
	}
	int r = 0;
	do {
		if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || !strcmp(fd.cFileName, ".") ||
		    !strcmp(fd.cFileName, ".."))
			continue;
		char g[MAX_PATH * 2], w[MAX_PATH * 2];
		snprintf(g, sizeof g, "%s/%s", guest, fd.cFileName);
		snprintf(w, sizeof w, "%s\\%s", win, fd.cFileName);
		size_t nl = strlen(fd.cFileName);
		if (nl > 5 && !_stricmp(fd.cFileName + nl - 5, ".kext"))
			r = add_kext(g, w, err, errlen);
		if (r == 0)
			r = walk(g, w, err, errlen);
	} while (r == 0 && FindNextFileA(fh, &fd));
	FindClose(fh);
	return r;
}

int bootkext_add_dir(const char *dir, char *err, size_t errlen)
{
	char w[MAX_PATH * 2];
	snprintf(w, sizeof w, "%s", dir);
	for (char *p = w; *p; p++)
		if (*p == '/')
			*p = '\\';
	size_t wl = strlen(w);
	while (wl > 0 && w[wl - 1] == '\\')
		w[--wl] = 0;
	unsigned before = nkexts;
	if (walk("/System/Library/Extensions", w, err, errlen) < 0)
		return -1;
	return (int)(nkexts - before);
}

static size_t al8(size_t n)
{
	return (n + 7) & ~(size_t)7;
}

int bootkext_place(uint64_t top, uint64_t *pa, uint64_t *size, char *err, size_t errlen)
{
	*pa = *size = 0;
	if (!nkexts)
		return 0;
	size_t total = al8(sizeof(struct ydk_bootkext_pack) + sizeof(((struct ydk_bootkext_pack *)0)->ent[0]) * nkexts);
	for (unsigned i = 0; i < nkexts; i++)
		total += al8(sizeof(struct ydk_booter_kext_info)) + al8(kexts[i].plist_len) + al8(kexts[i].exec_len) +
			 al8(strlen(kexts[i].guest) + 1);
	uint64_t sz = ((uint64_t)total + 0xfff) & ~0xfffull;
	if (sz > top / 4) {
		snprintf(err, errlen, "起動時の kext が大きすぎる (%llu バイト)", (unsigned long long)total);
		return -1;
	}
	uint64_t base = (top - sz) & ~0xfffull;
	if (base + sz > 0x100000000ull) { /* 終わり (含まない) がちょうど 4GB は収まる (boot_args の 32 ビットの欄) */
		snprintf(err, errlen, "起動時の kext の物理番地が 4GB を超える (--mem を小さく)");
		return -1;
	}
	uint8_t *mem = (uint8_t *)(uintptr_t)(YDK_PHYSMAP_BASE + base);
	memset(mem, 0, (size_t)sz);
	struct ydk_bootkext_pack *pk = (struct ydk_bootkext_pack *)mem;
	pk->magic = YDK_BOOTKEXT_MAGIC;
	pk->count = nkexts;
	size_t off = al8(sizeof *pk + sizeof pk->ent[0] * nkexts);
	for (unsigned i = 0; i < nkexts; i++) {
		struct bkext *k = &kexts[i];
		size_t start = off;
		struct ydk_booter_kext_info *bi = (struct ydk_booter_kext_info *)(mem + off);
		off += al8(sizeof *bi);
		memcpy(mem + off, k->plist, k->plist_len);
		bi->info_pa = (uint32_t)(base + off);
		bi->info_len = (uint32_t)k->plist_len;
		off += al8(k->plist_len);
		if (k->exec) {
			memcpy(mem + off, k->exec, k->exec_len);
			bi->exec_pa = (uint32_t)(base + off);
			bi->exec_len = (uint32_t)k->exec_len;
			off += al8(k->exec_len);
		}
		size_t gl = strlen(k->guest) + 1;
		memcpy(mem + off, k->guest, gl);
		bi->path_pa = (uint32_t)(base + off);
		bi->path_len = (uint32_t)gl;
		off += al8(gl);
		pk->ent[i].pa = (uint32_t)(base + start);
		pk->ent[i].len = (uint32_t)(off - start);
	}
	*pa = base;
	*size = sz;
	return 0;
}
