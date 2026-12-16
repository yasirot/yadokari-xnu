/*
 * SPDX-License-Identifier: MIT
 *
 * e22: ydkd-xnu が書き換えたコードのページ (パッチ 0009) が、ファイルの読み書きから見えないか。HFS+ のディスク (/dev/disk0) の
 * 上で hello を走らせ、その前後の中身を元 (/apple/hello.x5a。hostfs に書き換えられないように 1 バイトずつ 0x5a と XOR したもの) と比べる。
 * 「NG」の行が、元と違う所の数
 */
typedef unsigned long size_t;
typedef long ssize_t;
typedef long off_t;
int snprintf(char *, size_t, const char *, ...);
size_t strlen(const char *);
int open(const char *, int, ...);
int close(int);
ssize_t read(int, void *, size_t);
ssize_t pread(int, void *, size_t, off_t);
ssize_t write(int, const void *, size_t);
ssize_t pwrite(int, const void *, size_t, off_t);
int fsync(int);
void sync(void);
int fcntl(int, int, ...);
void *mmap(void *, size_t, int, int, int, off_t);
int munmap(void *, size_t);
int fork(void);
int waitpid(int, int *, int);
int execve(const char *, char *const *, char *const *);
void _exit(int) __attribute__((noreturn));
int usleep(unsigned);
int mkdir(const char *, int);
int unlink(const char *);
int mount(const char *, const char *, int, void *);
int unmount(const char *, int);
int *__error(void);
static char ln[400];
#define OUT(...) (snprintf(ln, sizeof ln, __VA_ARGS__), (void)write(1, ln, strlen(ln)))
#define MAXF (1 << 20)
static unsigned char orig[MAXF], got[MAXF];
static long osz;
static int ng, ok;

struct hfs_args {
	const char *fspec;
	unsigned uid, gid;
	unsigned short mask;
	unsigned enc;
	int tz[2];
	int flags, tb, jf, jd;
};
static void mnt(void)
{
	struct hfs_args a = {"/dev/disk0", 0, 0, 0755, 0, {0, 0}, 0, 0, 0, 0};
	if (mount("hfs", "/mnt", 0, &a) != 0) {
		OUT("e22: mount できない errno %d\n", *__error());
		_exit(1);
	}
}
/* 外して付け直す: ページキャッシュを捨て、ディスクの中身だけにする */
static void remnt(void)
{
	sync();
	int r = -1;
	for (int i = 0; i < 50 && (r = unmount("/mnt", 0)) != 0; i++)
		usleep(100000);
	if (r) {
		OUT("e22: unmount できない errno %d\n", *__error());
		_exit(1);
	}
	mnt();
}
static void res(const char *name, long bad, long first)
{
	if (bad)
		ng++, OUT("e22: NG %s: 違うバイト %ld (初めは +%#lx)\n", name, bad, first);
	else
		ok++, OUT("e22: OK %s\n", name);
}
static void cmp(const char *name, const unsigned char *p, long n)
{
	long bad = n == osz ? 0 : 1000000, first = -1;
	for (long i = 0; i < n && i < osz; i++)
		if (p[i] != orig[i] && (bad++, first < 0))
			first = i;
	res(name, bad, first);
}
static void put(const char *path, const unsigned char *p, int sy)
{
	int f = open(path, 0x601, 0755);
	if (f < 0 || write(f, p, (size_t)osz) != osz) {
		OUT("e22: %s を書けない errno %d\n", path, *__error());
		_exit(1);
	}
	if (sy)
		fsync(f);
	close(f);
}
static long get(const char *path, int nocache, long step)
{
	for (long i = 0; i < osz; i++)
		got[i] = 0xee;
	int f = open(path, 0);
	if (f < 0)
		return -1;
	if (nocache)
		fcntl(f, 48, 1);
	long o = 0, r;
	while ((r = pread(f, got + o, (size_t)(step < MAXF - o ? step : MAXF - o), o)) > 0)
		o += r;
	close(f);
	return o;
}
static int start(const char *path, const char *arg)
{
	int p = fork();
	if (p == 0) {
		char *av[] = {(char *)path, (char *)arg, 0}, *ev[] = {0};
		execve(path, av, ev);
		_exit(99);
	}
	return p;
}
static void fin(const char *name, int p)
{
	int st = 0;
	waitpid(p, &st, 0);
	if (st == 42 << 8)
		ok++, OUT("e22: OK %s: 42 で終わった\n", name);
	else
		ng++, OUT("e22: NG %s: 終わり方 %#x\n", name, st);
}
static void mapcmp(const char *name, const char *path)
{
	int f = open(path, 0);
	unsigned char *m = mmap(0, (size_t)osz, 1, 2, f, 0);
	if ((long)m == -1) {
		OUT("e22: mmap できない errno %d\n", *__error());
		return;
	}
	long bad = 0;
	for (long i = 0; i < osz; i++)
		bad += m[i] != orig[i];
	OUT("e22: 参考 %s: 違うバイト %ld\n", name, bad);
	munmap(m, (size_t)osz);
	close(f);
}
int main(void)
{
	int f = open("/apple/hello.x5a", 0);
	osz = read(f, orig, MAXF);
	close(f);
	for (long i = 0; i < osz; i++)
		orig[i] ^= 0x5a;
	for (int i = 0; i < 100 && (f = open("/dev/disk0", 0)) < 0; i++)
		usleep(100000);
	close(f);
	mkdir("/mnt", 0755);
	mnt();
	OUT("e22: 始め (hello %ld バイト)\n", osz);

	put("/mnt/a", orig, 1);
	remnt();
	cmp("a 実行の前の read", got, get("/mnt/a", 0, MAXF));
	fin("a 1 回目の実行", start("/mnt/a", 0));
	cmp("a 実行の後の read", got, get("/mnt/a", 0, MAXF));
	cmp("a 実行の後の read (977 バイトずつ)", got, get("/mnt/a", 0, 977));
	cmp("a 実行の後の read (F_NOCACHE)", got, get("/mnt/a", 1, MAXF));
	mapcmp("a 実行の後の mmap", "/mnt/a");
	fin("a 読んだ後の実行", start("/mnt/a", 0));

	long n = get("/mnt/a", 0, MAXF);
	put("/mnt/copy", got, 1);
	(void)n;
	int p = start("/mnt/a", "30000");
	long worst = 0, rounds = 0;
	for (; rounds < 200; rounds++) {
		long bad = 0;
		get("/mnt/a", 0, 3001);
		for (long i = 0; i < osz; i++)
			bad += got[i] != orig[i];
		if (bad > worst)
			worst = bad;
	}
	res("a 走っている間の read 200 回", worst, 0);
	fin("a 読まれながらの実行", p);
	remnt();
	cmp("a 付け直した後の read", got, get("/mnt/a", 0, MAXF));
	cmp("copy 写したもの", got, get("/mnt/copy", 0, MAXF));
	fin("copy の実行", start("/mnt/copy", 0));

	/* 書いてすぐ (まだディスクに書き出していない時に) 実行する */
	put("/mnt/b", orig, 0);
	fin("b 書いてすぐの実行", start("/mnt/b", 0));
	remnt();
	cmp("b ディスクに残った中身", got, get("/mnt/b", 0, MAXF));
	fin("b 付け直した後の実行", start("/mnt/b", 0));

	/* 実行した後に、どのページも先頭の 1 バイトだけを同じ値で書き直す */
	put("/mnt/c", orig, 1);
	remnt();
	fin("c 実行", start("/mnt/c", 0));
	f = open("/mnt/c", 2);
	for (long o = 0; o < osz; o += 4096)
		if (pwrite(f, orig + o, 1, o) != 1)
			OUT("e22: pwrite できない errno %d\n", *__error());
	close(f);
	cmp("c 一部を書いた後の read", got, get("/mnt/c", 0, MAXF));
	fin("c 一部を書いた後の実行", start("/mnt/c", 0));
	remnt();
	cmp("c ディスクに残った中身", got, get("/mnt/c", 0, MAXF));
	fin("c 付け直した後の実行", start("/mnt/c", 0));
	/* 開いたまま (閉じると書き出される) 実行し、その後に書き出す */
	f = open("/mnt/d", 0x602, 0755);
	(void)write(f, orig, (size_t)osz);
	fin("d 閉じずに実行", start("/mnt/d", 0));
	fsync(f);
	close(f);
	remnt();
	cmp("d ディスクに残った中身", got, get("/mnt/d", 0, MAXF));

	/* MAP_SHARED で書いたものを、書き出す前に実行する (リンカーの形) */
	f = open("/mnt/e", 0x602, 0755);
	(void)pwrite(f, "", 1, osz - 1);
	unsigned char *m = mmap(0, (size_t)osz, 3, 1, f, 0);
	if ((long)m != -1) {
		for (long i = 0; i < osz; i++)
			m[i] = orig[i];
		munmap(m, (size_t)osz);
		close(f);
		fin("e mmap で書いてすぐの実行", start("/mnt/e", 0));
		remnt();
		cmp("e ディスクに残った中身", got, get("/mnt/e", 0, MAXF));
	}

	/*
	 * 控えの取り違え: 実行して捨てたファイルのページが、ディスクから読む別のファイルに回った時に、その中身が変わらないか。別のファイルは、
	 * 書き換えた後のページ (実行の後に mmap で見える) を並べたもの。古い控えがあれば、ちょうど同じバイトなので「元に戻して」しまう
	 */
	static unsigned char pat[MAXF];
	put("/mnt/x", orig, 1);
	remnt();
	fin("x 実行", start("/mnt/x", 0));
	f = open("/mnt/x", 0);
	m = mmap(0, (size_t)osz, 1, 2, f, 0);
	long np = 0, bad = 0;
	for (long o = 0; o + 4096 <= osz; o += 4096) {
		int d = 0;
		for (int i = 0; i < 4096; i++)
			d += m[o + i] != orig[o + i];
		for (int i = 0; d && i < 4096; i++)
			pat[np * 4096 + i] = m[o + i];
		np += d != 0;
	}
	munmap(m, (size_t)osz);
	close(f);
	OUT("e22: 書き換えのあるページ %ld\n", np);
	for (long k = np; np && k < MAXF / 4096; k++)
		for (int i = 0; i < 4096; i++)
			pat[k * 4096 + i] = pat[(k % np) * 4096 + i];
	unlink("/mnt/x");
	f = open("/mnt/y", 0x602, 0644);
	for (int j = 0; j < 16; j++)
		(void)write(f, pat, MAXF);
	close(f);
	for (int k = 0; np && k < 40; k++) {
		char nm[32];
		for (int j = 0; j < 12; j++) {
			snprintf(nm, sizeof nm, "/mnt/x%d", j);
			put(nm, orig, 1);
		}
		remnt();
		for (int j = 0; j < 12; j++) {
			snprintf(nm, sizeof nm, "/mnt/x%d", j);
			int st = 0;
			waitpid(start(nm, 0), &st, 0);
			bad += st != 42 << 8 ? 1000000 : 0;
		}
		for (int j = 0; j < 12; j++) {
			snprintf(nm, sizeof nm, "/mnt/x%d", j);
			unlink(nm);
		}
		f = open("/mnt/y", 0);
		for (int j = 0; j < 16; j++) {
			if (read(f, got, MAXF) != MAXF)
				bad += 1000000;
			for (long i = 0; i < MAXF; i++)
				bad += got[i] != pat[i];
		}
		close(f);
	}
	res("x 控えの取り違え (40 回)", np ? bad : 1, 0);
	unmount("/mnt", 0);
	OUT("e22: 終わり OK %d / NG %d\n", ok, ng);
	return 0;
}
