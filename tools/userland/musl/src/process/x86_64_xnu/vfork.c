/* SPDX-License-Identifier: MIT */
/* yadokari-xnu: vfork は fork にする (Darwin の vfork の syscall も rdx で子を見分けるので、C からは呼べない) */
#include <unistd.h>

pid_t vfork(void)
{
	return _Fork();
}
