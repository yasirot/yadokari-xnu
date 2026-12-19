/*
 * SPDX-License-Identifier: MIT
 *
 * 呼び出しをまたいでフラグを受け渡す所を通す (internal/design/arm64.md の「呼び出しと戻りの所のフラグ」)。共有キャッシュのライブラリには、コンパイラが
 * 括り出したスタックの見張りの見比べ (cmp で終わって ret し、呼び元が戻った後に b.ne で読む) が多い (CoreFoundation、libdispatch など)。
 * それを使う関数を何度も呼び、答えを確かめる。確かめの版 (-DA64_FLAGCHECK) の変換器で走らせると、フラグの扱いの誤りが「NG フラグの毒を読んだ」で出る
 */
typedef unsigned long long u64;
typedef const void *CFTypeRef, *CFStringRef, *CFAllocatorRef, *CFArrayRef;
typedef void *CFMutableStringRef, *CFMutableArrayRef;
typedef u64 dispatch_time_t;
typedef struct {
	long loc, len;
} CFRange;
extern int printf(const char *, ...);
extern CFMutableStringRef CFStringCreateMutable(CFAllocatorRef, long);
extern void CFStringAppendCString(CFMutableStringRef, const char *, unsigned);
extern void CFStringAppend(CFMutableStringRef, CFStringRef);
extern CFStringRef CFStringCreateWithCString(CFAllocatorRef, const char *, unsigned);
extern long CFStringGetLength(CFStringRef);
extern CFMutableArrayRef CFArrayCreateMutable(CFAllocatorRef, long, const void *);
extern void CFArrayAppendValue(CFMutableArrayRef, const void *);
extern unsigned char CFArrayContainsValue(CFArrayRef, CFRange, const void *);
extern long CFArrayGetCount(CFArrayRef);
extern void CFRelease(CFTypeRef);
extern const char kCFTypeArrayCallBacks[];
extern dispatch_time_t dispatch_time(dispatch_time_t, long long);
extern dispatch_time_t dispatch_walltime(const void *, long long);
int main(void)
{
	int bad = 0;
	CFMutableStringRef s = CFStringCreateMutable(0, 0);
	CFStringRef part = CFStringCreateWithCString(0, "abc\xc3\xa9", 0x08000100);
	for (int k = 0; k < 2000; k++) {
		CFStringAppendCString(s, "xy", 0x08000100);
		CFStringAppend(s, part);
	}
	if (CFStringGetLength(s) != 2000 * 6)
		printf("NG 長さ %ld\n", CFStringGetLength(s)), bad++;
	CFMutableArrayRef a = CFArrayCreateMutable(0, 0, kCFTypeArrayCallBacks);
	CFStringRef items[64];
	for (int k = 0; k < 64; k++) {
		char b[8] = {'i', (char)('A' + k % 26), (char)('a' + k / 26), 0};
		items[k] = CFStringCreateWithCString(0, b, 0x08000100);
		if (k % 2 == 0)
			CFArrayAppendValue(a, items[k]);
	}
	long hit = 0;
	for (int r = 0; r < 200; r++)
		for (int k = 0; k < 64; k++)
			hit += CFArrayContainsValue(a, (CFRange){0, CFArrayGetCount(a)}, items[k]);
	if (hit != 200 * 32)
		printf("NG 見つけた数 %ld\n", hit), bad++;
	u64 prev = 0, mono = 0;
	for (int k = 0; k < 20000; k++) {
		dispatch_time_t t = dispatch_time(0, (long long)k * 1000);
		dispatch_time_t w = dispatch_walltime(0, (long long)k);
		mono += t >= prev;
		prev = t;
		(void)w;
	}
	if (mono != 20000)
		printf("NG dispatch_time が戻った %llu\n", 20000 - mono), bad++;
	printf("tflag: %s\n", bad ? "NG" : "OK");
	return bad;
}
