/*
 * 本物の Quarantine.kext が入って働いているか (libquarantine の口で。sbx27.ps1 の環境)。27.3 の起動で、Quarantine が読み込めておらず、
 * cfprefsd が qtn_proc_apply_to_self の失敗で終わり続けた。同じ呼び方を試す
 *   1. 印の無いファイルは「印が無い」と答える  2. 自分に印を付けると成功し、読み戻せる  3. その後に作ったファイルに com.apple.quarantine が付く
 */
int printf(const char *, ...);
int open(const char *, int, ...);
int close(int);
int unlink(const char *);
long write(int, const void *, unsigned long);
long getxattr(const char *, const char *, void *, unsigned long, unsigned, int);
int *__error(void);
void *_qtn_proc_alloc(void);
void _qtn_proc_free(void *);
int _qtn_proc_set_identifier(void *, const char *);
int _qtn_proc_set_flags(void *, unsigned);
unsigned _qtn_proc_get_flags(void *);
int _qtn_proc_apply_to_self(void *);
int _qtn_proc_init_with_self(void *);

static int bad;
static void
check(const char *what, int ok, long long v)
{
	bad += !ok;
	printf("tqtn: %s %s (%lld)\n", ok ? "ok" : "NG", what, v);
}
static long
mark(const char *p, char *b, unsigned long n)
{
	int fd = open(p, 0x601 /* O_WRONLY|O_CREAT|O_TRUNC */, 0644);
	if (fd < 0)
		return -1000 - *__error();
	write(fd, "x", 1);
	close(fd);
	long r = getxattr(p, "com.apple.quarantine", b, n - 1, 0, 0);
	if (r >= 0)
		b[r] = 0;
	else
		r = -*__error();
	unlink(p);
	return r;
}
int
main(void)
{
	char b[256] = "";
	long r = mark("/tmp/tqtn-a", b, sizeof b);
	check("印の無いプロセスの作ったファイルには付かない", r == -93 /* ENOATTR */, r);
	void *q = _qtn_proc_alloc();
	check("alloc", q != 0, 0);
	_qtn_proc_set_identifier(q, "com.apple.cfprefsd");
	_qtn_proc_set_flags(q, 6);
	r = _qtn_proc_apply_to_self(q);
	check("apply_to_self (cfprefsd と同じ)", r == 0, r);
	_qtn_proc_free(q);
	q = _qtn_proc_alloc();
	r = _qtn_proc_init_with_self(q);
	check("読み戻し", r == 0 && _qtn_proc_get_flags(q) == 6, r ? r : (long long)_qtn_proc_get_flags(q));
	r = mark("/tmp/tqtn-b", b, sizeof b);
	printf("tqtn: 印を付けた後のファイル %ld %s\n", r, r > 0 ? b : "");
	printf("tqtn: 外れ %d\n", bad);
	return bad;
}