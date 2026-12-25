/* SPDX-License-Identifier: MIT
 * dyld が答える共有キャッシュの場所 (lldb の SharedCacheInfo が NULL を受けると落ちる。2026-12-25) */
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <errno.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <mach/mach.h>
#include <mach-o/dyld_images.h>
const char *dyld_shared_cache_file_path(void);
const void *_dyld_get_shared_cache_range(size_t *);
ssize_t fsgetpath(char *, size_t, fsid_t *, uint64_t);
int main(void)
{
	size_t n = 0;
	const void *p = _dyld_get_shared_cache_range(&n);
	const char *f = dyld_shared_cache_file_path();
	printf("cachepath: 範囲 %p %zu、場所 %s\n", p, n, f ? f : "(NULL)");
	struct task_dyld_info ti;
	mach_msg_type_number_t c = TASK_DYLD_INFO_COUNT;
	task_info(mach_task_self(), TASK_DYLD_INFO, (task_info_t)&ti, &c);
	const struct dyld_all_image_infos *a = (const void *)ti.all_image_info_addr;
	printf("cachepath: all_image_infos 版 %u、FSID %#llx、FSObjID %#llx、base %#lx\n", a->version, a->sharedCacheFSID, a->sharedCacheFSObjID, a->sharedCacheBaseAddress);
	char b[1024] = "";
	fsid_t id;
	memcpy(&id, &a->sharedCacheFSID, 8);
	ssize_t r = fsgetpath(b, sizeof b, &id, a->sharedCacheFSObjID);
	printf("cachepath: fsgetpath %zd (%d) %s\n", r, r < 0 ? errno : 0, b);
	static const char *const d[] = {"/System/Library/dyld/dyld_shared_cache_arm64e", "/System/Volumes/Preboot/Cryptexes/OS/System/Library/dyld/dyld_shared_cache_arm64e", "/System/Cryptexes/OS/System/Library/dyld/dyld_shared_cache_arm64e"};
	for (int i = 0; i < 3; i++) {
		struct stat s;
		struct statfs sf;
		int e = stat(d[i], &s), g = statfs(d[i], &sf);
		printf("cachepath: %s stat %d dev %#x ino %llu、statfs %d %s fsid %#x:%#x\n", d[i], e ? errno : 0, e ? 0 : s.st_dev, e ? 0 : s.st_ino, g ? errno : 0, g ? "" : sf.f_fstypename, g ? 0 : sf.f_fsid.val[0], g ? 0 : sf.f_fsid.val[1]);
	}
	return f == NULL;
}
