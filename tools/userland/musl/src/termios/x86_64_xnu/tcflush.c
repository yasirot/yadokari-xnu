/* SPDX-License-Identifier: MIT */
/* yadokari-xnu: Darwin の TIOCFLUSH (FREAD = 1、FWRITE = 2。TCIFLUSH などと同じ値) */
#include <termios.h>
#include <sys/ioctl.h>
#include <errno.h>

int tcflush(int fd, int queue)
{
	if (queue < TCIFLUSH || queue > TCIOFLUSH) {
		errno = EINVAL;
		return -1;
	}
	int q = queue;
	return ioctl(fd, TIOCFLUSH, &q);
}
