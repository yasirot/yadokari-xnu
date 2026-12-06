/* yadokari-xnu: Darwin の struct dirent (64 ビットの inode。getdirentries64 が返す形) */
#define _DIRENT_HAVE_D_RECLEN
#define _DIRENT_HAVE_D_NAMLEN
#define _DIRENT_HAVE_D_TYPE

struct dirent {
	ino_t d_ino;
	unsigned long long d_seekoff;
	unsigned short d_reclen;
	unsigned short d_namlen;
	unsigned char d_type;
	char d_name[1024];
};
