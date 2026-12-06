/* yadokari-xnu: Darwin の値 (bsd/sys/fcntl.h)。open / fcntl にそのまま渡す */
#define O_CREAT       0x00000200
#define O_EXCL        0x00000800
#define O_NOCTTY      0x00020000
#define O_TRUNC       0x00000400
#define O_APPEND      0x00000008
#define O_NONBLOCK    0x00000004
#define O_DSYNC       0x00400000
#define O_SYNC        0x00000080
#define O_RSYNC       O_SYNC
#define O_DIRECTORY   0x00100000
#define O_NOFOLLOW    0x00000100
#define O_CLOEXEC     0x01000000

#define O_ASYNC       0x00000040
#define O_DIRECT      0
#define O_LARGEFILE   0
#define O_NOATIME     0
#define O_PATH        0
#define O_TMPFILE     0
#define O_NDELAY      O_NONBLOCK

#define F_DUPFD  0
#define F_GETFD  1
#define F_SETFD  2
#define F_GETFL  3
#define F_SETFL  4
#define F_GETOWN 5
#define F_SETOWN 6
#define F_GETLK  7
#define F_SETLK  8
#define F_SETLKW 9

#define F_SETSIG 0x7fff0001
#define F_GETSIG 0x7fff0002
#define F_SETOWN_EX 0x7fff0003
#define F_GETOWN_EX 0x7fff0004
#define F_GETOWNER_UIDS 0x7fff0005
#define F_GETPATH 50
