/*
 * arm64 のプログラムからのフォルダの列挙 (Raycast のアプリ探しが Entries: 0 のまま終わらない件)。libSystem と CoreFoundation に動的に結ぶ
 * arm64 のプログラム (build-dyn.sh が作る。SDK は要らない)。
 *  1. getattrlistbulk (Foundation の列挙の下の道)。名前、種類、ファイル番号を取り、件数と頭の数件を出す
 *  2. CoreFoundation の CFURLEnumerator (FileManager.enumerator の中身)。属性の鍵なしと、Raycast の使う鍵 (フォルダか、エイリアスか、リンクか) あり
 *   /apple/tfsenum <フォルダ>...
 */
typedef unsigned int u32;
typedef unsigned long long u64;
typedef unsigned short u16;
typedef const void *CFTypeRef, *CFURLRef, *CFArrayRef, *CFErrorRef, *CFStringRef, *CFAllocatorRef, *CFEnumRef;
extern int printf(const char *, ...);
extern int open(const char *, int, ...);
extern int close(int);
extern int *__error(void);
extern unsigned long strlen(const char *);
extern int getattrlistbulk(int, void *, void *, unsigned long, u64);
extern CFURLRef CFURLCreateFromFileSystemRepresentation(CFAllocatorRef, const unsigned char *, long, unsigned char);
extern CFEnumRef CFURLEnumeratorCreateForDirectoryURL(CFAllocatorRef, CFURLRef, unsigned long, CFArrayRef);
extern long CFURLEnumeratorGetNextURL(CFEnumRef, CFURLRef *, CFErrorRef *);
extern unsigned char CFURLGetFileSystemRepresentation(CFURLRef, unsigned char, unsigned char *, long);
extern CFArrayRef CFArrayCreate(CFAllocatorRef, const void **, long, const void *);
extern long CFErrorGetCode(CFErrorRef);
extern void CFRelease(CFTypeRef);
extern CFStringRef kCFURLIsDirectoryKey, kCFURLIsAliasFileKey, kCFURLIsSymbolicLinkKey, kCFURLIsPackageKey;
extern const char kCFTypeArrayCallBacks[];

struct attrlist { u16 bitmapcount, reserved; u32 commonattr, volattr, dirattr, fileattr, forkattr; };
#define ATTR_CMN_NAME 0x1
#define ATTR_CMN_OBJTYPE 0x8
#define ATTR_CMN_FILEID 0x2000000
#define ATTR_CMN_RETURNED_ATTRS 0x80000000u
#define O_RDONLY 0
#define O_DIRECTORY 0x100000

static void bulk(const char *dir) {
	int fd = open(dir, O_RDONLY | O_DIRECTORY);
	if (fd < 0) { printf("bulk %s: open 失敗 errno %d\n", dir, *__error()); return; }
	struct attrlist al = { 5, 0, ATTR_CMN_RETURNED_ATTRS | ATTR_CMN_NAME | ATTR_CMN_OBJTYPE | ATTR_CMN_FILEID, 0, 0, 0, 0 };
	static char buf[65536]; int total = 0, calls = 0;
	for (;;) {
		int n = getattrlistbulk(fd, &al, buf, sizeof buf, 0); calls++;
		if (n < 0) { printf("bulk %s: 誤り errno %d (%d 回目)\n", dir, *__error(), calls); break; }
		if (n == 0) break;
		char *p = buf;
		for (int i = 0; i < n; i++) {
			u32 len = *(u32 *)p; char *q = p + 4 + 20; // 長さ、返った属性の組 (5 個の u32)
			int noff = *(int *)q; const char *name = q + noff; u32 type = *(u32 *)(q + 8);
			if (total < 4) printf("  %s (種類 %u、%u バイト)\n", name, type, len);
			total++; p += len;
		}
	}
	printf("bulk %s: %d 件 (%d 回)\n", dir, total, calls);
	close(fd);
}

static void cfenum(const char *dir, int keys) {
	CFURLRef u = CFURLCreateFromFileSystemRepresentation(0, (const unsigned char *)dir, strlen(dir), 1);
	const void *k[] = { kCFURLIsDirectoryKey, kCFURLIsAliasFileKey, kCFURLIsSymbolicLinkKey, kCFURLIsPackageKey };
	CFArrayRef ka = keys ? CFArrayCreate(0, k, 4, kCFTypeArrayCallBacks) : 0;
	CFEnumRef e = CFURLEnumeratorCreateForDirectoryURL(0, u, 0, ka);
	if (!e) { printf("cfenum %s 鍵%s: 作れない\n", dir, keys ? "あり" : "なし"); return; }
	int ok = 0, err = 0; long r = 0;
	for (int i = 0; i < 100000; i++) {
		CFURLRef x = 0; CFErrorRef ce = 0; r = CFURLEnumeratorGetNextURL(e, &x, &ce);
		if (r == 1) { if (ok < 3) { unsigned char b[1024]; CFURLGetFileSystemRepresentation(x, 1, b, sizeof b); printf("  %s\n", b); } ok++; }
		else if (r == 3) { if (err < 3) printf("  誤り code %ld\n", ce ? CFErrorGetCode(ce) : -1L); err++; }
		else break;
	}
	printf("cfenum %s 鍵%s: %d 件、誤り %d、終わりの値 %ld\n", dir, keys ? "あり" : "なし", ok, err, r);
	CFRelease(e); if (ka) CFRelease(ka); CFRelease(u);
}

int main(int argc, char **argv) {
	for (int i = 1; i < argc; i++) { bulk(argv[i]); cfenum(argv[i], 0); cfenum(argv[i], 1); }
	printf("tfsenum done\n");
	return 0;
}
