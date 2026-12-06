// Sandbox が「書類の隣の安全な保存用の一時ファイル」(書類のパス + sentinel + "-XXXXXX") を、書類の sandbox extension だけで
// 許すかを、GUI を使わずに見る (todo の sbxsave)。
//
// 組み方 (本物の Mac。macmini の /Volumes/ext_hdd/yadokari-xnu/sbxsave で 12-05 に組んで回した):
//   clang -arch x86_64 -Wall -Wno-deprecated-declarations -o sbx-sentinel-probe sbx-sentinel-probe.c
//   codesign -s - -f sbx-sentinel-probe
// 動かし方: ./sbx-sentinel-probe <既にあるファイル>
//
// 順: sysctl の security.mac.sandbox.sentinel を読む → sandbox を掛ける前に書類の read-write の extension を発行する →
// 書類のフォルダへの書き込みを断り、read-write の extension の物だけを許す SBPL の profile を自分に掛ける → extension を
// consume する → (a) 書類を追記で開く、(b) 書類 + 本物の sentinel + "-ABCDEF" を作る、(c) 書類 + ".sb-59444b30-ABCDEF"
// (違う sentinel。こちらの代役の固定の値) を作る、(d) 同じフォルダの unrelated-ABCDEF.txt を作る。
// 結果は「名前=値」の行で標準出力に出す。基準として読めるのは (a) が通り (d) が断られた時だけ ((a) が断られたら extension が、
// (d) が通ったら deny が効いていない)。作ったファイルは消さない (sandbox の中では消せないことがある。消すのは呼ぶ側の台本)。
// O_EXCL で作るので、前の回の残りがあると EEXIST (17) になる。呼ぶ側が回の前に消すこと。
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <unistd.h>

// libSystem (libsandbox) に入っている。extension の関数は SDK のヘッダーに無いので自前で宣言する
char *sandbox_extension_issue_file(const char *extension_class, const char *path, uint32_t flags);
int64_t sandbox_extension_consume(const char *token);
int sandbox_init(const char *profile, uint64_t flags, char **errorbuf);

#define EXT_CLASS "com.apple.app-sandbox.read-write"
#define OTHER_SENTINEL ".sb-59444b30"

// SBPL の文字列の中に入れるため、" と \ の前に \ を置く
static void sbpl_escape(char *out, size_t outlen, const char *in)
{
	size_t o = 0;
	for (; *in && o + 2 < outlen; in++) {
		if (*in == '"' || *in == '\\')
			out[o++] = '\\';
		out[o++] = *in;
	}
	out[o] = 0;
}

// 作る (O_CREAT|O_EXCL)、または開く。成功なら ok、断られたら errno を出す
static void try_open(const char *label, const char *path, int flags)
{
	printf("%s_path=%s\n", label, path);
	errno = 0;
	int fd = open(path, flags, 0644);
	if (fd >= 0) {
		printf("%s=ok\n", label);
		close(fd);
	} else {
		int e = errno;
		printf("%s=errno %d (%s)\n", label, e, strerror(e));
	}
}

int main(int argc, char **argv)
{
	setvbuf(stdout, NULL, _IONBF, 0); // 途中で落ちても出した行が残るように
	if (argc != 2) {
		fprintf(stderr, "使い方: %s <既にあるファイル>\n", argv[0]);
		return 2;
	}

	// sentinel (本物の Sandbox.kext が起動ごとに作る文字列。読めなければ空)
	char sentinel[128] = "";
	size_t slen = sizeof(sentinel) - 1;
	errno = 0;
	if (sysctlbyname("security.mac.sandbox.sentinel", sentinel, &slen, NULL, 0) == 0) {
		sentinel[slen < sizeof(sentinel) ? slen : sizeof(sentinel) - 1] = 0;
		printf("sentinel=%s\n", sentinel);
	} else {
		int e = errno;
		sentinel[0] = 0;
		printf("sentinel=\n");
		printf("sentinel_errno=%d (%s)\n", e, strerror(e));
	}

	// 書類とフォルダは realpath で (profile の subpath と試すパスの根をそろえる)
	char doc[PATH_MAX];
	if (!realpath(argv[1], doc)) {
		int e = errno;
		printf("doc_errno=%d (%s)\n", e, strerror(e));
		return 2;
	}
	struct stat st;
	if (stat(doc, &st) != 0 || !S_ISREG(st.st_mode)) {
		printf("doc_not_regular=%s\n", doc);
		return 2;
	}
	char dir[PATH_MAX];
	strlcpy(dir, doc, sizeof(dir));
	char *slash = strrchr(dir, '/');
	if (slash == dir)
		dir[1] = 0; // 根の直下の書類
	else if (slash)
		*slash = 0;
	printf("doc=%s\n", doc);
	printf("dir=%s\n", dir);
	printf("uid=%d pid=%d\n", (int)getuid(), (int)getpid());

	// sandbox を掛ける前に、書類の read-write の extension を発行する
	errno = 0;
	char *token = sandbox_extension_issue_file(EXT_CLASS, doc, 0);
	if (token) {
		printf("issue=ok\n");
		printf("token=%s\n", token);
	} else {
		int e = errno;
		printf("issue=NULL errno %d (%s)\n", e, strerror(e));
	}

	// 書類のフォルダへの書き込みを断り、read-write の extension の物だけを許す (SBPL は後の規則が勝つ)
	char edir[PATH_MAX * 2];
	sbpl_escape(edir, sizeof(edir), dir);
	char profile[PATH_MAX * 2 + 256];
	snprintf(profile, sizeof(profile),
	    "(version 1)(allow default)(deny file-write* (subpath \"%s\"))(allow file-write* (extension \"" EXT_CLASS "\"))",
	    edir);
	printf("profile=%s\n", profile);
	char *err = NULL;
	errno = 0;
	int r = sandbox_init(profile, 0, &err);
	int e_init = errno;
	printf("init=%d\n", r);
	if (r != 0) {
		printf("init_errno=%d (%s)\n", e_init, strerror(e_init));
		printf("init_err=%s\n", err ? err : "");
		return 3; // sandbox が掛かっていないので、この後の試しは意味が無い
	}

	// extension を consume する (返り値は handle。負なら失敗)
	if (token) {
		errno = 0;
		int64_t h = sandbox_extension_consume(token);
		int e = errno;
		printf("consume=%lld\n", (long long)h);
		if (h < 0)
			printf("consume_errno=%d (%s)\n", e, strerror(e));
	} else {
		printf("consume=skip (token なし)\n");
	}

	char path[PATH_MAX + 64];
	// (a) 書類そのもの
	try_open("a", doc, O_WRONLY | O_APPEND);
	// (b) 書類 + 本物の sentinel + -ABCDEF
	snprintf(path, sizeof(path), "%s%s-ABCDEF", doc, sentinel);
	try_open("b", path, O_WRONLY | O_CREAT | O_EXCL);
	// (c) 書類 + 違う sentinel + -ABCDEF (sentinel が同じ値の時は b と同じ名前になるので飛ばす)
	if (strcmp(sentinel, OTHER_SENTINEL) == 0) {
		printf("c=skip (sentinel が " OTHER_SENTINEL " で b と同じ名前)\n");
	} else {
		snprintf(path, sizeof(path), "%s" OTHER_SENTINEL "-ABCDEF", doc);
		try_open("c", path, O_WRONLY | O_CREAT | O_EXCL);
	}
	// (d) 同じフォルダの関係ない名前
	snprintf(path, sizeof(path), "%s%sunrelated-ABCDEF.txt", dir, strcmp(dir, "/") == 0 ? "" : "/");
	try_open("d", path, O_WRONLY | O_CREAT | O_EXCL);
	return 0;
}
