/* yadokari-xnu: Darwin の struct stat64 (bsd/sys/stat.h の __DARWIN_STRUCT_STAT64) と同じ形。stat64 / fstatat64 の
 * syscall にそのまま渡す */
struct stat {
	int st_dev;
	unsigned short st_mode;
	unsigned short st_nlink;
	ino_t st_ino;
	uid_t st_uid;
	gid_t st_gid;
	int st_rdev;
	struct timespec st_atim;
	struct timespec st_mtim;
	struct timespec st_ctim;
	struct timespec st_birthtim;
	off_t st_size;
	blkcnt_t st_blocks;
	int st_blksize;
	unsigned st_flags;
	unsigned st_gen;
	int st_lspare;
	long long st_qspare[2];
};
