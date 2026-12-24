/*
 * SPDX-License-Identifier: MIT
 *
 * tresp: 代役の Quarantine の責任者の答え (macf_ydk.c の ydk_resp_get と ydk_resp_set。2026-12-24)。tccd と同じ libquarantine の口で聞く。
 *   1. 自分: 責任者は自分。audit token、pid、uniqueid、パス
 *   2. 合わない pidversion と居ない pid は ESRCH、xpcproxy でないものが自分に責任者を付けるのは EPERM
 *   3. xpcproxy という名前で起こした子が親を責任者にすると、子も、その fork の子も、責任者は親になる
 *   4. identity (tccd が責任者の後に聞く responsibility_get_attribution_for_audittoken): 自分と、entitlement を持つ /apple/ps
 *   A64_DYN=tresp bash tests/a64/build-dyn.sh の後、build/a64/sys/bin/tresp を同じ所の xpcproxy にも写し、dyn.ps1 -Ok tresp,xpcproxy
 *   -Cmds '/apple/tresp; echo rc-$?'。終了コードは 0 (よい) か 1
 */
typedef unsigned int u32;
typedef unsigned long long u64;
typedef struct { u32 v[8]; } token;
int printf(const char *, ...);
int getpid(void);
int getppid(void);
int fork(void);
int execl(const char *, const char *, ...);
int waitpid(int, int *, int);
void _exit(int);
int *__error(void);
extern u32 mach_task_self_;
int task_info(u32, u32, void *, u32 *);
int __mac_syscall(const char *, int, void *);
int responsibility_get_responsible_audit_token_for_audit_token(const token *, token *, void *, void *);
int responsibility_get_pid_responsible_for_pid(int);
u64 responsibility_get_uniqueid_responsible_for_pid(int);
void *responsibility_get_attribution_for_audittoken(const token *, u32);
void responsibility_identity_release(void *);
const u32 *responsibility_identity_get_user_uuid(void *);
const char *responsibility_identity_get_binary_path(void *);
const char *responsibility_identity_get_binary_team_id(void *);
const char *responsibility_identity_get_binary_signing_id(void *);
const unsigned char *responsibility_identity_get_binary_entitlement_data(void *, u64 *);
int responsibility_identity_get_binary_is_platform(void *);
const char *responsibility_identity_get_hosted_path(void *);
const u64 *responsibility_identity_get_persistent_identifier(void *, u32);
u32 responsibility_identity_get_platform(void *);
u32 responsibility_identity_get_sdk(void *);
u64 responsibility_identity_get_csflags(void *);
int responsibility_identity_open_binary_fd(void *, int);
int proc_pidinfo(int, int, u64, void *, int);
int posix_spawnattr_init(void **);
int posix_spawnattr_setflags(void **, short);
int posix_spawn(int *, const char *, void *, void **, char *const *, char *const *);
int kill(int, int);
int strcmp(const char *, const char *);

static int bad;
static void check(const char *what, int ok, long long got)
{
	printf("tresp: %d %s: %s (%lld)\n", getpid(), what, ok ? "ok" : "だめ", got);
	bad |= !ok;
}
static token self(void)
{
	token t = {{0}};
	u32 n = 8;
	task_info(mach_task_self_, 15 /* TASK_AUDIT_TOKEN */, &t, &n);
	return t;
}
static int same(const token *a, const token *b)
{
	for (int i = 0; i < 8; i++)
		if (a->v[i] != b->v[i])
			return 0;
	return 1;
}
static int err(int r) { return r == 0 ? 0 : *__error(); }
static void expect(const char *what, int want)
{
	token me = self(), out = {{0}};
	int e = err(responsibility_get_responsible_audit_token_for_audit_token(&me, &out, 0, 0));
	check(what, e == 0 && (int)out.v[5] == want, e ? -e : (int)out.v[5]);
	int p = responsibility_get_pid_responsible_for_pid(getpid());
	check(what, p == want, p);
}
static int wait_ok(int pid)
{
	int st = -1;
	waitpid(pid, &st, 0);
	return st == 0;
}

static int has(const unsigned char *p, u64 n, const char *s)
{
	for (u64 i = 0; i < n; i++) {
		u64 k = 0;
		while (s[k] && i + k < n && p[i + k] == (unsigned char)s[k])
			k++;
		if (!s[k])
			return 1;
	}
	return 0;
}
/* t の責任者の identity。path は期待する実行ファイル、ent は持っているはずの entitlement (無ければ 0) */
static void identity(const token *t, const char *path, const char *sid, const char *ent)
{
	void *id = responsibility_get_attribution_for_audittoken(t, 0), *id2;
	check("identity", id != 0, id ? 0 : -*__error());
	if (!id)
		return;
	const char *p = responsibility_identity_get_binary_path(id), *s = responsibility_identity_get_binary_signing_id(id);
	const char *team = responsibility_identity_get_binary_team_id(id), *host = responsibility_identity_get_hosted_path(id);
	const u32 *uu = responsibility_identity_get_user_uuid(id); /* 番地は identity の頭 = UUID */
	const u64 *pid = responsibility_identity_get_persistent_identifier(id, 0), *pid2;
	u64 n = 0, fl = responsibility_identity_get_csflags(id);
	const unsigned char *e = responsibility_identity_get_binary_entitlement_data(id, &n);
	printf("tresp: パス %s、signing ID %s、team %s、platform %u、sdk %#x、csflags %#llx、platform binary %d、uuid %08x..%08x、entitlement %llu\n",
	    p ? p : "-", s ? s : "-", team ? team : "-", responsibility_identity_get_platform(id), responsibility_identity_get_sdk(id), fl,
	    responsibility_identity_get_binary_is_platform(id), uu[0], uu[3], n);
	check("identity パス", p && !strcmp(p, path), 0);
	check("identity signing ID", s && !strcmp(s, sid), 0);
	check("identity platform は macOS、sdk あり", responsibility_identity_get_platform(id) == 1 && responsibility_identity_get_sdk(id) != 0, 0);
	check("identity csflags に CS_VALID", fl & 1, 0);
	check("identity hosted path は空", !host, 0);
	if (ent)
		check("identity entitlement (OSSerialize の binary)", e && n > 8 && e[0] == 0xd3 && !e[1] && !e[2] && !e[3] && has(e, n, ent), (long long)n);
	else
		check("identity entitlement は空", n == 0, (long long)n);
	int fd = responsibility_identity_open_binary_fd(id, 0);
	printf("tresp: open_binary_fd %d (errno %d)\n", fd, fd < 0 ? *__error() : 0);
	id2 = responsibility_get_attribution_for_audittoken(t, 0);
	pid2 = id2 ? responsibility_identity_get_persistent_identifier(id2, 0) : 0;
	check("identity persistent ID は毎回同じ", pid && pid2 && pid[0] && pid[0] == pid2[0] && pid[3] == pid2[3], 0);
	responsibility_identity_release(id);
	if (id2)
		responsibility_identity_release(id2);
}

int main(int argc, char **argv)
{
	(void)argv;
	if (argc > 1) { /* xpcproxy として起きた子 */
		u64 a[2] = {0, (u64)getppid()};
		int e = err(__mac_syscall("Quarantine", 181, a));
		check("181 自分に親を付ける", e == 0, e);
		int parent = getppid(), k;
		expect("xpcproxy の責任者は親", parent);
		if ((k = fork()) == 0) {
			expect("その fork の子も同じ", parent);
			_exit(bad);
		}
		check("fork の子の終わり", wait_ok(k), 0);
		return bad;
	}
	token me = self(), out = {{0}}, t;
	int e = err(responsibility_get_responsible_audit_token_for_audit_token(&me, &out, 0, 0));
	check("182 自分の責任者は自分 (token の全部)", e == 0 && same(&me, &out), e);
	expect("自分", getpid());
	u64 uid = responsibility_get_uniqueid_responsible_for_pid(getpid());
	check("180 uniqueid", uid != 0 && uid != ~0ull, (long long)uid);
	char path[1024] = "";
	u64 len = sizeof(path), pid64 = 0, uid64 = 0, g[5] = {(u64)getpid(), (u64)&pid64, (u64)&uid64, (u64)&len, (u64)path};
	e = err(__mac_syscall("Quarantine", 180, g));
	check("180 パス", e == 0 && len > 1 && path[0] == '/' && path[len - 1] == 0 && path[len - 2] == 'p', e ? -e : (long long)len);
	printf("tresp: パス %s\n", path);
	t = me;
	t.v[7]++;
	e = err(responsibility_get_responsible_audit_token_for_audit_token(&t, &out, 0, 0));
	check("182 違う pidversion は ESRCH", e == 3, e);
	t.v[5] = 99998;
	e = err(responsibility_get_responsible_audit_token_for_audit_token(&t, &out, 0, 0));
	check("182 居ない pid は ESRCH", e == 3, e);
	identity(&me, "/apple/tresp", "tresp", 0);
	{
		void *at = 0;
		char *av[] = {"ps", 0};
		int c = 0;
		struct { char uuid[16]; u64 uid, puid; int ver, rest[5]; } u = {{0}};
		posix_spawnattr_init(&at);
		posix_spawnattr_setflags(&at, 0x80 /* POSIX_SPAWN_START_SUSPENDED */);
		e = posix_spawn(&c, "/apple/ps", 0, &at, av, av + 1);
		check("/apple/ps を止めて起こす", e == 0, e);
		t = me;
		t.v[5] = (u32)c;
		check("proc_pidinfo", proc_pidinfo(c, 17 /* PROC_PIDUNIQIDENTIFIERINFO */, 0, &u, sizeof(u)) == (int)sizeof(u), u.ver);
		t.v[7] = (u32)u.ver;
		identity(&t, "/apple/ps", "com.apple.ps", "com.apple.system-task-ports.read");
		kill(c, 9);
		waitpid(c, &e, 0);
	}
	u64 a[2] = {0, 1};
	e = err(__mac_syscall("Quarantine", 181, a));
	check("181 xpcproxy でなければ EPERM", e == 1, e);
	int k = fork();
	if (k == 0) {
		execl("/apple/xpcproxy", "xpcproxy", "child", (char *)0);
		_exit(9);
	}
	check("xpcproxy の子の終わり", wait_ok(k), 0);
	printf("tresp: %s\n", bad ? "だめ" : "OK");
	return bad;
}