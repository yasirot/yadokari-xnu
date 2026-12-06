/* SPDX-License-Identifier: MIT */
/* yadokari-xnu: struct termios は Darwin の形 (bits/termios.h)。TIOCGETA */
#include <termios.h>
#include <sys/ioctl.h>

int tcgetattr(int fd, struct termios *tio)
{
	if (ioctl(fd, TIOCGETA, tio))
		return -1;
	return 0;
}
