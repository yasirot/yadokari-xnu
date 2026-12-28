// SPDX-License-Identifier: MIT
/*
 * iOS の Security / libmis にアプリの署名を確かめさせ、OSStatus と CFError の中身をそのまま出す
 * (installd は 0xe8008001 にまとめてしまうので、元の値を見るため)。
 *   sigprobe APP [APP...]
 */
int printf(const char *, ...);
int setvbuf(void *, char *, int, unsigned long);
extern void *__stdoutp;
unsigned long strlen(const char *);
void *dlopen(const char *, int);
void *dlsym(void *, const char *);
char *dlerror(void);
typedef const void *cf;

static void *cfl, *sec, *mis;
#define F(l, r, n, ...) r (*n)(__VA_ARGS__) = (r (*)(__VA_ARGS__))dlsym(l, #n)

static void
show(const char *t, cf o)
{
	F(cfl, cf, CFCopyDescription, cf);
	F(cfl, unsigned char, CFStringGetCString, cf, char *, long, unsigned);
	static char b[6000];
	cf d = o ? CFCopyDescription(o) : 0;
	if (d && CFStringGetCString(d, b, sizeof(b), 0x08000100)) {
		printf("    %s: %s\n", t, b);
	}
}

int
main(int c, char **v)
{
	setvbuf(__stdoutp, 0, 2, 0);
	cfl = dlopen("/System/Library/Frameworks/CoreFoundation.framework/CoreFoundation", 2);
	sec = dlopen("/System/Library/Frameworks/Security.framework/Security", 2);
	if (!cfl || !sec) {
		printf("dlopen: %s\n", dlerror());
		return 2;
	}
	mis = dlopen("/usr/lib/libmis.dylib", 2);
	F(cfl, cf, CFURLCreateFromFileSystemRepresentation, cf, const char *, long, unsigned char);
	F(cfl, cf, CFErrorCopyUserInfo, cf);
	F(sec, int, SecStaticCodeCreateWithPath, cf, unsigned, cf *);
	F(sec, int, SecStaticCodeCheckValidityWithErrors, cf, unsigned, cf, cf *);
	F(sec, int, SecCodeCopySigningInformation, cf, unsigned, cf *);
	/* libmis の渡す形 (0x12401 など) と、どの段で落ちるかを分けるための形 */
	static const unsigned flags[] = { 0x6, 0x4, 0x2, 0x0, 0x12001, 0x12401, 0x10407 };
	for (int i = 1; i < c; i++) {
		cf url = CFURLCreateFromFileSystemRepresentation(0, v[i], (long)strlen(v[i]), 1), code = 0;
		int r = SecStaticCodeCreateWithPath(url, 0, &code);
		printf("== %s create %d\n", v[i], r);
		if (r) {
			continue;
		}
		for (unsigned k = 0; k < sizeof(flags) / sizeof(flags[0]); k++) {
			cf e = 0, one = 0;
			SecStaticCodeCreateWithPath(url, 0, &one);
			r = SecStaticCodeCheckValidityWithErrors(one, flags[k], 0, &e);
			printf("  validity flags %#x -> %d\n", flags[k], r);
			if (e) {
				show("error", e);
				show("info", CFErrorCopyUserInfo(e));
			}
		}
		cf info = 0;
		r = SecCodeCopySigningInformation(code, 2, &info);
		printf("  signing info -> %d\n", r);
		if (mis) {
			F(mis, int, MISValidateSignatureAndCopyInfo, cf, cf, cf *);
			F(cfl, cf, CFURLCopyFileSystemPath, cf, long);
			F(cfl, cf, CFDictionaryCreate, cf, cf *, cf *, long, cf, cf);
			cf *key = dlsym(mis, "kMISValidationOptionAllowAdHocSigning"), *yes = dlsym(cfl, "kCFBooleanTrue");
			cf out = 0, path = CFURLCopyFileSystemPath(url, 0);
			printf("  MIS (no options) -> %#x\n", MISValidateSignatureAndCopyInfo(path, 0, &out));
			if (key && yes) {
				cf o = CFDictionaryCreate(0, key, yes, 1, dlsym(cfl, "kCFTypeDictionaryKeyCallBacks"), dlsym(cfl, "kCFTypeDictionaryValueCallBacks"));
				printf("  MIS (ad-hoc allowed) -> %#x\n", MISValidateSignatureAndCopyInfo(path, o, &out));
				/* installd の MICodeSigningVerifier (verifyTrustCachePresence) と同じ指定。AMFI の user client を使う */
				cf *k1 = dlsym(mis, "kMISValidationOptionValidateSignatureOnly"), *k2 = dlsym(mis, "kMISValidationOptionTrustCacheOnly");
				printf("  keys %d %d\n", k1 != 0, k2 != 0);
				if (k1 && k2) {
					cf ks[3] = { *key, *k1, *k2 }, vs[3] = { *yes, *yes, *yes };
					o = CFDictionaryCreate(0, ks, vs, 3, dlsym(cfl, "kCFTypeDictionaryKeyCallBacks"), dlsym(cfl, "kCFTypeDictionaryValueCallBacks"));
					printf("  MIS (like installd, trust cache only) -> %#x\n", MISValidateSignatureAndCopyInfo(path, o, &out));
				}
			}
		}
	}
	return 0;
}
