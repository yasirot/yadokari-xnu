#pragma once
/* Apple の copyfile.h の代わり。installfile が使う fcopyfile(..., COPYFILE_DATA) だけ (中身の写し) */
#include <errno.h>
#include <stdint.h>
#include <unistd.h>
typedef void *copyfile_state_t;
typedef uint32_t copyfile_flags_t;
#define COPYFILE_ACL (1 << 0)
#define COPYFILE_STAT (1 << 1)
#define COPYFILE_XATTR (1 << 2)
#define COPYFILE_DATA (1 << 3)
#define COPYFILE_SECURITY (COPYFILE_STAT | COPYFILE_ACL)
#define COPYFILE_METADATA (COPYFILE_SECURITY | COPYFILE_XATTR)
#define COPYFILE_ALL (COPYFILE_METADATA | COPYFILE_DATA)

static inline int fcopyfile(int from, int to, copyfile_state_t state, copyfile_flags_t flags)
{
	char buf[1 << 16];
	(void)state;
	if (flags & ~COPYFILE_DATA) {
		errno = ENOTSUP;
		return -1;
	}
	for (;;) {
		ssize_t n = read(from, buf, sizeof buf);
		if (n == 0)
			return 0;
		if (n < 0) {
			if (errno == EINTR)
				continue;
			return -1;
		}
		for (ssize_t off = 0; off < n;) {
			ssize_t w = write(to, buf + off, (size_t)(n - off));
			if (w < 0) {
				if (errno == EINTR)
					continue;
				return -1;
			}
			off += w;
		}
	}
}
