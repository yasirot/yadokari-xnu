/*
 * SPDX-License-Identifier: MIT
 *
 * 共有のフォルダ (hostshare.h)。internal/todo/plan-hostfs.md の段 1 (読むだけ) と段 3 (書く。--share-write の時だけ)。
 *
 * ゲストのパスは共有の根からの相対 (UTF-8、「/」区切り)。名前ごとに確かめ (空、「.」「..」、Windows で使えない文字、
 * 末尾の点と空白、CON や NUL などの予約の名前は断る)、UTF-16 にして NFC にし (Cocoa は分けた形 NFD で渡すことがあり、
 * エクスプローラで作った名前と合わなくなるため)、「\\?\」の付いた根に足す。開くたびに、開いた物の本当のパス
 * (GetFinalPathNameByHandleW) が根の下にあるかを確かめる (根の中のジャンクションを通って外へ出るのを断る)。
 * リパースポイント (シンボリックリンク、ジャンクション、マウントポイントなど) は見せない (段 1)。
 * 開くのは要求ごと (状態を持たない。CPU のスレッドから同時に呼ばれてよい)。共有のモードは読み、書き、削除を全部許す
 * (Windows の側で開いている物を邪魔しない)。
 * 返す errno はゲスト (Darwin) の番号 (Windows の CRT の番号とは ENAMETOOLONG などが違う)。
 * 記録に出すのは数と誤りだけで、ファイルの中身は出さない。
 *
 * 書く操作 (段 3): --share-write が無ければどれも EROFS (ゲストの mount の印に頼らない)。
 * - 作る物 (CREATE、MKDIR、RENAME の先) は、親を開いて (open_path と同じ確かめ) その下に 1 つの名前で作る
 *   (NtCreateFile と rename の RootDirectory)。途中の名前のジャンクションを辿って根の外に作ることが無い
 * - 消すのと rename は確かめたハンドルで (FileDispositionInfoEx、FileRenameInformationEx)。POSIX の形 (開いている物が
 *   あっても名前はすぐ消える、置き換える) を先に試し、使えないファイルシステムでは前の形に落とす
 * - 要求に fileid があれば、開いた物のファイル ID と比べる (違えば ESTALE)
 */
#include "hostshare.h"

#include <windows.h>
#include <winioctl.h>
#include <winternl.h>
#include <stdarg.h>
#include <stddef.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>

#include "../xnu-arch/include/ydk_xnu/host.h"
#include "elog.h"

/* Darwin の errno */
#define D_EPERM 1
#define D_ENOENT 2
#define D_EIO 5
#define D_EACCES 13
#define D_EEXIST 17
#define D_ENOTDIR 20
#define D_EISDIR 21
#define D_EINVAL 22
#define D_ENOSPC 28
#define D_EROFS 30
#define D_ENAMETOOLONG 63
#define D_ENOTSUP 45
#define D_EBUSY 16
#define D_EXDEV 18
#define D_EFBIG 27
#define D_ENOTEMPTY 66
#define D_ESTALE 70
#define D_ERANGE 34
#define D_ENOATTR 93

static void log_line(const char *fmt, ...) __attribute__((format(gnu_printf, 1, 2)));
static void log_line(const char *fmt, ...)
{
	char buf[512];
	va_list ap;
	va_start(ap, fmt);
	int n = vsnprintf(buf, sizeof buf - 1, fmt, ap);
	va_end(ap);
	if (n < 0)
		return;
	if (n > (int)sizeof buf - 2)
		n = (int)sizeof buf - 2;
	buf[n++] = '\n';
	eprintf("ydkd-xnu: %.*s", n, buf);
}

/*
 * 共有 (版 32 から複数。--share のフォルダと、--share-drives のドライブ)。要求の share が番号。share_call は CPU の
 * スレッドから同時に来るので、どの共有かは要求ごとにスレッドの cur に置く (プロセス全体の変数に置かない)
 */
struct share {
	WCHAR *root;          /* 根の本当のパス (「\\?\」付き、末尾の「\」なし。ドライブなら「\\?\C:」) */
	size_t root_len;      /* WCHAR の数 */
	char name[256];       /* ゲストの /Volumes の下の名前 (UTF-8) */
	int writable;         /* --share-write、--share-drives-write */
	int streams;          /* 名前付きストリームがある (拡張属性を持てる) */
	int hidden;           /* --a64: ローカルのボリュームとして付け、Finder に出さない */
};
static struct share shares[YDK_SHARE_MAX];
static const char *share_names[YDK_SHARE_MAX + 1];
static uint32_t nshares;
static int share_local;  /* --share-local (全部の共有をローカルとして付ける。試し) */
static _Thread_local const struct share *cur;
static volatile LONG nerr_logged;

static int map_err(DWORD e)
{
	switch (e) {
	case ERROR_FILE_NOT_FOUND:
	case ERROR_PATH_NOT_FOUND:
	case ERROR_INVALID_NAME:
	case ERROR_BAD_NETPATH:
	case ERROR_BAD_PATHNAME:
		return D_ENOENT;
	case ERROR_ACCESS_DENIED:
	case ERROR_SHARING_VIOLATION:
	case ERROR_LOCK_VIOLATION:
		return D_EACCES;
	case ERROR_DIRECTORY:
		return D_ENOTDIR;
	case ERROR_FILENAME_EXCED_RANGE:
		return D_ENAMETOOLONG;
	case ERROR_ALREADY_EXISTS:
	case ERROR_FILE_EXISTS:
		return D_EEXIST;
	case ERROR_DISK_FULL:
	case ERROR_HANDLE_DISK_FULL:
		return D_ENOSPC;
	case ERROR_WRITE_PROTECT:
		return D_EROFS;
	case ERROR_DIR_NOT_EMPTY:
		return D_ENOTEMPTY;
	case ERROR_NOT_SAME_DEVICE:
		return D_EXDEV;
	case ERROR_DELETE_PENDING:
		return D_ENOENT;
	case ERROR_FILE_TOO_LARGE:
		return D_EFBIG;
	case ERROR_NOT_SUPPORTED:
		return D_ENOTSUP;
	default:
		return D_EIO;
	}
}

static void log_err(const char *what, DWORD e)
{
	if (InterlockedIncrement(&nerr_logged) <= 32)
		log_line("共有: %s に失敗 (エラー %lu)", what, (unsigned long)e);
}

static int reserved_name(const WCHAR *c, size_t n)
{
	/* 拡張子の前の部分で比べる (「NUL.txt」も予約) */
	size_t base = 0;
	while (base < n && c[base] != L'.')
		base++;
	static const WCHAR *const r3[] = {L"CON", L"PRN", L"AUX", L"NUL"};
	if (base == 3) {
		for (int i = 0; i < 4; i++)
			if (_wcsnicmp(c, r3[i], 3) == 0)
				return 1;
	}
	if (base == 4 && (_wcsnicmp(c, L"COM", 3) == 0 || _wcsnicmp(c, L"LPT", 3) == 0) && c[3] >= L'0' && c[3] <= L'9')
		return 1;
	return 0;
}

/*
 * ゲストの相対のパス → Windows の絶対のパス (「\\?\」付き)。名前を確かめて NFC にする。0 か errno。*out は free する
 */
static int build_path(const char *gpath, WCHAR **out)
{
	*out = NULL;
	if (gpath == NULL)
		return D_EINVAL;
	size_t glen = strnlen(gpath, 4096);
	if (glen >= 4096)
		return D_ENAMETOOLONG;
	if (glen > 0 && (gpath[0] == '/' || gpath[glen - 1] == '/'))
		return D_EINVAL;
	/* UTF-8 → UTF-16 (おかしな UTF-8 は断る) */
	WCHAR *w = NULL;
	int wn = 0;
	if (glen > 0) {
		wn = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, gpath, (int)glen, NULL, 0);
		if (wn <= 0)
			return D_EINVAL;
		w = malloc(((size_t)wn + 1) * sizeof(WCHAR));
		if (w == NULL)
			return D_EIO;
		MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, gpath, (int)glen, w, wn);
		w[wn] = 0;
		/* 名前ごとに確かめる */
		for (int s = 0; s <= wn;) {
			int e = s;
			while (e < wn && w[e] != L'/')
				e++;
			int n = e - s;
			const WCHAR *c = w + s;
			if (n == 0 || (n == 1 && c[0] == L'.') || (n == 2 && c[0] == L'.' && c[1] == L'.') || n > 255) {
				free(w);
				return n > 255 ? D_ENAMETOOLONG : D_EINVAL;
			}
			for (int k = 0; k < n; k++) {
				WCHAR ch = c[k];
				if (ch < 0x20 || ch == L'\\' || ch == L':' || ch == L'*' || ch == L'?' || ch == L'"' || ch == L'<' ||
				    ch == L'>' || ch == L'|') {
					free(w);
					return D_EINVAL;
				}
			}
			if (c[n - 1] == L'.' || c[n - 1] == L' ' || reserved_name(c, (size_t)n)) {
				free(w);
				return D_EINVAL;
			}
			s = e + 1;
		}
		for (int k = 0; k < wn; k++)
			if (w[k] == L'/')
				w[k] = L'\\';
		/* NFC */
		int nn = NormalizeString(NormalizationC, w, wn, NULL, 0);
		if (nn > 0) {
			WCHAR *nw = malloc(((size_t)nn + 1) * sizeof(WCHAR));
			if (nw == NULL) {
				free(w);
				return D_EIO;
			}
			nn = NormalizeString(NormalizationC, w, wn, nw, nn);
			if (nn > 0) {
				nw[nn] = 0;
				free(w);
				w = nw;
				wn = nn;
			} else {
				free(nw);
			}
		}
	}
	/* 根も「根\」にする (ドライブの「\\?\C:」はボリュームの装置を開いてしまう) */
	size_t total = cur->root_len + 1 + (size_t)wn + 1;
	if (total > 32767) {
		free(w);
		return D_ENAMETOOLONG;
	}
	WCHAR *p = malloc(total * sizeof(WCHAR));
	if (p == NULL) {
		free(w);
		return D_EIO;
	}
	memcpy(p, cur->root, cur->root_len * sizeof(WCHAR));
	size_t at = cur->root_len;
	p[at++] = L'\\';
	if (wn) {
		memcpy(p + at, w, (size_t)wn * sizeof(WCHAR));
		at += (size_t)wn;
	}
	p[at] = 0;
	free(w);
	*out = p;
	return 0;
}

/* MinGW のヘッダーに無いもの (Windows SDK の winnt.h の値) */
#ifndef IO_REPARSE_TAG_LX_SYMLINK
#define IO_REPARSE_TAG_LX_SYMLINK 0xA000001DL
#endif
#ifndef IO_REPARSE_TAG_AF_UNIX
#define IO_REPARSE_TAG_AF_UNIX 0x80000023L
#endif
#ifndef IO_REPARSE_TAG_APPEXECLINK
#define IO_REPARSE_TAG_APPEXECLINK 0x8000001BL
#endif

/* 見せないリパースポイント (クラウドのファイルの置き場などは中身として読める) */
static int hidden_reparse(DWORD attrs, DWORD tag)
{
	if (!(attrs & FILE_ATTRIBUTE_REPARSE_POINT))
		return 0;
	return tag == IO_REPARSE_TAG_SYMLINK || tag == IO_REPARSE_TAG_MOUNT_POINT || tag == IO_REPARSE_TAG_LX_SYMLINK ||
	       tag == IO_REPARSE_TAG_AF_UNIX || tag == IO_REPARSE_TAG_APPEXECLINK;
}

/* 開いた物が根の下にあるか (本当のパスで比べる) */
static int inside_root(HANDLE h)
{
	WCHAR buf[1024];
	WCHAR *fp = buf;
	DWORD n = GetFinalPathNameByHandleW(h, buf, (DWORD)(sizeof buf / sizeof buf[0]), FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
	if (n == 0)
		return 0;
	if (n >= sizeof buf / sizeof buf[0]) {
		fp = malloc(((size_t)n + 1) * sizeof(WCHAR));
		if (fp == NULL)
			return 0;
		DWORD m = GetFinalPathNameByHandleW(h, fp, n + 1, FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
		if (m == 0 || m > n) {
			free(fp);
			return 0;
		}
		n = m;
	}
	int ok = n >= cur->root_len && _wcsnicmp(fp, cur->root, cur->root_len) == 0 && (fp[cur->root_len] == 0 || fp[cur->root_len] == L'\\');
	if (fp != buf)
		free(fp);
	return ok;
}

/* ゲストのパスを開く。access は FILE_READ_ATTRIBUTES や FILE_READ_DATA など。0 か errno */
static int open_path(const char *gpath, DWORD access, HANDLE *ph)
{
	*ph = INVALID_HANDLE_VALUE;
	WCHAR *p;
	int err = build_path(gpath, &p);
	if (err)
		return err;
	HANDLE h = CreateFileW(p, access, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING,
	    FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, NULL);
	free(p);
	if (h == INVALID_HANDLE_VALUE) {
		DWORD e = GetLastError();
		if (e != ERROR_FILE_NOT_FOUND && e != ERROR_PATH_NOT_FOUND)
			log_err("開く", e);
		return map_err(e);
	}
	FILE_ATTRIBUTE_TAG_INFO ti;
	if (GetFileInformationByHandleEx(h, FileAttributeTagInfo, &ti, sizeof ti) && hidden_reparse(ti.FileAttributes, ti.ReparseTag)) {
		CloseHandle(h);
		return D_ENOENT;
	}
	if (!inside_root(h)) {
		CloseHandle(h);
		log_err("根の外 (開いた物の本当のパス)", 0);
		return D_ENOENT;
	}
	*ph = h;
	return 0;
}

static int64_t ft_ns(LARGE_INTEGER t)
{
	/* 1601 年からの 100 ナノ秒 → 1970 年からのナノ秒 */
	return (t.QuadPart - 116444736000000000LL) * 100;
}

static void fill_attr(DWORD attrs, LARGE_INTEGER atime, LARGE_INTEGER mtime, LARGE_INTEGER ctime, LARGE_INTEGER btime,
    uint64_t size, uint64_t fileid, struct ydk_share_attr *a)
{
	memset(a, 0, sizeof *a);
	a->type = (attrs & FILE_ATTRIBUTE_DIRECTORY) ? YDK_SHARE_T_DIR :
	          (attrs & FILE_ATTRIBUTE_DEVICE) ? YDK_SHARE_T_OTHER : YDK_SHARE_T_FILE;
	if (attrs & FILE_ATTRIBUTE_READONLY)
		a->flags |= YDK_SHARE_A_READONLY;
	if (attrs & FILE_ATTRIBUTE_HIDDEN)
		a->flags |= YDK_SHARE_A_HIDDEN;
	a->size = a->type == YDK_SHARE_T_FILE ? size : 0;
	a->fileid = fileid;
	a->atime_ns = ft_ns(atime);
	a->mtime_ns = ft_ns(mtime);
	a->ctime_ns = ft_ns(ctime);
	a->btime_ns = ft_ns(btime);
}

/* 開いたハンドルの属性 (ハンドルに FILE_READ_ATTRIBUTES が要る) */
static int stat_handle(HANDLE h, struct ydk_share_attr *a)
{
	FILE_BASIC_INFO bi;
	FILE_STANDARD_INFO si;
	BY_HANDLE_FILE_INFORMATION hi;
	if (!GetFileInformationByHandleEx(h, FileBasicInfo, &bi, sizeof bi) ||
	    !GetFileInformationByHandleEx(h, FileStandardInfo, &si, sizeof si) || !GetFileInformationByHandle(h, &hi)) {
		DWORD e = GetLastError();
		log_err("属性を読む", e);
		return map_err(e);
	}
	uint64_t fileid = ((uint64_t)hi.nFileIndexHigh << 32) | hi.nFileIndexLow;
	fill_attr(bi.FileAttributes, bi.LastAccessTime, bi.LastWriteTime, bi.ChangeTime, bi.CreationTime,
	    (uint64_t)si.EndOfFile.QuadPart, fileid, a);
	return 0;
}

/* 要求の fileid が 0 でなければ、開いた物のファイル ID と比べる (違えば ESTALE) */
static int check_id(HANDLE h, uint64_t want)
{
	if (want == 0)
		return 0;
	BY_HANDLE_FILE_INFORMATION hi;
	if (!GetFileInformationByHandle(h, &hi))
		return map_err(GetLastError());
	uint64_t id = ((uint64_t)hi.nFileIndexHigh << 32) | hi.nFileIndexLow;
	return id == want ? 0 : D_ESTALE;
}

static int is_dir_handle(HANDLE h)
{
	FILE_STANDARD_INFO si;
	return GetFileInformationByHandleEx(h, FileStandardInfo, &si, sizeof si) && si.Directory;
}

static int do_stat(struct ydk_share_req *r)
{
	HANDLE h;
	int err = open_path(r->path, FILE_READ_ATTRIBUTES, &h);
	if (err)
		return err;
	err = stat_handle(h, &r->attr);
	CloseHandle(h);
	return err;
}

/* READDIR: cookie 番目 (「.」と「..」を除いて数える) から buf に詰める */
static int do_readdir(struct ydk_share_req *r)
{
	r->count = 0;
	r->next = r->cookie;
	if (r->buf == NULL || r->len == 0)
		return D_EINVAL;
	HANDLE h;
	int err = open_path(r->path, FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES, &h);
	if (err)
		return err;
	FILE_STANDARD_INFO si;
	if (GetFileInformationByHandleEx(h, FileStandardInfo, &si, sizeof si) && !si.Directory) {
		CloseHandle(h);
		return D_ENOTDIR;
	}
	const size_t chunk = 64 * 1024;
	uint8_t *wb = malloc(chunk);
	if (wb == NULL) {
		CloseHandle(h);
		return D_EIO;
	}
	uint8_t *out = r->buf;
	uint64_t used = 0, index = 0;
	int first = 1, full = 0;
	err = 0;
	while (!full) {
		if (!GetFileInformationByHandleEx(h, first ? FileIdBothDirectoryRestartInfo : FileIdBothDirectoryInfo, wb, (DWORD)chunk)) {
			DWORD e = GetLastError();
			if (e != ERROR_NO_MORE_FILES) {
				log_err("一覧を読む", e);
				err = map_err(e);
			}
			break;
		}
		first = 0;
		for (FILE_ID_BOTH_DIR_INFO *d = (FILE_ID_BOTH_DIR_INFO *)wb;;) {
			int nw = (int)(d->FileNameLength / sizeof(WCHAR));
			int dot = (nw == 1 && d->FileName[0] == L'.') || (nw == 2 && d->FileName[0] == L'.' && d->FileName[1] == L'.');
			if (!dot) {
				if (index >= r->cookie) {
					int skip = hidden_reparse(d->FileAttributes, d->EaSize) ? 1 : 0; /* リパースの印は EaSize の欄に入る */
					char name[1024];
					int nb = skip ? 0 : WideCharToMultiByte(CP_UTF8, 0, d->FileName, nw, name, (int)sizeof name - 1, NULL, NULL);
					if (!skip && nb > 0 && nb <= 255) {
						size_t reclen = (16 + (size_t)nb + 1 + 7) & ~(size_t)7;
						if (used + reclen > r->len) {
							full = 1;
							break;
						}
						struct ydk_share_dirent *de = (struct ydk_share_dirent *)(out + used);
						de->reclen = (uint16_t)reclen;
						de->type = (d->FileAttributes & FILE_ATTRIBUTE_DIRECTORY) ? YDK_SHARE_T_DIR :
						           (d->FileAttributes & FILE_ATTRIBUTE_DEVICE) ? YDK_SHARE_T_OTHER : YDK_SHARE_T_FILE;
						de->namelen = (uint8_t)nb;
						de->next = (uint32_t)(index + 1);
						de->fileid = (uint64_t)d->FileId.QuadPart;
						memcpy(de->name, name, (size_t)nb);
						de->name[nb] = 0;
						used += reclen;
						r->count++;
					}
					r->next = index + 1;
				}
				index++;
			}
			if (d->NextEntryOffset == 0)
				break;
			d = (FILE_ID_BOTH_DIR_INFO *)((uint8_t *)d + d->NextEntryOffset);
		}
	}
	free(wb);
	CloseHandle(h);
	return err;
}

static int do_read(struct ydk_share_req *r)
{
	r->got = 0;
	if (r->len == 0)
		return 0;
	if (r->buf == NULL)
		return D_EINVAL;
	HANDLE h;
	int err = open_path(r->path, FILE_READ_DATA | FILE_READ_ATTRIBUTES, &h);
	if (err)
		return err;
	if ((err = check_id(h, r->fileid)) != 0) {
		CloseHandle(h);
		return err;
	}
	if (is_dir_handle(h)) {
		CloseHandle(h);
		return D_EISDIR;
	}
	uint8_t *dst = r->buf;
	uint64_t off = r->off, left = r->len;
	while (left > 0) {
		DWORD want = left > (64u << 20) ? (64u << 20) : (DWORD)left, got = 0;
		OVERLAPPED ov = {0};
		ov.Offset = (DWORD)off;
		ov.OffsetHigh = (DWORD)(off >> 32);
		if (!ReadFile(h, dst, want, &got, &ov)) {
			DWORD e = GetLastError();
			if (e == ERROR_HANDLE_EOF)
				break;
			log_err("読む", e);
			err = map_err(e);
			break;
		}
		if (got == 0)
			break;
		dst += got;
		off += got;
		left -= got;
		r->got += got;
	}
	CloseHandle(h);
	return err;
}

static int do_statfs(struct ydk_share_req *r)
{
	ULARGE_INTEGER avail, total, freeb;
	WCHAR *p = malloc((cur->root_len + 2) * sizeof(WCHAR));
	if (p == NULL)
		return D_EIO;
	memcpy(p, cur->root, cur->root_len * sizeof(WCHAR));
	p[cur->root_len] = L'\\';
	p[cur->root_len + 1] = 0;
	BOOL ok = GetDiskFreeSpaceExW(p, &avail, &total, &freeb);
	free(p);
	if (!ok)
		return map_err(GetLastError());
	r->total = total.QuadPart;
	r->avail = avail.QuadPart;
	r->flags = (cur->writable ? YDK_SHARE_F_WRITABLE : 0) | (share_local || cur->hidden ? YDK_SHARE_F_LOCAL : 0) |
	    (cur->hidden ? YDK_SHARE_F_HIDDEN : 0);
	return 0;
}

/* ---- 書く操作 (段 3。--share-write の時だけ) ---- */

/*
 * ゲストのパスを親 (UTF-8。根は "") と最後の名前 (確かめて NFC にした UTF-16) に分ける。*parent と *leaf は free する
 */
static int split_path(const char *gpath, char **parent, WCHAR **leaf, size_t *leaf_n)
{
	*parent = NULL;
	*leaf = NULL;
	*leaf_n = 0;
	if (gpath == NULL || gpath[0] == 0)
		return D_EINVAL;
	const char *slash = strrchr(gpath, '/');
	const char *name = slash ? slash + 1 : gpath;
	size_t plen = slash ? (size_t)(slash - gpath) : 0;
	if (name[0] == 0)
		return D_EINVAL;
	/* 名前だけを build_path に通すと、確かめと NFC が 1 つの名前に掛かる (結果は「根\名前」) */
	WCHAR *full;
	int err = build_path(name, &full);
	if (err)
		return err;
	size_t n = wcslen(full + cur->root_len + 1);
	WCHAR *l = malloc((n + 1) * sizeof(WCHAR));
	char *p = malloc(plen + 1);
	if (l == NULL || p == NULL) {
		free(full);
		free(l);
		free(p);
		return D_EIO;
	}
	memcpy(l, full + cur->root_len + 1, (n + 1) * sizeof(WCHAR));
	free(full);
	memcpy(p, gpath, plen);
	p[plen] = 0;
	*parent = p;
	*leaf = l;
	*leaf_n = n;
	return 0;
}

/* 親のフォルダを開く (open_path の確かめ: 見せないリパースポイントでない、本当のパスが根の下) */
static int open_dir(const char *gpath, HANDLE *ph)
{
	int err = open_path(gpath, FILE_LIST_DIRECTORY | FILE_TRAVERSE | FILE_READ_ATTRIBUTES | SYNCHRONIZE, ph);
	if (err)
		return err;
	if (!is_dir_handle(*ph)) {
		CloseHandle(*ph);
		*ph = INVALID_HANDLE_VALUE;
		return D_ENOTDIR;
	}
	return 0;
}

static int nt_err(NTSTATUS st)
{
	return map_err(RtlNtStatusToDosError(st));
}

/* 親のハンドルの下に 1 つの名前で作る (あれば EEXIST) */
static int nt_create(HANDLE dir, const WCHAR *leaf, size_t n, ACCESS_MASK access, ULONG options, HANDLE *out)
{
	*out = INVALID_HANDLE_VALUE;
	if (n * sizeof(WCHAR) > 0xFFFE)
		return D_ENAMETOOLONG;
	UNICODE_STRING us;
	us.Buffer = (PWSTR)leaf;
	us.Length = (USHORT)(n * sizeof(WCHAR));
	us.MaximumLength = us.Length;
	OBJECT_ATTRIBUTES oa;
	InitializeObjectAttributes(&oa, &us, OBJ_CASE_INSENSITIVE, dir, NULL);
	IO_STATUS_BLOCK io;
	HANDLE h = INVALID_HANDLE_VALUE;
	NTSTATUS st = NtCreateFile(&h, access | SYNCHRONIZE, &oa, &io, NULL, FILE_ATTRIBUTE_NORMAL,
	    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, FILE_CREATE, options | FILE_SYNCHRONOUS_IO_NONALERT, NULL, 0);
	if (!NT_SUCCESS(st)) {
		int err = nt_err(st);
		if (err != D_EEXIST)
			log_err("作る", RtlNtStatusToDosError(st));
		return err;
	}
	*out = h;
	return 0;
}

/*
 * 共有の根に作らせない名前: macOS の常駐が「ローカルのボリューム」に置く記録 (fseventsd の変更の記録、Spotlight の索引)。
 * Windows のフォルダに残るだけで要らない。Finder のゴミ箱 (.Trashes) とアプリの保存の一時の置き場 (.TemporaryItems) は
 * 動きに要るので断らない
 */
static int refused_at_root(const char *parent, const WCHAR *leaf, size_t ln)
{
	static const WCHAR *const names[] = {L".fseventsd", L".Spotlight-V100"};
	if (parent[0] != 0)
		return 0;
	for (size_t i = 0; i < sizeof names / sizeof names[0]; i++)
		if (wcslen(names[i]) == ln && _wcsnicmp(leaf, names[i], ln) == 0)
			return 1;
	return 0;
}

static int do_make(struct ydk_share_req *r, int dir)
{
	if (!cur->writable)
		return D_EROFS;
	char *parent;
	WCHAR *leaf;
	size_t ln;
	int err = split_path(r->path, &parent, &leaf, &ln);
	if (err)
		return err;
	if (refused_at_root(parent, leaf, ln)) {
		free(parent);
		free(leaf);
		return D_EACCES;
	}
	HANDLE ph;
	err = open_dir(parent, &ph);
	free(parent);
	if (err == 0) {
		HANDLE h;
		err = nt_create(ph, leaf, ln, dir ? (FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES) : (FILE_READ_ATTRIBUTES | FILE_WRITE_DATA),
		    dir ? FILE_DIRECTORY_FILE : FILE_NON_DIRECTORY_FILE, &h);
		if (err == 0) {
			err = stat_handle(h, &r->attr);
			CloseHandle(h);
		}
		CloseHandle(ph);
	}
	free(leaf);
	return err;
}

static int do_write(struct ydk_share_req *r)
{
	r->got = 0;
	if (!cur->writable)
		return D_EROFS;
	if (r->len && r->buf == NULL)
		return D_EINVAL;
	HANDLE h;
	int err = open_path(r->path, FILE_WRITE_DATA | FILE_READ_ATTRIBUTES, &h);
	if (err)
		return err;
	err = check_id(h, r->fileid);
	if (err == 0 && is_dir_handle(h))
		err = D_EISDIR;
	const uint8_t *src = r->buf;
	uint64_t off = r->off, left = r->len;
	while (err == 0 && left > 0) {
		DWORD want = left > (64u << 20) ? (64u << 20) : (DWORD)left, got = 0;
		OVERLAPPED ov = {0};
		ov.Offset = (DWORD)off;
		ov.OffsetHigh = (DWORD)(off >> 32);
		if (!WriteFile(h, src, want, &got, &ov)) {
			DWORD e = GetLastError();
			log_err("書く", e);
			err = map_err(e);
			break;
		}
		if (got == 0) {
			err = D_EIO;
			break;
		}
		src += got;
		off += got;
		left -= got;
		r->got += got;
	}
	int e2 = stat_handle(h, &r->attr);
	CloseHandle(h);
	return err ? err : e2;
}

static int do_truncate(struct ydk_share_req *r)
{
	if (!cur->writable)
		return D_EROFS;
	if ((int64_t)r->off < 0)
		return D_EINVAL;
	HANDLE h;
	int err = open_path(r->path, FILE_WRITE_DATA | FILE_READ_ATTRIBUTES, &h);
	if (err)
		return err;
	err = check_id(h, r->fileid);
	if (err == 0 && is_dir_handle(h))
		err = D_EISDIR;
	if (err == 0) {
		FILE_END_OF_FILE_INFO eof;
		eof.EndOfFile.QuadPart = (LONGLONG)r->off;
		if (!SetFileInformationByHandle(h, FileEndOfFileInfo, &eof, sizeof eof)) {
			DWORD e = GetLastError();
			log_err("大きさを変える", e);
			err = map_err(e);
		}
	}
	int e2 = stat_handle(h, &r->attr);
	CloseHandle(h);
	return err ? err : e2;
}

/* 1970 年からのナノ秒 → FILETIME (1601 年より前は 0 を返し、変えない) */
static LONGLONG ns_ft(int64_t ns)
{
	LONGLONG t = ns / 100 + 116444736000000000LL;
	return t > 0 ? t : 0;
}

static int do_setattr(struct ydk_share_req *r)
{
	if (!cur->writable)
		return D_EROFS;
	HANDLE h;
	int err = open_path(r->path, FILE_WRITE_ATTRIBUTES | FILE_READ_ATTRIBUTES, &h);
	if (err)
		return err;
	err = check_id(h, r->fileid);
	FILE_BASIC_INFO cur;
	if (err == 0 && !GetFileInformationByHandleEx(h, FileBasicInfo, &cur, sizeof cur))
		err = map_err(GetLastError());
	if (err == 0) {
		/* 0 の欄は変えない */
		FILE_BASIC_INFO bi;
		memset(&bi, 0, sizeof bi);
		if (r->flags & YDK_SHARE_SET_ATIME)
			bi.LastAccessTime.QuadPart = ns_ft(r->attr.atime_ns);
		if (r->flags & YDK_SHARE_SET_MTIME)
			bi.LastWriteTime.QuadPart = ns_ft(r->attr.mtime_ns);
		if (r->flags & YDK_SHARE_SET_BTIME)
			bi.CreationTime.QuadPart = ns_ft(r->attr.btime_ns);
		if (r->flags & (YDK_SHARE_SET_READONLY | YDK_SHARE_SET_HIDDEN)) {
			const DWORD settable = FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM | FILE_ATTRIBUTE_ARCHIVE |
			                       FILE_ATTRIBUTE_TEMPORARY | FILE_ATTRIBUTE_OFFLINE | FILE_ATTRIBUTE_NOT_CONTENT_INDEXED;
			DWORD a = cur.FileAttributes & settable;
			int dir = (cur.FileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
			if ((r->flags & YDK_SHARE_SET_READONLY) && !dir) /* フォルダの読み取り専用は Windows では別の意味 */
				a = (r->attr.flags & YDK_SHARE_A_READONLY) ? (a | FILE_ATTRIBUTE_READONLY) : (a & ~FILE_ATTRIBUTE_READONLY);
			if (r->flags & YDK_SHARE_SET_HIDDEN)
				a = (r->attr.flags & YDK_SHARE_A_HIDDEN) ? (a | FILE_ATTRIBUTE_HIDDEN) : (a & ~FILE_ATTRIBUTE_HIDDEN);
			bi.FileAttributes = a ? a : FILE_ATTRIBUTE_NORMAL;
		}
		if (!SetFileInformationByHandle(h, FileBasicInfo, &bi, sizeof bi)) {
			DWORD e = GetLastError();
			log_err("属性を付ける", e);
			err = map_err(e);
		}
	}
	int e2 = stat_handle(h, &r->attr);
	CloseHandle(h);
	return err ? err : e2;
}

/* FILE_DISPOSITION_INFORMATION_EX と FILE_RENAME_INFORMATION (Flags の形。MinGW の FILE_RENAME_INFO は版で形が変わる) */
#ifndef FILE_RENAME_FLAG_IGNORE_READONLY_ATTRIBUTE
#define FILE_RENAME_FLAG_IGNORE_READONLY_ATTRIBUTE 0x00000040
#endif
#define YDK_FileRenameInformation   10
#define YDK_FileRenameInformationEx 65
typedef struct {
	union {
		BOOLEAN ReplaceIfExists;
		ULONG Flags;
	} u;
	HANDLE RootDirectory;
	ULONG FileNameLength;
	WCHAR FileName[1];
} ydk_rename_info;

static int do_remove(struct ydk_share_req *r, int dir)
{
	if (!cur->writable)
		return D_EROFS;
	if (r->path == NULL || r->path[0] == 0)
		return D_EBUSY; /* 根 */
	HANDLE h;
	int err = open_path(r->path, DELETE | FILE_READ_ATTRIBUTES, &h);
	if (err)
		return err;
	err = check_id(h, r->fileid);
	if (err == 0 && is_dir_handle(h) != dir)
		err = dir ? D_ENOTDIR : D_EPERM;
	if (err == 0) {
		FILE_DISPOSITION_INFO_EX dx;
		dx.Flags = FILE_DISPOSITION_FLAG_DELETE | FILE_DISPOSITION_FLAG_POSIX_SEMANTICS | FILE_DISPOSITION_FLAG_IGNORE_READONLY_ATTRIBUTE;
		DWORD e = 0;
		if (!SetFileInformationByHandle(h, (FILE_INFO_BY_HANDLE_CLASS)21 /* FileDispositionInfoEx (MinGW では版で隠れる) */, &dx, sizeof dx)) {
			e = GetLastError();
			if (e == ERROR_INVALID_PARAMETER || e == ERROR_NOT_SUPPORTED || e == ERROR_INVALID_FUNCTION) {
				/* POSIX の形が使えない (FAT など) */
				FILE_DISPOSITION_INFO di;
				di.DeleteFile = TRUE;
				e = SetFileInformationByHandle(h, FileDispositionInfo, &di, sizeof di) ? 0 : GetLastError();
			}
		}
		if (e) {
			if (e != ERROR_DIR_NOT_EMPTY)
				log_err(dir ? "フォルダを消す" : "消す", e);
			err = map_err(e);
		}
	}
	CloseHandle(h);
	return err;
}

static int do_rename(struct ydk_share_req *r)
{
	if (!cur->writable)
		return D_EROFS;
	if (r->path == NULL || r->path[0] == 0 || r->path2 == NULL || r->path2[0] == 0)
		return D_EBUSY; /* 根 */
	HANDLE h;
	int err = open_path(r->path, DELETE | FILE_READ_ATTRIBUTES | SYNCHRONIZE, &h);
	if (err)
		return err;
	if ((err = check_id(h, r->fileid)) != 0) {
		CloseHandle(h);
		return err;
	}
	char *parent;
	WCHAR *leaf;
	size_t ln;
	err = split_path(r->path2, &parent, &leaf, &ln);
	if (err) {
		CloseHandle(h);
		return err;
	}
	if (refused_at_root(parent, leaf, ln)) {
		free(parent);
		free(leaf);
		CloseHandle(h);
		return D_EACCES;
	}
	HANDLE ph;
	err = open_dir(parent, &ph);
	free(parent);
	if (err == 0) {
		size_t size = offsetof(ydk_rename_info, FileName) + ln * sizeof(WCHAR);
		ydk_rename_info *ri = calloc(1, size + sizeof(WCHAR));
		if (ri == NULL) {
			err = D_EIO;
		} else {
			int excl = (r->flags & YDK_SHARE_F_EXCL) != 0;
			ri->u.Flags = (excl ? 0 : FILE_RENAME_FLAG_REPLACE_IF_EXISTS) | FILE_RENAME_FLAG_POSIX_SEMANTICS |
			              FILE_RENAME_FLAG_IGNORE_READONLY_ATTRIBUTE;
			ri->RootDirectory = ph;
			ri->FileNameLength = (ULONG)(ln * sizeof(WCHAR));
			memcpy(ri->FileName, leaf, ln * sizeof(WCHAR));
			IO_STATUS_BLOCK io;
			NTSTATUS st = NtSetInformationFile(h, &io, ri, (ULONG)size, (FILE_INFORMATION_CLASS)YDK_FileRenameInformationEx);
			if (st == (NTSTATUS)0xC0000003L || st == (NTSTATUS)0xC00000BBL || st == (NTSTATUS)0xC000000DL) {
				/* STATUS_INVALID_INFO_CLASS、NOT_SUPPORTED、INVALID_PARAMETER: POSIX の形が使えない */
				ri->u.Flags = 0;
				ri->u.ReplaceIfExists = excl ? FALSE : TRUE;
				st = NtSetInformationFile(h, &io, ri, (ULONG)size, (FILE_INFORMATION_CLASS)YDK_FileRenameInformation);
			}
			if (!NT_SUCCESS(st)) {
				err = nt_err(st);
				if (err != D_EEXIST)
					log_err("名前を変える", RtlNtStatusToDosError(st));
			}
			free(ri);
		}
		CloseHandle(ph);
	}
	free(leaf);
	CloseHandle(h);
	return err;
}

/* ---- 拡張属性 (名前付きストリーム) ---- */

/* 属性の名前 → ストリームの名前 (「:」 + UTF-16)。「:」「/」「\」と制御文字は断る。*out は free する */
static int xattr_stream(const char *name, WCHAR **out, size_t *n)
{
	*out = NULL;
	*n = 0;
	if (name == NULL || name[0] == 0)
		return D_EINVAL;
	size_t len = strnlen(name, 256);
	if (len > 127)
		return D_ENAMETOOLONG;
	int wn = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, name, (int)len, NULL, 0);
	if (wn <= 0)
		return D_EINVAL;
	WCHAR *w = malloc(((size_t)wn + 2) * sizeof(WCHAR));
	if (w == NULL)
		return D_EIO;
	w[0] = L':';
	MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, name, (int)len, w + 1, wn);
	for (int k = 1; k <= wn; k++) {
		if (w[k] < 0x20 || w[k] == L':' || w[k] == L'\\' || w[k] == L'/') {
			free(w);
			return D_EINVAL;
		}
	}
	w[wn + 1] = 0;
	*out = w;
	*n = (size_t)wn + 1;
	return 0;
}

/* 開いたファイル (base) のストリームを開く (base を根にした相対の名前「:名前」) */
static int open_stream(HANDLE base, const WCHAR *sn, size_t n, ACCESS_MASK access, ULONG disposition, HANDLE *out)
{
	*out = INVALID_HANDLE_VALUE;
	UNICODE_STRING us;
	us.Buffer = (PWSTR)sn;
	us.Length = (USHORT)(n * sizeof(WCHAR));
	us.MaximumLength = us.Length;
	OBJECT_ATTRIBUTES oa;
	InitializeObjectAttributes(&oa, &us, OBJ_CASE_INSENSITIVE, base, NULL);
	IO_STATUS_BLOCK io;
	HANDLE h = INVALID_HANDLE_VALUE;
	NTSTATUS st = NtCreateFile(&h, access | SYNCHRONIZE, &oa, &io, NULL, FILE_ATTRIBUTE_NORMAL,
	    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, disposition, FILE_NON_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT,
	    NULL, 0);
	if (!NT_SUCCESS(st)) {
		if (st == (NTSTATUS)0xC0000034L) /* STATUS_OBJECT_NAME_NOT_FOUND */
			return D_ENOATTR;
		if (st == (NTSTATUS)0xC0000035L) /* STATUS_OBJECT_NAME_COLLISION */
			return D_EEXIST;
		log_err("ストリームを開く", RtlNtStatusToDosError(st));
		return nt_err(st);
	}
	*out = h;
	return 0;
}

/* 拡張属性を変えた後に、元のファイルの更新時刻と最後に触った時刻を前に戻す (APFS では属性で更新時刻は変わらない) */
static void restore_times(HANDLE b, const FILE_BASIC_INFO *before)
{
	FILE_BASIC_INFO bi;
	memset(&bi, 0, sizeof bi);
	bi.LastWriteTime = before->LastWriteTime;
	bi.LastAccessTime = before->LastAccessTime;
	SetFileInformationByHandle(b, FileBasicInfo, &bi, sizeof bi);
}

static int do_getxattr(struct ydk_share_req *r)
{
	r->got = 0;
	r->total = 0;
	HANDLE b;
	int err = open_path(r->path, FILE_READ_ATTRIBUTES, &b);
	if (err)
		return err;
	if ((err = check_id(b, r->fileid)) != 0 || !cur->streams) {
		CloseHandle(b);
		return err ? err : D_ENOATTR;
	}
	WCHAR *sn;
	size_t n;
	if ((err = xattr_stream(r->path2, &sn, &n)) != 0) {
		CloseHandle(b);
		return err;
	}
	HANDLE s;
	err = open_stream(b, sn, n, FILE_READ_DATA | FILE_READ_ATTRIBUTES, FILE_OPEN, &s);
	free(sn);
	if (err == 0) {
		LARGE_INTEGER sz;
		if (!GetFileSizeEx(s, &sz)) {
			err = map_err(GetLastError());
		} else {
			r->total = (uint64_t)sz.QuadPart;
			uint8_t *dst = r->buf;
			uint64_t off = r->off, left = r->buf ? r->len : 0;
			while (left > 0 && off < r->total) {
				DWORD want = left > (16u << 20) ? (16u << 20) : (DWORD)left, got = 0;
				OVERLAPPED ov = {0};
				ov.Offset = (DWORD)off;
				ov.OffsetHigh = (DWORD)(off >> 32);
				if (!ReadFile(s, dst, want, &got, &ov)) {
					DWORD e = GetLastError();
					if (e != ERROR_HANDLE_EOF)
						err = map_err(e);
					break;
				}
				if (got == 0)
					break;
				dst += got;
				off += got;
				left -= got;
				r->got += got;
			}
		}
		CloseHandle(s);
	}
	CloseHandle(b);
	return err;
}

static int do_setxattr(struct ydk_share_req *r)
{
	if (!cur->writable)
		return D_EROFS;
	if (r->len && r->buf == NULL)
		return D_EINVAL;
	HANDLE b;
	int err = open_path(r->path, FILE_READ_ATTRIBUTES | FILE_WRITE_ATTRIBUTES, &b);
	if (err)
		return err;
	if ((err = check_id(b, r->fileid)) != 0 || !cur->streams) {
		CloseHandle(b);
		return err ? err : D_EPERM;
	}
	FILE_BASIC_INFO before;
	int have_before = GetFileInformationByHandleEx(b, FileBasicInfo, &before, sizeof before);
	WCHAR *sn;
	size_t n;
	if ((err = xattr_stream(r->path2, &sn, &n)) != 0) {
		CloseHandle(b);
		return err;
	}
	ULONG disp = (r->flags & YDK_SHARE_X_CONT) ? FILE_OPEN_IF :
	             (r->flags & YDK_SHARE_X_CREATE) ? FILE_CREATE :
	             (r->flags & YDK_SHARE_X_REPLACE) ? FILE_OVERWRITE : FILE_OVERWRITE_IF;
	HANDLE s;
	err = open_stream(b, sn, n, FILE_WRITE_DATA | FILE_READ_ATTRIBUTES, disp, &s);
	free(sn);
	if (err == 0) {
		const uint8_t *src = r->buf;
		uint64_t off = r->off, left = r->len;
		while (left > 0) {
			DWORD want = left > (16u << 20) ? (16u << 20) : (DWORD)left, got = 0;
			OVERLAPPED ov = {0};
			ov.Offset = (DWORD)off;
			ov.OffsetHigh = (DWORD)(off >> 32);
			if (!WriteFile(s, src, want, &got, &ov)) {
				DWORD e = GetLastError();
				log_err("ストリームに書く", e);
				err = map_err(e);
				break;
			}
			if (got == 0) {
				err = D_EIO;
				break;
			}
			src += got;
			off += got;
			left -= got;
		}
		CloseHandle(s);
		if (have_before)
			restore_times(b, &before);
	}
	int e2 = stat_handle(b, &r->attr);
	CloseHandle(b);
	return err ? err : e2;
}

static int do_removexattr(struct ydk_share_req *r)
{
	if (!cur->writable)
		return D_EROFS;
	HANDLE b;
	int err = open_path(r->path, FILE_READ_ATTRIBUTES | FILE_WRITE_ATTRIBUTES, &b);
	if (err)
		return err;
	if ((err = check_id(b, r->fileid)) != 0 || !cur->streams) {
		CloseHandle(b);
		return err ? err : D_ENOATTR;
	}
	FILE_BASIC_INFO before;
	int have_before = GetFileInformationByHandleEx(b, FileBasicInfo, &before, sizeof before);
	WCHAR *sn;
	size_t n;
	if ((err = xattr_stream(r->path2, &sn, &n)) != 0) {
		CloseHandle(b);
		return err;
	}
	HANDLE s;
	err = open_stream(b, sn, n, DELETE | FILE_READ_ATTRIBUTES, FILE_OPEN, &s);
	free(sn);
	if (err == 0) {
		FILE_DISPOSITION_INFO di;
		di.DeleteFile = TRUE;
		if (!SetFileInformationByHandle(s, FileDispositionInfo, &di, sizeof di)) {
			DWORD e = GetLastError();
			log_err("ストリームを消す", e);
			err = map_err(e);
		}
		CloseHandle(s);
		if (have_before)
			restore_times(b, &before);
	}
	int e2 = stat_handle(b, &r->attr);
	CloseHandle(b);
	return err ? err : e2;
}

static int do_listxattr(struct ydk_share_req *r)
{
	r->got = 0;
	HANDLE b;
	int err = open_path(r->path, FILE_READ_ATTRIBUTES, &b);
	if (err)
		return err;
	if ((err = check_id(b, r->fileid)) != 0 || !cur->streams) {
		CloseHandle(b);
		return err;
	}
	size_t cap = 4096;
	uint8_t *sb = NULL;
	for (;;) {
		free(sb);
		sb = malloc(cap);
		if (sb == NULL) {
			CloseHandle(b);
			return D_EIO;
		}
		if (GetFileInformationByHandleEx(b, FileStreamInfo, sb, (DWORD)cap))
			break;
		DWORD e = GetLastError();
		if (e == ERROR_HANDLE_EOF) { /* ストリームが 1 つも無い (フォルダなど) */
			free(sb);
			CloseHandle(b);
			return 0;
		}
		if (e != ERROR_MORE_DATA || cap >= (4u << 20)) {
			free(sb);
			CloseHandle(b);
			return map_err(e);
		}
		cap *= 4;
	}
	CloseHandle(b);
	uint8_t *out = r->buf;
	uint64_t used = 0;
	for (FILE_STREAM_INFO *si = (FILE_STREAM_INFO *)sb;;) {
		/* 「:名前:$DATA」。主のストリームは「::$DATA」 */
		int wn = (int)(si->StreamNameLength / sizeof(WCHAR));
		const WCHAR *w = si->StreamName;
		if (wn > 7 && w[0] == L':' && w[1] != L':' && _wcsnicmp(w + wn - 6, L":$DATA", 6) == 0) {
			char name[512];
			int nb = WideCharToMultiByte(CP_UTF8, 0, w + 1, wn - 7, name, (int)sizeof name - 1, NULL, NULL);
			if (nb > 0 && nb <= 127) {
				if (out != NULL && r->len) {
					if (used + (uint64_t)nb + 1 > r->len) {
						err = D_ERANGE;
						out = NULL; /* 大きさだけ数え続ける */
					} else {
						memcpy(out + used, name, (size_t)nb);
						out[used + (uint64_t)nb] = 0;
					}
				}
				used += (uint64_t)nb + 1;
			}
		}
		if (si->NextEntryOffset == 0)
			break;
		si = (FILE_STREAM_INFO *)((uint8_t *)si + si->NextEntryOffset);
	}
	free(sb);
	r->got = used;
	return err;
}

int32_t hostshare_call(struct ydk_share_req *req)
{
	if (req == NULL || req->share >= nshares)
		return D_ENOTSUP;
	cur = &shares[req->share];
	switch (req->op) {
	case YDK_SHARE_STAT:
		return do_stat(req);
	case YDK_SHARE_READDIR:
		return do_readdir(req);
	case YDK_SHARE_READ:
		return do_read(req);
	case YDK_SHARE_STATFS:
		return do_statfs(req);
	case YDK_SHARE_WRITE:
		return do_write(req);
	case YDK_SHARE_CREATE:
		return do_make(req, 0);
	case YDK_SHARE_MKDIR:
		return do_make(req, 1);
	case YDK_SHARE_REMOVE:
		return do_remove(req, 0);
	case YDK_SHARE_RMDIR:
		return do_remove(req, 1);
	case YDK_SHARE_RENAME:
		return do_rename(req);
	case YDK_SHARE_TRUNCATE:
		return do_truncate(req);
	case YDK_SHARE_SETTIMES:
		return do_setattr(req);
	case YDK_SHARE_GETXATTR:
		return do_getxattr(req);
	case YDK_SHARE_SETXATTR:
		return do_setxattr(req);
	case YDK_SHARE_REMOVEXATTR:
		return do_removexattr(req);
	case YDK_SHARE_LISTXATTR:
		return do_listxattr(req);
	default:
		return D_EINVAL;
	}
}

const char *const *hostshare_names(void)
{
	return nshares ? share_names : NULL;
}

void hostshare_set_local(int on)
{
	share_local = on != 0;
	if (share_local)
		log_line("共有: ローカルのボリュームとして付ける (--share-local。試し)");
}

uint32_t hostshare_count(void)
{
	return nshares;
}

/* ゲストの /Volumes の下の名前として使えるか (APFS は大文字小文字を区別しないので、重なりも大文字小文字を見ずに) */
static int name_ok(const char *nm)
{
	if (nm[0] == 0 || strchr(nm, '/') || strcmp(nm, ".") == 0 || strcmp(nm, "..") == 0 || strlen(nm) > 255)
		return 0;
	for (uint32_t i = 0; i < nshares; i++)
		if (_stricmp(shares[i].name, nm) == 0)
			return 0;
	return 1;
}

/*
 * 共有を 1 つ足す。wpath はフォルダ (ドライブなら「C:\」)。name が NULL か空ならフォルダの最後の名前。
 * need_ntfs なら NTFS でない時は足さずに 1 を返す (ドライブ。ファイル ID と名前付きストリームを NTFS でしか試していない)。
 * 0 (足した)、1 (飛ばした)、-1 (誤り。err に訳)
 */
static int add_share(const WCHAR *wpath, const char *disp, const char *name, int write, int need_ntfs, char *err, size_t errlen)
{
	if (nshares >= YDK_SHARE_MAX) {
		snprintf(err, errlen, "共有は %d 個まで", YDK_SHARE_MAX);
		return -1;
	}
	HANDLE h = CreateFileW(wpath, FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
	    OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
	if (h == INVALID_HANDLE_VALUE) {
		snprintf(err, errlen, "共有のフォルダを開けない: %s (エラー %lu)", disp, (unsigned long)GetLastError());
		return need_ntfs ? 1 : -1;
	}
	FILE_STANDARD_INFO si;
	if (!GetFileInformationByHandleEx(h, FileStandardInfo, &si, sizeof si) || !si.Directory) {
		CloseHandle(h);
		snprintf(err, errlen, "共有がフォルダでない: %s", disp);
		return -1;
	}
	/* ボリュームの種類 (記録に出す。名前付きストリームと POSIX の削除・rename が使えるか) */
	WCHAR fsw[MAX_PATH + 1] = {0};
	DWORD fsflags = 0;
	char fsname[64] = "?";
	if (GetVolumeInformationByHandleW(h, NULL, 0, NULL, NULL, &fsflags, fsw, MAX_PATH + 1))
		WideCharToMultiByte(CP_UTF8, 0, fsw, -1, fsname, (int)sizeof fsname, NULL, NULL);
	if (need_ntfs && strcmp(fsname, "NTFS") != 0) {
		CloseHandle(h);
		log_line("共有: %s は %s なので見せない (今は NTFS だけ)", disp, fsname);
		return 1;
	}
	struct share *s = &shares[nshares];
	memset(s, 0, sizeof *s);
	DWORD n = GetFinalPathNameByHandleW(h, NULL, 0, FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
	s->root = malloc(((size_t)n + 1) * sizeof(WCHAR));
	if (s->root == NULL || GetFinalPathNameByHandleW(h, s->root, n + 1, FILE_NAME_NORMALIZED | VOLUME_NAME_DOS) == 0) {
		CloseHandle(h);
		free(s->root);
		snprintf(err, errlen, "共有のフォルダの本当のパスを得られない: %s", disp);
		return -1;
	}
	CloseHandle(h);
	s->writable = write != 0;
	s->streams = (fsflags & FILE_NAMED_STREAMS) != 0;
	s->root_len = wcslen(s->root);
	while (s->root_len > 0 && s->root[s->root_len - 1] == L'\\')
		s->root[--s->root_len] = 0;
	if (name && *name) {
		snprintf(s->name, sizeof s->name, "%s", name);
	} else {
		const WCHAR *last = wcsrchr(s->root, L'\\');
		last = last ? last + 1 : s->root;
		if (WideCharToMultiByte(CP_UTF8, 0, last, -1, s->name, (int)sizeof s->name, NULL, NULL) <= 0)
			snprintf(s->name, sizeof s->name, "Host");
	}
	if (!name_ok(s->name)) {
		snprintf(err, errlen, "共有に使えない名前か、重なる名前: %s", s->name);
		free(s->root);
		return -1;
	}
	share_names[nshares] = s->name;
	nshares++;
	share_names[nshares] = NULL;
	char rp[1024];
	WideCharToMultiByte(CP_UTF8, 0, s->root, -1, rp, (int)sizeof rp, NULL, NULL);
	log_line("共有 %u: %s をゲストの /Volumes/%s に見せる (%s。ファイルシステム %s、名前付きストリーム %s、POSIX の削除と rename %s)",
	    nshares - 1, rp, s->name, s->writable ? "読み書き" : "読むだけ", fsname, s->streams ? "あり" : "なし",
	    (fsflags & 0x00000400) ? "あり" : "なし"); /* FILE_SUPPORTS_POSIX_UNLINK_RENAME */
	return 0;
}

int hostshare_add(const char *dir, const char *name, int write, char *err, size_t errlen)
{
	/* フォルダ (UTF-8 か ANSI。ydkd-xnu の引数は CP_ACP で来る) */
	int wn = MultiByteToWideChar(CP_ACP, 0, dir, -1, NULL, 0);
	if (wn <= 0) {
		snprintf(err, errlen, "--share のフォルダの名前を読めない");
		return -1;
	}
	WCHAR *wd = malloc((size_t)wn * sizeof(WCHAR));
	if (wd == NULL)
		return -1;
	MultiByteToWideChar(CP_ACP, 0, dir, -1, wd, wn);
	int r = add_share(wd, dir, name, write, 0, err, errlen);
	free(wd);
	return r < 0 ? -1 : 0;
}

int hostshare_add_a64(const char *dir, char *err, size_t errlen)
{
	if (hostshare_add(dir, YDK_A64_SHARE, 0, err, errlen) < 0)
		return -1;
	shares[nshares - 1].hidden = 1;
	return 0;
}

static int letter_in(const char *list, char c)
{
	for (const char *p = list; p && *p; p++)
		if ((*p & ~0x20) == (c & ~0x20))
			return 1;
	return 0;
}

int hostshare_add_drives(const char *skip, const char *write, char *err, size_t errlen)
{
	DWORD mask = GetLogicalDrives();
	for (int i = 0; i < 26; i++) {
		if (!(mask & (1u << i)))
			continue;
		char c = (char)('A' + i);
		char disp[4] = {c, ':', '\\', 0};
		WCHAR wp[4] = {(WCHAR)c, L':', L'\\', 0};
		if (letter_in(skip, c)) {
			log_line("共有: %s は外す一覧 (--share-drives-skip) にあるので見せない", disp);
			continue;
		}
		UINT type = GetDriveTypeW(wp);
		if (type != DRIVE_FIXED && type != DRIVE_RAMDISK) {
			log_line("共有: %s は固定のディスクでも RAM ディスクでもない (種類 %u) ので見せない", disp, type);
			continue;
		}
		char nm[2] = {c, 0};
		char e2[256] = "";
		int r = add_share(wp, disp, nm, letter_in(write, c), 1, e2, sizeof e2);
		if (r < 0) {
			snprintf(err, errlen, "%s", e2);
			return -1;
		}
		if (r > 0 && e2[0])
			log_line("共有: %s", e2);
	}
	for (const char *p = write; p && *p; p++) {
		int found = 0;
		for (uint32_t k = 0; k < nshares; k++)
			if (shares[k].name[0] && shares[k].name[1] == 0 && (shares[k].name[0] & ~0x20) == (*p & ~0x20))
				found = 1;
		if (!found && *p != ',' && *p != ' ')
			log_line("共有: --share-drives-write の %c: は見せていないドライブ", *p);
	}
	return 0;
}