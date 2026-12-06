// SPDX-License-Identifier: MIT
//
// ydkclip: yadokari-xnu のゲストのクリップボードの agent (ログインしたユーザーの LaunchAgent)。macOS の一般のペーストボードと
// ホスト (Windows) のクリップボードの間で、文字だけを行き来させる。ホストの側は arch 層の sysctl (src/xnu-arch/clip_ydk.c):
//   kern.ydk_clip_seq   ホストの中身が Windows の側で変わるたびに増える番号 (ゲストが置いた分では増えない)
//   kern.ydk_clip_text  読むとホストの今の文字、書くとホストのクリップボードに置く
// 0.3 秒ごとに、ペーストボードの changeCount とホストの番号を見る (process を起こさない。ydkproc では spawn が遅い)。
// 自分で置いた変化は跳ばす (行ったり来たりしない)。中身は記録に出さない。
// 組み方は build.sh (本物の Mac で。ad-hoc 署名)。入れ方は install.sh
#import <AppKit/AppKit.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>

#define CLIP_MAX (1024 * 1024)

static int64_t host_seq(void)
{
	int64_t s = -1;
	size_t l = sizeof s;
	if (sysctlbyname("kern.ydk_clip_seq", &s, &l, NULL, 0) != 0)
		return -1;
	return s;
}

static NSString *host_text(void)
{
	for (int i = 0; i < 3; i++) {
		size_t l = 0;
		if (sysctlbyname("kern.ydk_clip_text", NULL, &l, NULL, 0) != 0)
			return nil;
		l += 64; /* 間に少し伸びても入るように */
		char *b = malloc(l + 1);
		if (!b)
			return nil;
		size_t got = l;
		if (sysctlbyname("kern.ydk_clip_text", b, &got, NULL, 0) == 0) {
			b[got < l ? got : l] = 0;
			NSString *s = [NSString stringWithUTF8String:b];
			free(b);
			return s;
		}
		free(b);
		if (errno != ENOMEM)
			return nil;
	}
	return nil;
}

static void host_set(NSString *s)
{
	const char *u = s.UTF8String;
	if (!u)
		return;
	size_t n = strlen(u);
	if (n > CLIP_MAX)
		return;
	if (sysctlbyname("kern.ydk_clip_text", NULL, NULL, (void *)u, n) != 0)
		fprintf(stderr, "ydkclip: ホストに置けない (%s)\n", strerror(errno));
}

int main(void)
{
	@autoreleasepool {
		if (host_seq() < 0) {
			/* ホストの口が無い (--clipboard なしで起こした、または古い xnu.dylib)。launchd に起こし直させない (0 で終わる) */
			fprintf(stderr, "ydkclip: ホストのクリップボードの口 (kern.ydk_clip_seq) が無いので終わる\n");
			return 0;
		}
		NSPasteboard *pb = NSPasteboard.generalPasteboard;
		int64_t seen_seq = host_seq();
		NSInteger seen_cc = pb.changeCount;
		NSString *last = nil; /* 最後に行き来させた文字 (同じものを送り返さない) */
		/* 起動の時: ゲストのペーストボードに文字が無ければ、ホストの今の文字を置く (types を見るだけなら中身を読まない) */
		if (![pb.types containsObject:NSPasteboardTypeString]) {
			NSString *t = host_text();
			if (t.length) {
				[pb clearContents];
				[pb setString:t forType:NSPasteboardTypeString];
				seen_cc = pb.changeCount;
				last = t;
			}
		}
		fprintf(stderr, "ydkclip: 始めた (ホストの番号 %lld)\n", (long long)seen_seq);
		for (;;) {
			@autoreleasepool {
				NSInteger cc = pb.changeCount;
				if (cc != seen_cc) {
					seen_cc = cc;
					NSString *s = [pb stringForType:NSPasteboardTypeString];
					if (s.length && ![s isEqualToString:last]) {
						host_set(s);
						last = s;
					}
				}
				int64_t hs = host_seq();
				if (hs >= 0 && hs != seen_seq) {
					seen_seq = hs;
					NSString *t = host_text();
					if (t && ![t isEqualToString:last]) {
						[pb clearContents];
						[pb setString:t forType:NSPasteboardTypeString];
						seen_cc = pb.changeCount; /* 自分で置いた変化は跳ばす */
						last = t;
					}
				}
			}
			usleep(300 * 1000);
		}
	}
	return 0;
}
