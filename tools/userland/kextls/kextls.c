/*
 * SPDX-License-Identifier: MIT
 *
 * kextls: カーネルに読み込まれている kext を並べる (macOS の kextstat と同じ形)。yadokari-xnu の自前の道具。
 *
 * macOS 15 の kextstat は kmutil showloaded を起動するだけで、kmutil は NVRAM を要る (ここには無い)。kextls は
 * IOKit.framework の OSKextCopyLoadedKextInfo (カーネルへの kext_request の "Get Loaded Kext Info") を直接呼ぶ。
 * macOS の SDK は使わない: 要る関数の宣言をここに書き、tools/userland/kextls の .tbd (書き出しの一覧) でリンクする。
 * 共有キャッシュの IOKit / CoreFoundation / libSystem を使う、ふつうの macOS のバイナリになる。
 *
 *   kextls            すべて (kextstat と同じ列)
 *   kextls -l         名前と版だけ
 *   kextls -k         カーネルに名前と版と番号だけを頼む
 *   kextls -K a,b     名前と版と番号に、情報 a、b を足して頼む
 *   kextls <名前>...  名前 (CFBundleIdentifier) を指定する
 */
#include <stdint.h>
#include <stddef.h>

/* libSystem */
int printf(const char *fmt, ...);
int strcmp(const char *a, const char *b);
void *malloc(size_t n);
void free(void *p);
void qsort(void *base, size_t n, size_t size, int (*cmp)(const void *, const void *));

/* CoreFoundation (必要なものだけ) */
typedef const void *CFTypeRef;
typedef const struct __CFString *CFStringRef;
typedef const struct __CFDictionary *CFDictionaryRef;
typedef const struct __CFArray *CFArrayRef;
typedef const struct __CFNumber *CFNumberRef;
typedef const struct __CFData *CFDataRef;
typedef const struct __CFAllocator *CFAllocatorRef;
typedef long CFIndex;
typedef unsigned long CFTypeID;
typedef unsigned char Boolean;
typedef uint32_t CFStringEncoding;
#define kCFStringEncodingUTF8 0x08000100
#define kCFNumberSInt64Type 4

CFIndex CFDictionaryGetCount(CFDictionaryRef d);
void CFDictionaryGetKeysAndValues(CFDictionaryRef d, const void **keys, const void **values);
const void *CFDictionaryGetValue(CFDictionaryRef d, const void *key);
CFStringRef CFStringCreateWithCString(CFAllocatorRef a, const char *s, CFStringEncoding e);
Boolean CFStringGetCString(CFStringRef s, char *buf, CFIndex size, CFStringEncoding e);
Boolean CFNumberGetValue(CFNumberRef n, int type, void *out);
CFIndex CFArrayGetCount(CFArrayRef a);
const void *CFArrayGetValueAtIndex(CFArrayRef a, CFIndex i);
CFArrayRef CFArrayCreate(CFAllocatorRef a, const void **values, CFIndex n, const void *callbacks);
CFTypeID CFGetTypeID(CFTypeRef t);
CFTypeID CFStringGetTypeID(void);
CFTypeID CFNumberGetTypeID(void);
CFTypeID CFDataGetTypeID(void);
CFTypeID CFArrayGetTypeID(void);
CFIndex CFDataGetLength(CFDataRef d);
const uint8_t *CFDataGetBytePtr(CFDataRef d);
void CFRelease(CFTypeRef t);
extern const void *kCFTypeArrayCallBacks;

/* IOKit */
CFDictionaryRef OSKextCopyLoadedKextInfo(CFArrayRef kextIdentifiers, CFArrayRef infoKeys);

static CFStringRef S(const char *s)
{
	return CFStringCreateWithCString(NULL, s, kCFStringEncodingUTF8);
}

static int64_t num(CFDictionaryRef d, const char *key, int64_t dflt)
{
	CFStringRef k = S(key);
	CFTypeRef v = CFDictionaryGetValue(d, k);
	CFRelease(k);
	int64_t x = dflt;
	if (v && CFGetTypeID(v) == CFNumberGetTypeID())
		CFNumberGetValue((CFNumberRef)v, kCFNumberSInt64Type, &x);
	return x;
}

static const char *str(CFDictionaryRef d, const char *key, char *buf, CFIndex len)
{
	CFStringRef k = S(key);
	CFTypeRef v = CFDictionaryGetValue(d, k);
	CFRelease(k);
	buf[0] = 0;
	if (v && CFGetTypeID(v) == CFStringGetTypeID())
		CFStringGetCString((CFStringRef)v, buf, len, kCFStringEncodingUTF8);
	return buf;
}

struct row {
	int64_t tag;
	CFDictionaryRef info;
};

static int by_tag(const void *a, const void *b)
{
	int64_t x = ((const struct row *)a)->tag, y = ((const struct row *)b)->tag;
	return x < y ? -1 : x > y;
}

int main(int argc, char **argv)
{
	int brief = 0, first = 1, fewkeys = 0;
	const char *keylist = NULL;
	for (; argc > first && argv[first][0] == '-'; first++) {
		if (!strcmp(argv[first], "-l"))
			brief = 1;
		else if (!strcmp(argv[first], "-k"))
			fewkeys = 1; /* 名前と版と番号だけを頼む (大きな情報を返せない時の切り分け) */
		else if (!strcmp(argv[first], "-K") && argc > first + 1)
			keylist = argv[++first]; /* 頼む情報の名前をカンマで区切って (名前と版と番号に足す) */
	}
	CFArrayRef ids = NULL;
	if (argc > first) {
		const void **v = malloc(sizeof(void *) * (size_t)(argc - first));
		for (int i = first; i < argc; i++)
			v[i - first] = S(argv[i]);
		ids = CFArrayCreate(NULL, v, argc - first, &kCFTypeArrayCallBacks);
	}
	CFArrayRef keys0 = NULL;
	if (fewkeys || keylist) {
		const void *k[32] = {S("CFBundleIdentifier"), S("CFBundleVersion"), S("OSBundleLoadTag")};
		int nk = 3;
		char buf[512];
		if (keylist) {
			int j = 0;
			for (const char *p = keylist;; p++) {
				if (*p == ',' || !*p) {
					buf[j] = 0;
					if (j && nk < 32)
						k[nk++] = S(buf);
					j = 0;
					if (!*p)
						break;
				} else if (j < 511) {
					buf[j++] = *p;
				}
			}
		}
		keys0 = CFArrayCreate(NULL, k, nk, &kCFTypeArrayCallBacks);
	}
	CFDictionaryRef all = OSKextCopyLoadedKextInfo(ids, keys0);
	if (!all) {
		printf("kextls: カーネルから kext の一覧を取れない (OSKextCopyLoadedKextInfo)\n");
		return 1;
	}
	CFIndex n = CFDictionaryGetCount(all);
	const void **keys = malloc(sizeof(void *) * (size_t)(n ? n : 1));
	const void **vals = malloc(sizeof(void *) * (size_t)(n ? n : 1));
	struct row *rows = malloc(sizeof(struct row) * (size_t)(n ? n : 1));
	CFDictionaryGetKeysAndValues(all, keys, vals);
	for (CFIndex i = 0; i < n; i++) {
		rows[i].info = (CFDictionaryRef)vals[i];
		rows[i].tag = num(rows[i].info, "OSBundleLoadTag", 1 << 30);
	}
	qsort(rows, (size_t)n, sizeof *rows, by_tag);
	if (!brief)
		printf("Index Refs Address            Size       Wired      Name (Version) UUID <Linked Against>\n");
	for (CFIndex i = 0; i < n; i++) {
		CFDictionaryRef d = rows[i].info;
		char name[256], ver[64], uuid[64] = "";
		str(d, "CFBundleIdentifier", name, sizeof name);
		str(d, "CFBundleVersion", ver, sizeof ver);
		if (brief) {
			printf("%s (%s)\n", name, ver);
			continue;
		}
		CFStringRef uk = S("OSBundleUUID");
		CFTypeRef u = CFDictionaryGetValue(d, uk);
		CFRelease(uk);
		if (u && CFGetTypeID(u) == CFDataGetTypeID() && CFDataGetLength((CFDataRef)u) == 16) {
			const uint8_t *b = CFDataGetBytePtr((CFDataRef)u);
			char *o = uuid;
			for (int k = 0; k < 16; k++) {
				static const char hx[] = "0123456789ABCDEF";
				if (k == 4 || k == 6 || k == 8 || k == 10)
					*o++ = '-';
				*o++ = hx[b[k] >> 4];
				*o++ = hx[b[k] & 15];
			}
			*o = 0;
		}
		printf("%5lld %4lld 0x%-16llx 0x%-8llx 0x%-8llx %s (%s) %s", (long long)rows[i].tag,
		       (long long)num(d, "OSBundleRetainCount", 0), (unsigned long long)num(d, "OSBundleLoadAddress", 0),
		       (unsigned long long)num(d, "OSBundleLoadSize", 0), (unsigned long long)num(d, "OSBundleWiredSize", 0),
		       name, ver, uuid);
		CFStringRef dk = S("OSBundleDependencies");
		CFTypeRef deps = CFDictionaryGetValue(d, dk);
		CFRelease(dk);
		if (deps && CFGetTypeID(deps) == CFArrayGetTypeID()) {
			printf(" <");
			CFIndex m = CFArrayGetCount((CFArrayRef)deps);
			for (CFIndex k = 0; k < m; k++) {
				CFTypeRef t = CFArrayGetValueAtIndex((CFArrayRef)deps, k);
				int64_t x = 0;
				if (CFGetTypeID(t) == CFNumberGetTypeID())
					CFNumberGetValue((CFNumberRef)t, kCFNumberSInt64Type, &x);
				printf(k ? " %lld" : "%lld", (long long)x);
			}
			printf(">");
		}
		printf("\n");
	}
	CFRelease(all);
	return 0;
}
