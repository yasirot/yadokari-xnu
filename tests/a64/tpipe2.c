/*
 * macOS 27 の pipe2 (148) と dup3 (149) (パッチ 0065)。26 のカーネルの表には無く、27.3 の curl が SIGSYS で落ちていた。
 * 27 の libSystem の関数を通す (27.3 のユーザーランドで走らせる)。sbx27.ps1 の環境でも、dyn.ps1 に 27.3 のキャッシュを渡した環境でもよい
 */
int printf(const char *, ...);
int pipe2(int *, int);
int dup3(int, int, int);
int fcntl(int, int, ...);
int close(int);
int fork(void);
int waitpid(int, int *, int);
void _exit(int);
long read(int, void *, unsigned long);
long write(int, const void *, unsigned long);
int *__error(void);
#define O_NONBLOCK 4
#define O_APPEND 8
#define O_CLOEXEC 0x1000000
#define O_CLOFORK 0x8000000
static int bad;
static void
check(const char *w, int ok, long v)
{
	bad += !ok;
	printf("tpipe2: %s %s (%ld)\n", ok ? "ok" : "NG", w, v);
}
/* fork した子から fd が見えるか */
static int
inchild(int fd)
{
	int st = 0, k = fork();
	if (k == 0)
		_exit(fcntl(fd, 1) >= 0);
	waitpid(k, &st, 0);
	return st >> 8 & 0xff;
}
int
main(void)
{
	int a[2] = { -1, -1 }, b[2] = { -1, -1 }, c[2] = { -1, -1 };
	char x[4] = "";
	int r = pipe2(a, 0);
	check("pipe2 旗なし", r == 0 && a[0] >= 0 && a[1] > a[0], r ? *__error() : a[1]);
	check("  読み書き", write(a[1], "abc", 3) == 3 && read(a[0], x, 3) == 3 && x[2] == 'c', x[2]);
	check("  CLOEXEC は付かない", fcntl(a[0], 1) == 0 && fcntl(a[1], 1) == 0, fcntl(a[0], 1));
	check("  子から見える", inchild(a[0]) == 1, 0);
	r = pipe2(b, O_CLOEXEC | O_NONBLOCK);
	check("pipe2 CLOEXEC と NONBLOCK", r == 0, r ? *__error() : b[1]);
	check("  両方に CLOEXEC", (fcntl(b[0], 1) & 1) && (fcntl(b[1], 1) & 1), fcntl(b[0], 1));
	check("  両方に NONBLOCK", (fcntl(b[0], 3) & 4) && (fcntl(b[1], 3) & 4), fcntl(b[0], 3));
	r = (int)read(b[0], x, 1);
	check("  空の読みは EAGAIN", r == -1 && *__error() == 35, *__error());
	r = pipe2(c, O_CLOFORK);
	check("pipe2 CLOFORK", r == 0 && inchild(c[0]) == 0 && inchild(c[1]) == 0, r);
	r = pipe2(c, O_APPEND);
	check("pipe2 知らない旗は EINVAL", r == -1 && *__error() == 22, *__error());
	r = dup3(a[0], 50, O_CLOEXEC);
	check("dup3 CLOEXEC", r == 50 && (fcntl(50, 1) & 1), r);
	check("  元には付かない", fcntl(a[0], 1) == 0, fcntl(a[0], 1));
	check("  中身は同じパイプ", write(a[1], "z", 1) == 1 && read(50, x, 1) == 1 && x[0] == 'z', x[0]);
	r = dup3(a[1], 50, 0);
	check("dup3 開いている番号の上に", r == 50 && fcntl(50, 1) == 0 && write(50, "q", 1) == 1 && read(a[0], x, 1) == 1 && x[0] == 'q', r);
	r = dup3(a[0], a[0], 0);
	check("dup3 同じ番号は EINVAL", r == -1 && *__error() == 22, *__error());
	r = dup3(99, 51, 0);
	check("dup3 開いていない元は EBADF", r == -1 && *__error() == 9, *__error());
	printf("tpipe2: 外れ %d\n", bad);
	return bad;
}