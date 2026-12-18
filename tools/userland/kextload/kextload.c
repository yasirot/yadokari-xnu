/*
 * SPDX-License-Identifier: MIT
 *
 * kextload: kext をカーネルに読み込む。yadokari-xnu の自前の道具。
 *
 * macOS 15 の kextload は kmutil と kernelmanagerd に頼み、kernel collection を作り直す。yadokari-xnu には KC が
 * 無いので、KC より前の macOS と同じく、kext を mkext2 (libkern/libkern/mkext.h) にまとめて kext_request で直接
 * カーネルに渡す。カーネルの kxld がリンクして start する (パッチ 0008)。root (host_priv の口) が要る。
 *
 *   kextload <X.kext>            読み込んで start する (IOKit の personality も入れる)
 *   kextload -v <X.kext>         カーネルの記録 (kextlog) を出す
 *
 * X.kext は Contents/Info.plist と Contents/MacOS/<CFBundleExecutable> (yadokari-xnu の tools/wsl/mkkext.sh で作る
 * MH_OBJECT の kext か、Apple の MH_KEXT_BUNDLE)。macOS の SDK は使わない (kextls と同じく .tbd でリンクする)
 */
#include <stdint.h>
#include <stddef.h>

/* libSystem */
int printf(const char *fmt, ...);
int snprintf(char *buf, size_t n, const char *fmt, ...);
int strcmp(const char *a, const char *b);
size_t strlen(const char *s);
char *strstr(const char *h, const char *n);
void *memcpy(void *d, const void *s, size_t n);
void *memset(void *d, int c, size_t n);
void *malloc(size_t n);
void free(void *p);
int open(const char *path, int flags, ...);
long read(int fd, void *buf, size_t n);
long lseek(int fd, long off, int whence);
int close(int fd);

/* Mach */
typedef unsigned int mach_port_t;
typedef int kern_return_t;
typedef uint64_t vm_address_t;
typedef uint64_t vm_size_t;
typedef vm_address_t vm_offset_t;
typedef uint32_t mach_msg_type_number_t;
extern mach_port_t mach_task_self_;
mach_port_t mach_host_self(void);
kern_return_t kext_request(mach_port_t host_priv, uint32_t user_log_flags, vm_offset_t request_data,
    mach_msg_type_number_t request_dataCnt, vm_offset_t *response_data, mach_msg_type_number_t *response_dataCnt,
    vm_offset_t *log_data, mach_msg_type_number_t *log_dataCnt, kern_return_t *op_result);
kern_return_t vm_deallocate(mach_port_t task, vm_address_t addr, vm_size_t size);
int sysctlbyname(const char *name, void *oldp, size_t *oldlenp, void *newp, size_t newlen);

#define MKEXT_MAGIC 0x4D4B5854 /* 'MKXT' */
#define MKEXT_SIGN 0x4D4F5358  /* 'MOSX' */
#define MKEXT_VERS_2 0x02002001
#define CPU_TYPE_X86_64 0x01000007
#define CPU_SUBTYPE_X86_64_ALL 3

static char *read_file(const char *path, size_t *len)
{
	int fd = open(path, 0);
	if (fd < 0)
		return NULL;
	long n = lseek(fd, 0, 2);
	lseek(fd, 0, 0);
	char *b = n >= 0 ? malloc((size_t)n + 1) : NULL;
	if (b && read(fd, b, (size_t)n) != n) {
		free(b);
		b = NULL;
	}
	close(fd);
	if (b) {
		b[n] = 0;
		*len = (size_t)n;
	}
	return b;
}

/* Info.plist の <dict> の中身 (先頭の <dict> の次から、最後の </dict> の前まで) */
static int dict_body(const char *pl, const char **s, size_t *n)
{
	const char *a = strstr(pl, "<dict>");
	if (!a)
		return -1;
	a += 6;
	const char *e = NULL;
	for (const char *p = a; (p = strstr(p, "</dict>")); p += 7)
		e = p;
	if (!e || e < a)
		return -1;
	*s = a;
	*n = (size_t)(e - a);
	return 0;
}

static int string_value(const char *pl, const char *key, char *out, size_t outlen)
{
	char k[128];
	snprintf(k, sizeof k, "<key>%s</key>", key);
	const char *p = strstr(pl, k);
	if (!p || !(p = strstr(p, "<string>")))
		return -1;
	p += 8;
	const char *e = strstr(p, "</string>");
	if (!e || (size_t)(e - p) >= outlen)
		return -1;
	memcpy(out, p, (size_t)(e - p));
	out[e - p] = 0;
	return 0;
}

static uint32_t be32(uint32_t v)
{
	return (v >> 24) | ((v >> 8) & 0xff00) | ((v << 8) & 0xff0000) | (v << 24);
}

static uint32_t adler32(const uint8_t *p, size_t n)
{
	uint32_t a = 1, b = 0;
	for (size_t i = 0; i < n; i++) {
		a = (a + p[i]) % 65521;
		b = (b + a) % 65521;
	}
	return (b << 16) | a;
}

/* -u: 外す (Unload の頼み。mkext ではなく XML の plist をそのまま渡す)。IOKit のサービスも終わらせる */
static int unload(const char *id, int verbose)
{
	char x[1024];
	int n = snprintf(x, sizeof x,
	    "<dict><key>Kext Request Predicate</key><string>Unload</string>"
	    "<key>Kext Request Arguments</key><dict><key>CFBundleIdentifier</key><string>%s</string>"
	    "<key>Terminate IOServices</key><true/></dict></dict>", id);
	if (n <= 0 || (size_t)n >= sizeof x)
		return 2;
	vm_offset_t resp = 0, log = 0;
	mach_msg_type_number_t resplen = 0, loglen = 0;
	kern_return_t op = 0;
	kern_return_t kr = kext_request(mach_host_self(), verbose ? 0xff2u : 0, (vm_offset_t)(uintptr_t)x, (uint32_t)n + 1, &resp,
	    &resplen, &log, &loglen, &op);
	if (log && loglen) {
		if (verbose)
			printf("%.*s\n", (int)loglen, (const char *)(uintptr_t)log);
		vm_deallocate(mach_task_self_, log, loglen);
	}
	if (resp && resplen)
		vm_deallocate(mach_task_self_, resp, resplen);
	if (kr == 0 && op == (kern_return_t)0xdc008009) {
		/*
		 * kOSKextReturnUnsupported: Unload は kernelmanagerd が要る (yadokari-xnu では無い扱い)。arm64 の kext なら
		 * arch 層の口 kern.ydk_a64k_unload で外す (src/xnu-arch/a64k_sysctl_ydk.c。ydk_a64=1 の時だけある)
		 */
		if (sysctlbyname("kern.ydk_a64k_unload", NULL, NULL, (void *)id, strlen(id) + 1) == 0) {
			printf("kextload: %s を外した (kern.ydk_a64k_unload)\n", id);
			return 0;
		}
	}
	if (kr != 0 || op != 0) {
		printf("kextload: %s を外せなかった (kext_request 0x%x、結果 0x%x)\n", id, kr, op);
		return 1;
	}
	printf("kextload: %s を外した\n", id);
	return 0;
}

int main(int argc, char **argv)
{
	int verbose = 0, ai = 1;
	if (argc > 1 && !strcmp(argv[1], "-v")) {
		verbose = 1;
		ai = 2;
	}
	if (argc == ai + 2 && !strcmp(argv[ai], "-u"))
		return unload(argv[ai + 1], verbose);
	if (argc != ai + 1) {
		printf("使い方: kextload [-v] <X.kext> | kextload [-v] -u <bundle id>\n");
		return 2;
	}
	const char *kext = argv[ai];
	char path[1024], id[256], exe[256];
	size_t plen = 0, elen = 0;
	snprintf(path, sizeof path, "%s/Contents/Info.plist", kext);
	char *pl = read_file(path, &plen);
	if (!pl) {
		printf("kextload: %s を読めない\n", path);
		return 1;
	}
	if (string_value(pl, "CFBundleIdentifier", id, sizeof id) < 0) {
		printf("kextload: Info.plist に CFBundleIdentifier が無い\n");
		return 1;
	}
	char *ex = NULL;
	if (string_value(pl, "CFBundleExecutable", exe, sizeof exe) == 0) {
		snprintf(path, sizeof path, "%s/Contents/MacOS/%s", kext, exe);
		ex = read_file(path, &elen);
		if (!ex) {
			printf("kextload: %s を読めない\n", path);
			return 1;
		}
	}
	const char *body;
	size_t blen;
	if (dict_body(pl, &body, &blen) < 0) {
		printf("kextload: Info.plist の形が違う\n");
		return 1;
	}
	/*
	 * mkext2: ヘッダ (MKEXT_HEADER_CORE の 8 語 + plist の位置と大きさの 3 語 = 44 バイト。数はビッグエンディアン)、
	 * 実行ファイル (mkext2_file_entry: 圧縮した大きさ 0 = 圧縮しない、元の大きさ、中身)、XML の plist (0 で終わる)
	 */
	size_t exoff = 44, exsz = ex ? 8 + elen : 0;
	size_t ploff = (exoff + exsz + 7) & ~(size_t)7;
	size_t cap = ploff + blen + 4096 + 2 * strlen(kext);
	uint8_t *m = malloc(cap);
	memset(m, 0, cap);
	if (ex) {
		uint32_t fs = be32((uint32_t)elen);
		memcpy(m + exoff + 4, &fs, 4);
		memcpy(m + exoff + 8, ex, elen);
	}
	char *x = (char *)m + ploff;
	size_t xl = 0, room = cap - ploff;
	xl += (size_t)snprintf(x + xl, room - xl,
	    "<dict><key>Kext Request Predicate</key><string>Load</string>"
	    "<key>Kext Request Arguments</key><dict><key>CFBundleIdentifier</key><string>%s</string>"
	    "<key>Start Exclude Level</key><integer size=\"8\">0x0</integer>"
	    "<key>Start Matching Exclude Level</key><integer size=\"8\">0x0</integer></dict>"
	    "<key>_MKEXTInfoDictionaries</key><array><dict>", id);
	memcpy(x + xl, body, blen);
	xl += blen;
	xl += (size_t)snprintf(x + xl, room - xl, "<key>_MKEXTBundlePath</key><string>%s</string>", kext);
	if (ex)
		xl += (size_t)snprintf(x + xl, room - xl, "<key>_MKEXTExecutable</key><integer size=\"32\">0x%zx</integer>",
		    exoff);
	xl += (size_t)snprintf(x + xl, room - xl, "</dict></array></dict>");
	x[xl++] = 0;
	uint32_t total = (uint32_t)(ploff + xl);
	uint32_t h[11] = {be32(MKEXT_MAGIC), be32(MKEXT_SIGN), be32(total), 0, be32(MKEXT_VERS_2), be32(1),
	    be32(CPU_TYPE_X86_64), be32(CPU_SUBTYPE_X86_64_ALL), be32((uint32_t)ploff), 0, be32((uint32_t)xl)};
	memcpy(m, h, sizeof h);
	/* adler32 は version の欄 (16 バイト目) から終わりまで (OSKext::readMkext2Archive と同じ) */
	uint32_t ck = be32(adler32(m + 16, total - 16));
	memcpy(m + 12, &ck, 4);

	/* root のタスクの mach_host_self() は host_priv の口 (XNU の set_security_token) */
	mach_port_t priv = mach_host_self();
	vm_offset_t resp = 0, log = 0;
	mach_msg_type_number_t resplen = 0, loglen = 0;
	kern_return_t op = 0;
	kern_return_t kr = kext_request(priv, verbose ? 0xff2u : 0, (vm_offset_t)(uintptr_t)m, total, &resp, &resplen, &log,
	    &loglen, &op);
	if (log && loglen) {
		if (verbose)
			printf("%.*s\n", (int)loglen, (const char *)(uintptr_t)log);
		vm_deallocate(mach_task_self_, log, loglen);
	}
	if (resp && resplen)
		vm_deallocate(mach_task_self_, resp, resplen);
	if (kr != 0 || op != 0) {
		printf("kextload: %s を読み込めなかった (kext_request 0x%x、結果 0x%x)\n", id, kr, op);
		return 1;
	}
	printf("kextload: %s を読み込んだ\n", id);
	return 0;
}
