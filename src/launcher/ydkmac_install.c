/* SPDX-License-Identifier: MIT */
/*
 * ydkmac_install.c: Python / PowerShell / 7-Zip に依存しない純 C の macOS IPSW 新規インストーラー。
 * WinHTTP + Windows CNG (BCrypt) + 内蔵 Inflate / P-256 HPKE / ZIP64 / XML Plist / GPT / USTAR / APFS / Recovery 直接駆動。
 */
#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winhttp.h>
#include <winioctl.h>
#include <bcrypt.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdarg.h>
#include <wchar.h>
#include <ctype.h>
#include "apfs.h"
#include "ydkmac_install.h"

#ifndef FSCTL_SET_SPARSE
#define FSCTL_SET_SPARSE CTL_CODE(FILE_DEVICE_FILE_SYSTEM, 49, METHOD_BUFFERED, FILE_SPECIAL_ACCESS)
#endif

#ifndef BCRYPT_CHAIN_MODE_GCM
#define BCRYPT_CHAIN_MODE_GCM L"ChainingModeGCM"
#endif

/* --- 共通ユーティリティ --- */

static int file_exists_w(const wchar_t *p)
{
	DWORD a = GetFileAttributesW(p);
	return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}

static int dir_exists_w(const wchar_t *p)
{
	DWORD a = GetFileAttributesW(p);
	return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
}

static uint64_t file_size_w(const wchar_t *p)
{
	WIN32_FILE_ATTRIBUTE_DATA d;
	if (!GetFileAttributesExW(p, GetFileExInfoStandard, &d))
		return 0;
	return ((uint64_t)d.nFileSizeHigh << 32) | d.nFileSizeLow;
}

static void mkdirs_w(const wchar_t *dir)
{
	wchar_t tmp[MAX_PATH];
	wcsncpy(tmp, dir, MAX_PATH - 1);
	tmp[MAX_PATH - 1] = 0;
	for (wchar_t *p = tmp + 3; *p; p++) {
		if (*p == L'\\' || *p == L'/') {
			wchar_t ch = *p;
			*p = 0;
			CreateDirectoryW(tmp, NULL);
			*p = ch;
		}
	}
	CreateDirectoryW(tmp, NULL);
}

static void utf8_to_wide(const char *s, wchar_t *out, size_t cap)
{
	if (!cap)
		return;
	out[0] = 0;
	if (!s || !s[0])
		return;
	MultiByteToWideChar(CP_UTF8, 0, s, -1, out, (int)cap);
	out[cap - 1] = 0;
}

static void wide_to_utf8(const wchar_t *s, char *out, size_t cap)
{
	if (!cap)
		return;
	out[0] = 0;
	if (!s || !s[0])
		return;
	WideCharToMultiByte(CP_UTF8, 0, s, -1, out, (int)cap, NULL, NULL);
	out[cap - 1] = 0;
}

static int is_cancelled(volatile LONG *cancel)
{
	return cancel && InterlockedCompareExchange(cancel, 0, 0) != 0;
}

static void emit(ydki_cb_t cb, void *ctx, int step, int pct, const wchar_t *headline, const wchar_t *detail, const wchar_t *log_fmt, ...)
{
	if (!cb)
		return;
	struct ydki_progress p;
	memset(&p, 0, sizeof p);
	p.step = step;
	p.total_steps = YDKI_STEP_COUNT;
	p.pct = pct;
	if (headline)
		wcsncpy(p.headline, headline, 159);
	if (detail)
		wcsncpy(p.detail, detail, 255);
	if (log_fmt && log_fmt[0]) {
		va_list ap;
		va_start(ap, log_fmt);
		_vsnwprintf(p.log_line, 511, log_fmt, ap);
		va_end(ap);
	}
	cb(&p, ctx);
}

static uint16_t rd16(const uint8_t *p) { return (uint16_t)(p[0] | (uint16_t)p[1] << 8); }
static uint32_t rd32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static uint64_t rd64(const uint8_t *p) { return (uint64_t)rd32(p) | (uint64_t)rd32(p + 4) << 32; }
static void wr32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24); }
static void wr64(uint8_t *p, uint64_t v) { wr32(p, (uint32_t)v); wr32(p + 4, (uint32_t)(v >> 32)); }

static uint32_t crc32_calc(const uint8_t *buf, size_t len)
{
	static uint32_t tab[256];
	static int inited = 0;
	if (!inited) {
		for (uint32_t i = 0; i < 256; i++) {
			uint32_t c = i;
			for (int k = 0; k < 8; k++)
				c = (c & 1) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
			tab[i] = c;
		}
		inited = 1;
	}
	uint32_t c = 0xFFFFFFFFu;
	for (size_t i = 0; i < len; i++)
		c = tab[(c ^ buf[i]) & 0xFFu] ^ (c >> 8);
	return c ^ 0xFFFFFFFFu;
}

static void rand_uuid_le(uint8_t u[16])
{
	if (BCryptGenRandom(NULL, u, 16, BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0) {
		DWORD t = GetTickCount();
		for (int i = 0; i < 16; i++)
			u[i] = (uint8_t)((t >> ((i & 3) * 8)) ^ (i * 37 + 13));
	}
	u[7] = (uint8_t)((u[7] & 0x0F) | 0x40);
	u[8] = (uint8_t)((u[8] & 0x3F) | 0x80);
}

static int copy_tree_w(const wchar_t *src, const wchar_t *dst)
{
	if (!CreateDirectoryW(dst, NULL) && GetLastError() != ERROR_ALREADY_EXISTS)
		return -1;
	wchar_t pat[MAX_PATH + 8];
	swprintf(pat, sizeof pat / sizeof pat[0], L"%ls\\*", src);
	WIN32_FIND_DATAW fd;
	HANDLE h = FindFirstFileW(pat, &fd);
	if (h == INVALID_HANDLE_VALUE)
		return -1;
	int r = 0;
	do {
		if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L".."))
			continue;
		wchar_t s[MAX_PATH], d[MAX_PATH];
		swprintf(s, MAX_PATH, L"%ls\\%ls", src, fd.cFileName);
		swprintf(d, MAX_PATH, L"%ls\\%ls", dst, fd.cFileName);
		if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
			r |= copy_tree_w(s, d);
		else if (!CopyFileW(s, d, FALSE))
			r = -1;
	} while (FindNextFileW(h, &fd));
	FindClose(h);
	return r;
}

static int copy_sparse_file_w(const wchar_t *src, const wchar_t *dst)
{
	HANDLE hs = CreateFileW(src, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, NULL);
	if (hs == INVALID_HANDLE_VALUE)
		return -1;
	LARGE_INTEGER fsz = {0};
	if (!GetFileSizeEx(hs, &fsz)) {
		CloseHandle(hs);
		return -1;
	}
	HANDLE hd = CreateFileW(dst, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
	if (hd == INVALID_HANDLE_VALUE) {
		CloseHandle(hs);
		return -1;
	}
	DWORD ret = 0;
	DeviceIoControl(hd, FSCTL_SET_SPARSE, NULL, 0, NULL, 0, &ret, NULL);
	const size_t CH = 4u << 20;
	uint8_t *buf = malloc(CH);
	int ok = buf != NULL;
	uint64_t pos = 0;
	while (ok && pos < (uint64_t)fsz.QuadPart) {
		DWORD want = (DWORD)((uint64_t)fsz.QuadPart - pos > CH ? CH : (uint64_t)fsz.QuadPart - pos);
		DWORD got = 0;
		if (!ReadFile(hs, buf, want, &got, NULL) || got == 0) {
			ok = 0;
			break;
		}
		int nonzero = 0;
		for (DWORD i = 0; i < got; i++)
			if (buf[i]) {
				nonzero = 1;
				break;
			}
		if (nonzero) {
			LARGE_INTEGER li = {.QuadPart = (LONGLONG)pos};
			DWORD w = 0;
			if (!SetFilePointerEx(hd, li, NULL, FILE_BEGIN) || !WriteFile(hd, buf, got, &w, NULL) || w != got) {
				ok = 0;
				break;
			}
		}
		pos += got;
	}
	if (ok) {
		if (!SetFilePointerEx(hd, fsz, NULL, FILE_BEGIN) || !SetEndOfFile(hd))
			ok = 0;
	}
	free(buf);
	CloseHandle(hs);
	CloseHandle(hd);
	if (!ok)
		DeleteFileW(dst);
	return ok ? 0 : -1;
}

/* --- WinHTTP 通信 --- */

static HINTERNET http_open_session(void)
{
	HINTERNET s = WinHttpOpen(L"curl/8.0", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
	if (!s)
		s = WinHttpOpen(L"curl/8.0", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
	if (s) {
		WinHttpSetTimeouts(s, 30000, 30000, 60000, 120000);
		DWORD pol = WINHTTP_OPTION_REDIRECT_POLICY_ALWAYS;
		WinHttpSetOption(s, WINHTTP_OPTION_REDIRECT_POLICY, &pol, sizeof pol);
	}
	return s;
}

static int http_crack(const wchar_t *url, wchar_t *host, size_t hcap, INTERNET_PORT *port, int *is_https, wchar_t *path, size_t pcap)
{
	URL_COMPONENTS uc;
	memset(&uc, 0, sizeof uc);
	uc.dwStructSize = sizeof uc;
	uc.lpszHostName = host;
	uc.dwHostNameLength = (DWORD)hcap;
	uc.lpszUrlPath = path;
	uc.dwUrlPathLength = (DWORD)pcap;
	if (!WinHttpCrackUrl(url, 0, 0, &uc))
		return -1;
	*port = uc.nPort;
	*is_https = (uc.nScheme == INTERNET_SCHEME_HTTPS);
	return 0;
}

static int http_get_all(HINTERNET sess, const wchar_t *url, uint8_t **out_buf, size_t *out_len, volatile LONG *cancel, wchar_t *err, size_t errcap)
{
	wchar_t host[256], path[1024];
	INTERNET_PORT port = 443;
	int https = 1;
	if (http_crack(url, host, 256, &port, &https, path, 1024) < 0) {
		swprintf(err, errcap, L"URL の形式が正しくありません");
		return -1;
	}
	HINTERNET conn = WinHttpConnect(sess, host, port, 0);
	if (!conn) {
		swprintf(err, errcap, L"サーバーへ接続できませんでした (%lu)", GetLastError());
		return -1;
	}
	HINTERNET req = WinHttpOpenRequest(conn, L"GET", path, NULL, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, https ? WINHTTP_FLAG_SECURE : 0);
	if (!req) {
		CloseHandle(conn);
		swprintf(err, errcap, L"HTTP リクエストを作成できませんでした (%lu)", GetLastError());
		return -1;
	}
	int ok = WinHttpSendRequest(req, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) && WinHttpReceiveResponse(req, NULL);
	DWORD status = 0, slen = sizeof status;
	if (ok)
		WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, NULL, &status, &slen, NULL);
	if (!ok || status < 200 || status >= 300) {
		DWORD le = GetLastError();
		WinHttpCloseHandle(req);
		WinHttpCloseHandle(conn);
		swprintf(err, errcap, L"サーバーからの応答に失敗しました (HTTP %lu / エラー %lu)", status, le);
		return -1;
	}
	size_t cap = 65536, len = 0;
	uint8_t *buf = malloc(cap);
	if (!buf) {
		WinHttpCloseHandle(req);
		WinHttpCloseHandle(conn);
		swprintf(err, errcap, L"メモリを確保できませんでした");
		return -1;
	}
	for (;;) {
		if (is_cancelled(cancel)) {
			free(buf);
			WinHttpCloseHandle(req);
			WinHttpCloseHandle(conn);
			return 1;
		}
		DWORD avail = 0;
		if (!WinHttpQueryDataAvailable(req, &avail))
			break;
		if (avail == 0)
			break;
		if (len + avail + 1 > cap) {
			while (len + avail + 1 > cap)
				cap *= 2;
			uint8_t *nb = realloc(buf, cap);
			if (!nb) {
				free(buf);
				WinHttpCloseHandle(req);
				WinHttpCloseHandle(conn);
				swprintf(err, errcap, L"メモリを確保できませんでした");
				return -1;
			}
			buf = nb;
		}
		DWORD got = 0;
		if (!WinHttpReadData(req, buf + len, avail, &got))
			break;
		if (got == 0)
			break;
		len += got;
	}
	buf[len] = 0;
	WinHttpCloseHandle(req);
	WinHttpCloseHandle(conn);
	*out_buf = buf;
	*out_len = len;
	return 0;
}

static int http_head_size(HINTERNET sess, const wchar_t *url, uint64_t *out_size, wchar_t *err, size_t errcap)
{
	wchar_t host[256], path[1024];
	INTERNET_PORT port = 443;
	int https = 1;
	if (http_crack(url, host, 256, &port, &https, path, 1024) < 0) {
		swprintf(err, errcap, L"IPSW の URL が正しくありません");
		return -1;
	}
	HINTERNET conn = WinHttpConnect(sess, host, port, 0);
	if (!conn) {
		swprintf(err, errcap, L"Apple サーバーへ接続できませんでした (%lu)", GetLastError());
		return -1;
	}
	HINTERNET req = WinHttpOpenRequest(conn, L"HEAD", path, NULL, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, https ? WINHTTP_FLAG_SECURE : 0);
	if (!req) {
		WinHttpCloseHandle(conn);
		swprintf(err, errcap, L"HTTP HEAD リクエストの作成に失敗しました");
		return -1;
	}
	int ok = WinHttpSendRequest(req, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) && WinHttpReceiveResponse(req, NULL);
	DWORD status = 0, slen = sizeof status;
	wchar_t cl[64] = L"";
	DWORD clen = sizeof cl;
	if (ok) {
		WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, NULL, &status, &slen, NULL);
		WinHttpQueryHeaders(req, WINHTTP_QUERY_CONTENT_LENGTH, NULL, cl, &clen, NULL);
	}
	WinHttpCloseHandle(req);
	WinHttpCloseHandle(conn);
	if (!ok || status < 200 || status >= 300 || !cl[0]) {
		swprintf(err, errcap, L"IPSW ファイルのサイズを取得できませんでした (HTTP %lu)", status);
		return -1;
	}
	*out_size = _wcstoui64(cl, NULL, 10);
	return 0;
}

static int http_range_into(HINTERNET sess, const wchar_t *url, uint64_t off, size_t len, uint8_t *dst, volatile LONG *cancel,
			   volatile LONG64 *progress_bytes, wchar_t *err, size_t errcap)
{
	wchar_t host[256], path[1024], hdr[128];
	INTERNET_PORT port = 443;
	int https = 1;
	if (http_crack(url, host, 256, &port, &https, path, 1024) < 0) {
		if (err)
			swprintf(err, errcap, L"URL 解析に失敗しました");
		return -1;
	}
	swprintf(hdr, 128, L"Range: bytes=%llu-%llu\r\n", (unsigned long long)off, (unsigned long long)(off + len - 1));

	for (int attempt = 0; attempt < 5; attempt++) {
		if (is_cancelled(cancel))
			return 1;
		HINTERNET conn = WinHttpConnect(sess, host, port, 0);
		if (!conn) {
			Sleep((DWORD)(1500 * (attempt + 1)));
			continue;
		}
		HINTERNET req = WinHttpOpenRequest(conn, L"GET", path, NULL, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
						   https ? WINHTTP_FLAG_SECURE : 0);
		if (!req) {
			WinHttpCloseHandle(conn);
			Sleep((DWORD)(1500 * (attempt + 1)));
			continue;
		}
		size_t got_total = 0;
		int ok = WinHttpSendRequest(req, hdr, (DWORD)-1, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) && WinHttpReceiveResponse(req, NULL);
		DWORD status = 0, slen = sizeof status;
		if (ok)
			WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, NULL, &status, &slen, NULL);
		if (ok && status == 206) {
			while (got_total < len) {
				if (is_cancelled(cancel)) {
					WinHttpCloseHandle(req);
					WinHttpCloseHandle(conn);
					return 1;
				}
				DWORD want = (DWORD)((len - got_total) > 262144 ? 262144 : (len - got_total));
				DWORD got = 0;
				if (!WinHttpReadData(req, dst + got_total, want, &got) || got == 0)
					break;
				got_total += got;
				if (progress_bytes)
					InterlockedAdd64(progress_bytes, (LONG64)got);
			}
		}
		WinHttpCloseHandle(req);
		WinHttpCloseHandle(conn);
		if (got_total == len)
			return 0;
		if (progress_bytes && got_total > 0)
			InterlockedAdd64(progress_bytes, -(LONG64)got_total);
		Sleep((DWORD)(1500 * (attempt + 1)));
	}
	if (err)
		swprintf(err, errcap, L"ダウンロードが途中で中断されました (位置 %llu)", (unsigned long long)off);
	return -1;
}

/* --- 自前 RFC 1951 Raw Inflate (外部 zlib 依存なし) --- */

struct bitr {
	const uint8_t *p, *end;
	uint32_t buf;
	int nbits;
};

static uint32_t br_bits(struct bitr *b, int n)
{
	while (b->nbits < n) {
		if (b->p < b->end)
			b->buf |= (uint32_t)(*b->p++) << b->nbits;
		b->nbits += 8;
	}
	uint32_t v = b->buf & ((1u << n) - 1u);
	b->buf >>= n;
	b->nbits -= n;
	return v;
}

struct huff {
	uint16_t cnt[16];
	uint16_t sym[320];
};

static int huff_build(struct huff *h, const uint8_t *lens, int n)
{
	memset(h->cnt, 0, sizeof h->cnt);
	for (int i = 0; i < n; i++) {
		if (lens[i] > 15)
			return -1;
		h->cnt[lens[i]]++;
	}
	uint16_t offs[16];
	offs[1] = 0;
	for (int i = 1; i < 15; i++)
		offs[i + 1] = (uint16_t)(offs[i] + h->cnt[i]);
	for (int i = 0; i < n; i++)
		if (lens[i])
			h->sym[offs[lens[i]]++] = (uint16_t)i;
	return 0;
}

static int huff_dec(struct bitr *b, const struct huff *h)
{
	int code = 0, first = 0, idx = 0;
	for (int len = 1; len <= 15; len++) {
		code |= (int)br_bits(b, 1);
		int c = h->cnt[len];
		if (code - c < first)
			return h->sym[idx + (code - first)];
		idx += c;
		first = (first + c) << 1;
		code <<= 1;
	}
	return -1;
}

static int inflate_raw(const uint8_t *in, size_t in_len, uint8_t *out, size_t out_cap, size_t *out_len)
{
	static const uint16_t lbase[29] = {3,  4,  5,  6,  7,  8,  9,  10, 11,  13,  15,  17,  19,  23, 27,
					   31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
	static const uint8_t lextra[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
	static const uint16_t dbase[30] = {1,   2,   3,   4,   5,   7,    9,    13,   17,   25,   33,   49,   65,    97,    129,
					   193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577};
	static const uint8_t dextra[30] = {0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};
	static const uint8_t clord[19] = {16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};

	struct bitr b = {in, in + in_len, 0, 0};
	size_t op = 0;
	for (;;) {
		int last = (int)br_bits(&b, 1);
		int type = (int)br_bits(&b, 2);
		if (type == 0) {
			b.buf = 0;
			b.nbits = 0;
			if (b.end - b.p < 4)
				return -1;
			uint16_t len = rd16(b.p), nlen = rd16(b.p + 2);
			b.p += 4;
			if ((uint16_t)(len ^ 0xFFFFu) != nlen || (size_t)(b.end - b.p) < len || op + len > out_cap)
				return -1;
			memcpy(out + op, b.p, len);
			b.p += len;
			op += len;
		} else if (type == 1 || type == 2) {
			struct huff lh, dh;
			uint8_t llens[288], dlens[32];
			if (type == 1) {
				int i = 0;
				for (; i < 144; i++)
					llens[i] = 8;
				for (; i < 256; i++)
					llens[i] = 9;
				for (; i < 280; i++)
					llens[i] = 7;
				for (; i < 288; i++)
					llens[i] = 8;
				for (i = 0; i < 32; i++)
					dlens[i] = 5;
			} else {
				int hlit = (int)br_bits(&b, 5) + 257;
				int hdist = (int)br_bits(&b, 5) + 1;
				int hclen = (int)br_bits(&b, 4) + 4;
				if (hlit > 286 || hdist > 30)
					return -1;
				uint8_t clens[19] = {0};
				for (int i = 0; i < hclen; i++)
					clens[clord[i]] = (uint8_t)br_bits(&b, 3);
				struct huff ch;
				if (huff_build(&ch, clens, 19) < 0)
					return -1;
				uint8_t all[320];
				int idx = 0, tot = hlit + hdist;
				while (idx < tot) {
					int s = huff_dec(&b, &ch);
					if (s < 0)
						return -1;
					if (s < 16) {
						all[idx++] = (uint8_t)s;
					} else {
						int rep = 0;
						uint8_t val = 0;
						if (s == 16) {
							if (idx == 0)
								return -1;
							val = all[idx - 1];
							rep = 3 + (int)br_bits(&b, 2);
						} else if (s == 17) {
							rep = 3 + (int)br_bits(&b, 3);
						} else {
							rep = 11 + (int)br_bits(&b, 7);
						}
						if (idx + rep > tot)
							return -1;
						while (rep--)
							all[idx++] = val;
					}
				}
				memcpy(llens, all, (size_t)hlit);
				memcpy(dlens, all + hlit, (size_t)hdist);
				if (huff_build(&lh, llens, hlit) < 0 || huff_build(&dh, dlens, hdist) < 0)
					return -1;
			}
			if (type == 1) {
				huff_build(&lh, llens, 288);
				huff_build(&dh, dlens, 32);
			}
			for (;;) {
				int s = huff_dec(&b, &lh);
				if (s < 0)
					return -1;
				if (s < 256) {
					if (op >= out_cap)
						return -1;
					out[op++] = (uint8_t)s;
				} else if (s == 256) {
					break;
				} else {
					s -= 257;
					if (s >= 29)
						return -1;
					size_t mlen = (size_t)lbase[s] + br_bits(&b, lextra[s]);
					int ds = huff_dec(&b, &dh);
					if (ds < 0 || ds >= 30)
						return -1;
					size_t dist = (size_t)dbase[ds] + br_bits(&b, dextra[ds]);
					if (dist == 0 || dist > op || op + mlen > out_cap)
						return -1;
					for (size_t k = 0; k < mlen; k++, op++)
						out[op] = out[op - dist];
				}
			}
		} else {
			return -1;
		}
		if (last)
			break;
	}
	if (out_len)
		*out_len = op;
	return 0;
}

/* --- P-256 楕円曲線演算 + HPKE (RFC 9180 Base Mode: DHKEM P-256 / HKDF-SHA256 / AES-256-GCM) --- */

typedef struct {
	uint64_t w[4]; /* little-endian 256-bit */
} u256;

static const u256 P256_P = {{0xFFFFFFFFFFFFFFFFull, 0x00000000FFFFFFFFull, 0x0000000000000000ull, 0xFFFFFFFF00000001ull}};
static const u256 P256_GX = {{0xF4A13945D898C296ull, 0x77037D812DEB33A0ull, 0xF8BCE6E563A440F2ull, 0x6B17D1F2E12C4247ull}};
static const u256 P256_GY = {{0xCBB6406837BF51F5ull, 0x2BCE33576B315ECEull, 0x8EE7EB4A7C0F9E16ull, 0x4FE342E2FE1A7F9Bull}};

static int u256_cmp(const u256 *a, const u256 *b)
{
	for (int i = 3; i >= 0; i--)
		if (a->w[i] != b->w[i])
			return a->w[i] < b->w[i] ? -1 : 1;
	return 0;
}

static int u256_is_zero(const u256 *a) { return (a->w[0] | a->w[1] | a->w[2] | a->w[3]) == 0; }

static void u256_from_be(u256 *r, const uint8_t b[32])
{
	for (int i = 0; i < 4; i++) {
		uint64_t v = 0;
		for (int j = 0; j < 8; j++)
			v = (v << 8) | b[(3 - i) * 8 + j];
		r->w[i] = v;
	}
}

static void u256_to_be(uint8_t b[32], const u256 *a)
{
	for (int i = 0; i < 4; i++) {
		uint64_t v = a->w[3 - i];
		for (int j = 7; j >= 0; j--) {
			b[i * 8 + j] = (uint8_t)(v & 0xFF);
			v >>= 8;
		}
	}
}

static uint64_t u256_add_raw(u256 *r, const u256 *a, const u256 *b)
{
	unsigned __int128 c = 0;
	for (int i = 0; i < 4; i++) {
		c = (unsigned __int128)a->w[i] + b->w[i] + c;
		r->w[i] = (uint64_t)c;
		c >>= 64;
	}
	return (uint64_t)c;
}

static uint64_t u256_sub_raw(u256 *r, const u256 *a, const u256 *b)
{
	unsigned __int128 br = 0;
	for (int i = 0; i < 4; i++) {
		unsigned __int128 av = a->w[i], bv = (unsigned __int128)b->w[i] + br;
		r->w[i] = (uint64_t)(av - bv);
		br = av < bv ? 1 : 0;
	}
	return (uint64_t)br;
}

static void fp_add(u256 *r, const u256 *a, const u256 *b)
{
	uint64_t c = u256_add_raw(r, a, b);
	if (c || u256_cmp(r, &P256_P) >= 0)
		u256_sub_raw(r, r, &P256_P);
}

static void fp_sub(u256 *r, const u256 *a, const u256 *b)
{
	if (u256_sub_raw(r, a, b))
		u256_add_raw(r, r, &P256_P);
}

/* 512-bit 積を P-256 の NIST 還元式で mod P へ落とす */
static void fp_mul(u256 *r, const u256 *a, const u256 *b)
{
	uint64_t t[8] = {0};
	for (int i = 0; i < 4; i++) {
		unsigned __int128 c = 0;
		for (int j = 0; j < 4; j++) {
			c += (unsigned __int128)a->w[i] * b->w[j] + t[i + j];
			t[i + j] = (uint64_t)c;
			c >>= 64;
		}
		t[i + 4] = (uint64_t)c;
	}
	/* 32-bit ワード配列 c[0..15] として NIST FIPS 186-4 P-256 還元 */
	uint32_t c[16];
	for (int i = 0; i < 8; i++) {
		c[2 * i] = (uint32_t)t[i];
		c[2 * i + 1] = (uint32_t)(t[i] >> 32);
	}
	int64_t s[8];
	s[0] = (int64_t)c[0] + c[8] + c[9] - c[11] - c[12] - c[13] - c[14];
	s[1] = (int64_t)c[1] + c[9] + c[10] - c[12] - c[13] - c[14] - c[15];
	s[2] = (int64_t)c[2] + c[10] + c[11] - c[13] - c[14] - c[15];
	s[3] = (int64_t)c[3] + 2LL * c[11] + 2LL * c[12] + c[13] - c[15] - c[8] - c[9];
	s[4] = (int64_t)c[4] + 2LL * c[12] + 2LL * c[13] + c[14] - c[9] - c[10];
	s[5] = (int64_t)c[5] + 2LL * c[13] + 2LL * c[14] + c[15] - c[10] - c[11];
	s[6] = (int64_t)c[6] + 3LL * c[14] + 2LL * c[15] + c[13] - c[8] - c[9];
	s[7] = (int64_t)c[7] + 3LL * c[15] + c[8] - c[10] - c[11] - c[12] - c[13];
	/* キャリー伝播 (2 周で 256-bit + 小さい符号付きオーバーフローに収まる) */
	for (int pass = 0; pass < 3; pass++) {
		int64_t carry = 0;
		for (int i = 0; i < 8; i++) {
			s[i] += carry;
			carry = s[i] >> 32;
			s[i] &= 0xFFFFFFFFLL;
		}
		/* carry * 2^256 ≡ carry * (2^224 - 2^192 - 2^96 + 1) mod P */
		if (carry != 0) {
			s[0] += carry;
			s[3] -= carry;
			s[6] -= carry;
			s[7] += carry;
		}
	}
	int64_t carry = 0;
	for (int i = 0; i < 8; i++) {
		s[i] += carry;
		carry = s[i] >> 32;
		s[i] &= 0xFFFFFFFFLL;
	}
	for (int i = 0; i < 4; i++)
		r->w[i] = (uint64_t)(uint32_t)s[2 * i] | ((uint64_t)(uint32_t)s[2 * i + 1] << 32);
	while (carry < 0) {
		if (u256_add_raw(r, r, &P256_P))
			carry++;
	}
	while (carry > 0) {
		if (u256_sub_raw(r, r, &P256_P))
			carry--;
	}
	while (u256_cmp(r, &P256_P) >= 0)
		u256_sub_raw(r, r, &P256_P);
}

static void fp_sqr(u256 *r, const u256 *a) { fp_mul(r, a, a); }

/* Fermat の小定理: a^(P-2) mod P */
static void fp_inv(u256 *r, const u256 *a)
{
	u256 e = P256_P;
	e.w[0] -= 2;
	u256 res = {{1, 0, 0, 0}}, base = *a;
	for (int i = 0; i < 256; i++) {
		if ((e.w[i >> 6] >> (i & 63)) & 1)
			fp_mul(&res, &res, &base);
		fp_sqr(&base, &base);
	}
	*r = res;
}

typedef struct {
	u256 x, y;
	int inf;
} ec_pt;

static void ec_add(ec_pt *r, const ec_pt *a, const ec_pt *b)
{
	if (a->inf) {
		*r = *b;
		return;
	}
	if (b->inf) {
		*r = *a;
		return;
	}
	u256 lam, t1, t2;
	if (u256_cmp(&a->x, &b->x) == 0) {
		fp_add(&t1, &a->y, &b->y);
		if (u256_is_zero(&t1)) {
			r->inf = 1;
			return;
		}
		/* lam = (3*x^2 - 3) / (2*y) */
		fp_sqr(&t1, &a->x);
		fp_add(&t2, &t1, &t1);
		fp_add(&t1, &t2, &t1);
		u256 three = {{3, 0, 0, 0}};
		fp_sub(&t1, &t1, &three);
		fp_add(&t2, &a->y, &a->y);
		fp_inv(&t2, &t2);
		fp_mul(&lam, &t1, &t2);
	} else {
		fp_sub(&t1, &b->y, &a->y);
		fp_sub(&t2, &b->x, &a->x);
		fp_inv(&t2, &t2);
		fp_mul(&lam, &t1, &t2);
	}
	u256 rx, ry;
	fp_sqr(&rx, &lam);
	fp_sub(&rx, &rx, &a->x);
	fp_sub(&rx, &rx, &b->x);
	fp_sub(&t1, &a->x, &rx);
	fp_mul(&ry, &lam, &t1);
	fp_sub(&ry, &ry, &a->y);
	r->x = rx;
	r->y = ry;
	r->inf = 0;
}

static void ec_mul(ec_pt *r, const u256 *k, const ec_pt *p)
{
	ec_pt acc = {.inf = 1}, cur = *p;
	for (int i = 0; i < 256; i++) {
		if ((k->w[i >> 6] >> (i & 63)) & 1)
			ec_add(&acc, &acc, &cur);
		ec_add(&cur, &cur, &cur);
	}
	*r = acc;
}

static int hmac_sha256_cng(const uint8_t *key, size_t klen, const uint8_t *data, size_t dlen, uint8_t out[32])
{
	BCRYPT_ALG_HANDLE alg = NULL;
	BCRYPT_HASH_HANDLE hh = NULL;
	if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, NULL, BCRYPT_ALG_HANDLE_HMAC_FLAG) != 0)
		return -1;
	int ok = 0;
	if (BCryptCreateHash(alg, &hh, NULL, 0, (PUCHAR)key, (ULONG)klen, 0) == 0) {
		if (BCryptHashData(hh, (PUCHAR)data, (ULONG)dlen, 0) == 0 && BCryptFinishHash(hh, out, 32, 0) == 0)
			ok = 1;
		BCryptDestroyHash(hh);
	}
	BCryptCloseAlgorithmProvider(alg, 0);
	return ok ? 0 : -1;
}

static int hkdf_expand(const uint8_t prk[32], const uint8_t *info, size_t ilen, uint8_t *out, size_t n)
{
	uint8_t t[32] = {0};
	uint8_t *buf = malloc(32 + ilen + 1);
	if (!buf)
		return -1;
	size_t got = 0;
	for (uint8_t ctr = 1; got < n; ctr++) {
		size_t pos = 0;
		if (ctr > 1) {
			memcpy(buf, t, 32);
			pos = 32;
		}
		memcpy(buf + pos, info, ilen);
		pos += ilen;
		buf[pos++] = ctr;
		if (hmac_sha256_cng(prk, 32, buf, pos, t) < 0) {
			free(buf);
			return -1;
		}
		size_t take = n - got < 32 ? n - got : 32;
		memcpy(out + got, t, take);
		got += take;
	}
	free(buf);
	return 0;
}

static int hpke_labeled_extract(const uint8_t *salt, size_t slen, const uint8_t *suite, size_t su_len, const char *label, const uint8_t *ikm,
				size_t ikm_len, uint8_t prk[32])
{
	size_t llen = strlen(label);
	size_t tot = 7 + su_len + llen + ikm_len;
	uint8_t *b = malloc(tot);
	if (!b)
		return -1;
	memcpy(b, "HPKE-v1", 7);
	memcpy(b + 7, suite, su_len);
	memcpy(b + 7 + su_len, label, llen);
	if (ikm_len)
		memcpy(b + 7 + su_len + llen, ikm, ikm_len);
	uint8_t z[32] = {0};
	int r = hmac_sha256_cng(slen ? salt : z, slen ? slen : 32, b, tot, prk);
	free(b);
	return r;
}

static int hpke_labeled_expand(const uint8_t prk[32], const uint8_t *suite, size_t su_len, const char *label, const uint8_t *info, size_t info_len,
			       uint8_t *out, size_t L)
{
	size_t llen = strlen(label);
	size_t tot = 2 + 7 + su_len + llen + info_len;
	uint8_t *b = malloc(tot);
	if (!b)
		return -1;
	b[0] = (uint8_t)(L >> 8);
	b[1] = (uint8_t)(L & 0xFF);
	memcpy(b + 2, "HPKE-v1", 7);
	memcpy(b + 9, suite, su_len);
	memcpy(b + 9 + su_len, label, llen);
	if (info_len)
		memcpy(b + 9 + su_len + llen, info, info_len);
	int r = hkdf_expand(prk, b, tot, out, L);
	free(b);
	return r;
}

static int aes256_gcm_open_cng(const uint8_t key[32], const uint8_t nonce[12], const uint8_t *ct, size_t ct_len, uint8_t *pt, size_t *pt_len)
{
	if (ct_len < 16)
		return -1;
	size_t clen = ct_len - 16;
	BCRYPT_ALG_HANDLE alg = NULL;
	BCRYPT_KEY_HANDLE kh = NULL;
	if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_AES_ALGORITHM, NULL, 0) != 0)
		return -1;
	int ok = 0;
	if (BCryptSetProperty(alg, BCRYPT_CHAINING_MODE, (PUCHAR)BCRYPT_CHAIN_MODE_GCM, sizeof(BCRYPT_CHAIN_MODE_GCM), 0) == 0 &&
	    BCryptGenerateSymmetricKey(alg, &kh, NULL, 0, (PUCHAR)key, 32, 0) == 0) {
		BCRYPT_AUTHENTICATED_CIPHER_MODE_INFO ai;
		BCRYPT_INIT_AUTH_MODE_INFO(ai);
		ai.pbNonce = (PUCHAR)nonce;
		ai.cbNonce = 12;
		ai.pbTag = (PUCHAR)(ct + clen);
		ai.cbTag = 16;
		ULONG got = 0;
		if (BCryptDecrypt(kh, (PUCHAR)ct, (ULONG)clen, &ai, NULL, 0, pt, (ULONG)clen, &got, 0) == 0) {
			*pt_len = got;
			ok = 1;
		}
		BCryptDestroyKey(kh);
	}
	BCryptCloseAlgorithmProvider(alg, 0);
	return ok ? 0 : -1;
}

static int b64_val(int c)
{
	if (c >= 'A' && c <= 'Z')
		return c - 'A';
	if (c >= 'a' && c <= 'z')
		return c - 'a' + 26;
	if (c >= '0' && c <= '9')
		return c - '0' + 52;
	if (c == '+')
		return 62;
	if (c == '/')
		return 63;
	return -1;
}

static size_t b64_decode(const char *in, size_t in_len, uint8_t *out, size_t cap)
{
	size_t n = 0;
	uint32_t acc = 0;
	int bits = 0;
	for (size_t i = 0; i < in_len; i++) {
		int v = b64_val((unsigned char)in[i]);
		if (v < 0)
			continue;
		acc = (acc << 6) | (uint32_t)v;
		bits += 6;
		if (bits >= 8) {
			bits -= 8;
			if (n < cap)
				out[n++] = (uint8_t)((acc >> bits) & 0xFF);
		}
	}
	return n;
}

/* JSON 文字列フィールド "key":"val" を簡易取得 */
static int json_find_str(const char *json, const char *key, char *out, size_t cap)
{
	char pat[128];
	snprintf(pat, sizeof pat, "\"%s\"", key);
	const char *p = strstr(json, pat);
	if (!p)
		return 0;
	p += strlen(pat);
	while (*p && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n' || *p == ':'))
		p++;
	if (*p != '"')
		return 0;
	p++;
	size_t n = 0;
	while (*p && *p != '"' && n + 1 < cap) {
		if (*p == '\\' && p[1]) {
			p++;
			if (*p == '/')
				out[n++] = '/';
			else
				out[n++] = *p;
		} else {
			out[n++] = *p;
		}
		p++;
	}
	out[n] = 0;
	return 1;
}

/* .dmg.aea から Apple 公開鍵を取得し HPKE で 32 バイト復号鍵を算出 */
static int aea_extract_key(HINTERNET sess, const wchar_t *aea_path, uint8_t key_out[32], volatile LONG *cancel, wchar_t *err, size_t errcap)
{
	/* P-256 セルフテスト (2*G == G+G) */
	ec_pt g = {P256_GX, P256_GY, 0}, g2a, g2b;
	u256 two = {{2, 0, 0, 0}};
	ec_mul(&g2a, &two, &g);
	ec_add(&g2b, &g, &g);
	if (g2a.inf || u256_cmp(&g2a.x, &g2b.x) != 0 || u256_cmp(&g2a.y, &g2b.y) != 0) {
		swprintf(err, errcap, L"内部暗号セルフテストに失敗しました");
		return -1;
	}

	HANDLE h = CreateFileW(aea_path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
	if (h == INVALID_HANDLE_VALUE) {
		swprintf(err, errcap, L"暗号化イメージを開けませんでした");
		return -1;
	}
	uint8_t hdr[12];
	DWORD got = 0;
	if (!ReadFile(h, hdr, 12, &got, NULL) || got != 12 || memcmp(hdr, "AEA1", 4) != 0) {
		CloseHandle(h);
		swprintf(err, errcap, L"AEA1 ヘッダが見つかりません");
		return -1;
	}
	uint32_t auth_len = rd32(hdr + 8);
	if (auth_len == 0 || auth_len > (4u << 20)) {
		CloseHandle(h);
		swprintf(err, errcap, L"AEA1 ヘッダ長が不正です");
		return -1;
	}
	uint8_t *auth = malloc(auth_len + 1);
	if (!auth || !ReadFile(h, auth, auth_len, &got, NULL) || got != auth_len) {
		free(auth);
		CloseHandle(h);
		swprintf(err, errcap, L"AEA1 ヘッダを読み取れませんでした");
		return -1;
	}
	CloseHandle(h);
	auth[auth_len] = 0;

	char key_url[512] = "", fcs_resp[2048] = "";
	uint32_t off = 0;
	while (off + 4 <= auth_len) {
		uint32_t elen = rd32(auth + off);
		if (elen < 5 || off + elen > auth_len)
			break;
		const char *k = (const char *)(auth + off + 4);
		const uint8_t *nul = memchr(k, 0, elen - 4);
		if (nul) {
			const char *v = (const char *)(nul + 1);
			size_t vlen = (size_t)((auth + off + elen) - (const uint8_t *)v);
			if (!strcmp(k, "com.apple.wkms.fcs-key-url") && vlen < sizeof key_url) {
				memcpy(key_url, v, vlen);
				key_url[vlen] = 0;
			} else if (!strcmp(k, "com.apple.wkms.fcs-response") && vlen < sizeof fcs_resp) {
				memcpy(fcs_resp, v, vlen);
				fcs_resp[vlen] = 0;
			}
		}
		off += elen;
	}
	free(auth);

	if (strncmp(key_url, "https://wkms-public.apple.com/", 30) != 0 || !fcs_resp[0]) {
		swprintf(err, errcap, L"AEA1 ヘッダから鍵情報を取得できませんでした");
		return -1;
	}

	wchar_t wurl[512];
	utf8_to_wide(key_url, wurl, 512);
	uint8_t *pem = NULL;
	size_t pem_len = 0;
	int hr = http_get_all(sess, wurl, &pem, &pem_len, cancel, err, errcap);
	if (hr != 0)
		return hr;

	/* PEM -> DER へ変換して ECPrivateKey 内の 32 バイト秘密鍵を探す */
	uint8_t der[512];
	size_t der_len = 0;
	if (strstr((const char *)pem, "BEGIN")) {
		char clean[1024];
		size_t cn = 0;
		const char *p = (const char *)pem;
		while (*p && cn + 1 < sizeof clean) {
			if (*p == '-') {
				while (*p && *p != '\n')
					p++;
				if (*p == '\n')
					p++;
				continue;
			}
			clean[cn++] = *p++;
		}
		clean[cn] = 0;
		der_len = b64_decode(clean, cn, der, sizeof der);
	} else {
		der_len = pem_len < sizeof der ? pem_len : sizeof der;
		memcpy(der, pem, der_len);
	}
	free(pem);

	static const uint8_t tag[5] = {0x02, 0x01, 0x01, 0x04, 0x20};
	const uint8_t *kpos = NULL;
	for (size_t i = 0; i + 5 + 32 <= der_len; i++)
		if (!memcmp(der + i, tag, 5)) {
			kpos = der + i + 5;
			break;
		}
	if (!kpos) {
		swprintf(err, errcap, L"Apple 公開鍵サーバーから取得した鍵形式を解析できませんでした");
		return -1;
	}
	u256 priv_d;
	u256_from_be(&priv_d, kpos);

	char enc_b64[256] = "", wrap_b64[256] = "";
	if (!json_find_str(fcs_resp, "enc-request", enc_b64, sizeof enc_b64) ||
	    !json_find_str(fcs_resp, "wrapped-key", wrap_b64, sizeof wrap_b64)) {
		swprintf(err, errcap, L"fcs-response の解析に失敗しました");
		return -1;
	}
	uint8_t enc_req[80], wrapped[128];
	size_t enc_len = b64_decode(enc_b64, strlen(enc_b64), enc_req, sizeof enc_req);
	size_t wrap_len = b64_decode(wrap_b64, strlen(wrap_b64), wrapped, sizeof wrapped);
	if (enc_len != 65 || enc_req[0] != 0x04 || wrap_len != 48) {
		swprintf(err, errcap, L"HPKE パラメータのサイズが想定と一致しません");
		return -1;
	}

	ec_pt ept = {.inf = 0}, dh_pt, pk_pt;
	u256_from_be(&ept.x, enc_req + 1);
	u256_from_be(&ept.y, enc_req + 33);
	ec_mul(&dh_pt, &priv_d, &ept);
	ec_mul(&pk_pt, &priv_d, &g);
	if (dh_pt.inf || pk_pt.inf) {
		swprintf(err, errcap, L"楕円曲線鍵交換に失敗しました");
		return -1;
	}

	uint8_t dh_be[32], pk_be[65], kem_ctx[130];
	u256_to_be(dh_be, &dh_pt.x);
	pk_be[0] = 0x04;
	u256_to_be(pk_be + 1, &pk_pt.x);
	u256_to_be(pk_be + 33, &pk_pt.y);
	memcpy(kem_ctx, enc_req, 65);
	memcpy(kem_ctx + 65, pk_be, 65);

	static const uint8_t kem_suite[5] = {'K', 'E', 'M', 0x00, 0x10};
	static const uint8_t hpke_suite[10] = {'H', 'P', 'K', 'E', 0x00, 0x10, 0x00, 0x01, 0x00, 0x02};
	uint8_t eae_prk[32], ss[32], psk_h[32], info_h[32], sec[32], ctx[65], akey[32], nonce[12];
	if (hpke_labeled_extract(NULL, 0, kem_suite, 5, "eae_prk", dh_be, 32, eae_prk) < 0 ||
	    hpke_labeled_expand(eae_prk, kem_suite, 5, "shared_secret", kem_ctx, 130, ss, 32) < 0 ||
	    hpke_labeled_extract(NULL, 0, hpke_suite, 10, "psk_id_hash", NULL, 0, psk_h) < 0 ||
	    hpke_labeled_extract(NULL, 0, hpke_suite, 10, "info_hash", NULL, 0, info_h) < 0 ||
	    hpke_labeled_extract(ss, 32, hpke_suite, 10, "secret", NULL, 0, sec) < 0) {
		swprintf(err, errcap, L"HPKE 鍵導出に失敗しました");
		return -1;
	}
	ctx[0] = 0;
	memcpy(ctx + 1, psk_h, 32);
	memcpy(ctx + 33, info_h, 32);
	if (hpke_labeled_expand(sec, hpke_suite, 10, "key", ctx, 65, akey, 32) < 0 ||
	    hpke_labeled_expand(sec, hpke_suite, 10, "base_nonce", ctx, 65, nonce, 12) < 0) {
		swprintf(err, errcap, L"HPKE AES 鍵導出に失敗しました");
		return -1;
	}
	size_t pt_len = 0;
	if (aes256_gcm_open_cng(akey, nonce, wrapped, wrap_len, key_out, &pt_len) < 0 || pt_len != 32) {
		swprintf(err, errcap, L"HPKE 復号に失敗しました（認証タグ不一致）");
		return -1;
	}
	return 0;
}

/* --- IPSW カタログ取得 (api.ipsw.me) --- */

int ydki_fetch_catalog(struct ydki_catalog_item *items, int max_items, volatile LONG *cancel, wchar_t *err, size_t errcap)
{
	HINTERNET sess = http_open_session();
	if (!sess) {
		swprintf(err, errcap, L"WinHTTP を初期化できませんでした");
		return -1;
	}
	uint8_t *buf = NULL;
	size_t len = 0;
	int r = http_get_all(sess, L"https://api.ipsw.me/v4/device/Mac15,12?type=ipsw", &buf, &len, cancel, err, errcap);
	WinHttpCloseHandle(sess);
	if (r != 0)
		return -1;

	const char *p = strstr((const char *)buf, "\"firmwares\"");
	if (!p) {
		free(buf);
		swprintf(err, errcap, L"カタログ形式を解析できませんでした");
		return -1;
	}
	int n = 0;
	p = strchr(p, '[');
	while (p && n < max_items) {
		const char *obj = strchr(p, '{');
		if (!obj)
			break;
		const char *end = strchr(obj, '}');
		if (!end)
			break;
		size_t olen = (size_t)(end - obj + 1);
		char *slice = malloc(olen + 1);
		if (!slice)
			break;
		memcpy(slice, obj, olen);
		slice[olen] = 0;
		char ver[32] = "", bld[32] = "", url[512] = "";
		if (json_find_str(slice, "version", ver, sizeof ver) && json_find_str(slice, "url", url, sizeof url)) {
			int maj = atoi(ver);
			if (maj >= 26) {
				json_find_str(slice, "buildid", bld, sizeof bld);
				struct ydki_catalog_item *it = &items[n++];
				memset(it, 0, sizeof *it);
				utf8_to_wide(ver, it->version, 32);
				utf8_to_wide(bld, it->build, 32);
				utf8_to_wide(url, it->url, 512);
				it->major_ver = maj;
				const char *fs = strstr(slice, "\"filesize\"");
				if (fs) {
					fs = strchr(fs, ':');
					if (fs)
						it->filesize = _strtoui64(fs + 1, NULL, 10);
				}
				const char *sg = strstr(slice, "\"signed\"");
				if (sg) {
					sg = strchr(sg, ':');
					if (sg) {
						while (*sg == ':' || *sg == ' ')
							sg++;
						it->signed_ok = (strncmp(sg, "true", 4) == 0);
					}
				}
			}
		}
		free(slice);
		p = end + 1;
	}
	free(buf);
	return n;
}

/* --- ZIP64 リーダー (リモート WinHTTP Range / ローカルファイル両対応) --- */

struct zip_ent {
	char name[256];
	uint16_t comp;
	uint64_t csz, usz, lhoff;
};

struct zip_src {
	int is_http;
	HINTERNET sess;
	wchar_t loc[512];
	HANDLE file;
	uint64_t total_size;
	struct zip_ent *ents;
	int nents;
	volatile LONG *cancel;
};

static int zip_read_range(struct zip_src *z, uint64_t off, size_t len, uint8_t *dst, volatile LONG64 *prog, wchar_t *err, size_t errcap)
{
	if (z->is_http)
		return http_range_into(z->sess, z->loc, off, len, dst, z->cancel, prog, err, errcap);
	OVERLAPPED ov = {.Offset = (DWORD)off, .OffsetHigh = (DWORD)(off >> 32)};
	DWORD got = 0;
	if (!ReadFile(z->file, dst, (DWORD)len, &got, &ov) || got != (DWORD)len) {
		if (err)
			swprintf(err, errcap, L"IPSW ファイルの読み取りに失敗しました (%lu)", GetLastError());
		return -1;
	}
	if (prog)
		InterlockedAdd64(prog, (LONG64)got);
	return 0;
}

static int zip_open_src(struct zip_src *z, HINTERNET sess, const wchar_t *src, volatile LONG *cancel, wchar_t *err, size_t errcap)
{
	memset(z, 0, sizeof *z);
	z->sess = sess;
	z->cancel = cancel;
	wcsncpy(z->loc, src, 511);
	z->is_http = (_wcsnicmp(src, L"http://", 7) == 0 || _wcsnicmp(src, L"https://", 8) == 0);
	if (z->is_http) {
		if (http_head_size(sess, src, &z->total_size, err, errcap) < 0)
			return -1;
	} else {
		z->file = CreateFileW(src, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
		if (z->file == INVALID_HANDLE_VALUE) {
			swprintf(err, errcap, L"IPSW ファイルを開けませんでした: %ls", src);
			return -1;
		}
		LARGE_INTEGER sz = {0};
		if (!GetFileSizeEx(z->file, &sz) || sz.QuadPart < 22) {
			CloseHandle(z->file);
			swprintf(err, errcap, L"IPSW ファイルのサイズが不正です");
			return -1;
		}
		z->total_size = (uint64_t)sz.QuadPart;
	}

	size_t tail_len = z->total_size < 65536 ? (size_t)z->total_size : 65536;
	uint8_t *tail = malloc(tail_len);
	if (!tail)
		return -1;
	if (zip_read_range(z, z->total_size - tail_len, tail_len, tail, NULL, err, errcap) != 0) {
		free(tail);
		return -1;
	}
	int eocd = -1;
	for (int i = (int)tail_len - 22; i >= 0; i--)
		if (tail[i] == 'P' && tail[i + 1] == 'K' && tail[i + 2] == 5 && tail[i + 3] == 6) {
			eocd = i;
			break;
		}
	if (eocd < 0) {
		free(tail);
		swprintf(err, errcap, L"IPSW (ZIP) の終端ヘッダが見つかりません");
		return -1;
	}
	uint64_t cd_sz = rd32(tail + eocd + 12);
	uint64_t cd_off = rd32(tail + eocd + 16);
	if (cd_sz == 0xFFFFFFFFu || cd_off == 0xFFFFFFFFu) {
		int loc = -1;
		for (int i = eocd - 20; i >= 0; i--)
			if (tail[i] == 'P' && tail[i + 1] == 'K' && tail[i + 2] == 6 && tail[i + 3] == 7) {
				loc = i;
				break;
			}
		if (loc < 0) {
			free(tail);
			swprintf(err, errcap, L"ZIP64 ヘッダが見つかりません");
			return -1;
		}
		uint64_t z64_off = rd64(tail + loc + 8);
		uint8_t z64[56];
		if (zip_read_range(z, z64_off, 56, z64, NULL, err, errcap) != 0 || memcmp(z64, "PK\x06\x06", 4) != 0) {
			free(tail);
			swprintf(err, errcap, L"ZIP64 EOCD を読み取れませんでした");
			return -1;
		}
		cd_sz = rd64(z64 + 40);
		cd_off = rd64(z64 + 48);
	}
	free(tail);
	if (cd_sz == 0 || cd_sz > (32u << 20)) {
		swprintf(err, errcap, L"ZIP インデックスのサイズが不正です");
		return -1;
	}
	uint8_t *cd = malloc((size_t)cd_sz);
	if (!cd)
		return -1;
	if (zip_read_range(z, cd_off, (size_t)cd_sz, cd, NULL, err, errcap) != 0) {
		free(cd);
		return -1;
	}
	int cap = 128;
	z->ents = malloc(sizeof(struct zip_ent) * (size_t)cap);
	size_t p = 0;
	while (p + 46 <= cd_sz && !memcmp(cd + p, "PK\x01\x02", 4)) {
		uint16_t comp = rd16(cd + p + 10);
		uint64_t csz = rd32(cd + p + 20), usz = rd32(cd + p + 24);
		uint16_t nl = rd16(cd + p + 28), xl = rd16(cd + p + 30), cl = rd16(cd + p + 32);
		uint64_t lhoff = rd32(cd + p + 42);
		if (p + 46 + nl + xl + cl > cd_sz)
			break;
		const uint8_t *ex = cd + p + 46 + nl;
		size_t ep = 0;
		while (ep + 4 <= xl) {
			uint16_t eid = rd16(ex + ep), esz = rd16(ex + ep + 2);
			if (ep + 4 + esz > xl)
				break;
			if (eid == 1) {
				size_t o = 0;
				const uint8_t *ed = ex + ep + 4;
				if (usz == 0xFFFFFFFFu && o + 8 <= esz) {
					usz = rd64(ed + o);
					o += 8;
				}
				if (csz == 0xFFFFFFFFu && o + 8 <= esz) {
					csz = rd64(ed + o);
					o += 8;
				}
				if (lhoff == 0xFFFFFFFFu && o + 8 <= esz) {
					lhoff = rd64(ed + o);
					o += 8;
				}
			}
			ep += 4 + esz;
		}
		if (z->nents == cap) {
			cap *= 2;
			z->ents = realloc(z->ents, sizeof(struct zip_ent) * (size_t)cap);
		}
		struct zip_ent *e = &z->ents[z->nents++];
		memset(e, 0, sizeof *e);
		size_t copy_n = nl < 255 ? nl : 255;
		memcpy(e->name, cd + p + 46, copy_n);
		e->name[copy_n] = 0;
		e->comp = comp;
		e->csz = csz;
		e->usz = usz;
		e->lhoff = lhoff;
		p += 46 + nl + xl + cl;
	}
	free(cd);
	return 0;
}

static void zip_close_src(struct zip_src *z)
{
	if (z->file && z->file != INVALID_HANDLE_VALUE)
		CloseHandle(z->file);
	free(z->ents);
	memset(z, 0, sizeof *z);
}

static const struct zip_ent *zip_find(const struct zip_src *z, const char *name)
{
	if (!name || !name[0])
		return NULL;
	for (int i = 0; i < z->nents; i++)
		if (!strcmp(z->ents[i].name, name))
			return &z->ents[i];
	return NULL;
}

static int zip_data_offset(struct zip_src *z, const struct zip_ent *e, uint64_t *doff, wchar_t *err, size_t errcap)
{
	uint8_t lh[30];
	if (zip_read_range(z, e->lhoff, 30, lh, NULL, err, errcap) != 0)
		return -1;
	if (memcmp(lh, "PK\x03\x04", 4) != 0) {
		swprintf(err, errcap, L"ZIP ローカルヘッダが不正です");
		return -1;
	}
	*doff = e->lhoff + 30 + rd16(lh + 26) + rd16(lh + 28);
	return 0;
}

static int zip_read_mem(struct zip_src *z, const struct zip_ent *e, uint8_t **out, size_t *out_len, wchar_t *err, size_t errcap)
{
	uint64_t doff = 0;
	if (zip_data_offset(z, e, &doff, err, errcap) < 0)
		return -1;
	uint8_t *raw = malloc((size_t)e->csz + 1);
	if (!raw)
		return -1;
	int r = zip_read_range(z, doff, (size_t)e->csz, raw, NULL, err, errcap);
	if (r != 0) {
		free(raw);
		return r;
	}
	if (e->comp == 0) {
		raw[e->csz] = 0;
		*out = raw;
		*out_len = (size_t)e->csz;
		return 0;
	}
	if (e->comp == 8) {
		uint8_t *dec = malloc((size_t)e->usz + 1);
		size_t dlen = 0;
		int ir = dec ? inflate_raw(raw, (size_t)e->csz, dec, (size_t)e->usz, &dlen) : -1;
		free(raw);
		if (ir < 0 || dlen != (size_t)e->usz) {
			free(dec);
			swprintf(err, errcap, L"ZIP (Deflate) の展開に失敗しました");
			return -1;
		}
		dec[dlen] = 0;
		*out = dec;
		*out_len = dlen;
		return 0;
	}
	free(raw);
	swprintf(err, errcap, L"未対応の ZIP 圧縮方式です (%u)", e->comp);
	return -1;
}

/* 並列 HTTP Range ダウンロード（再開対応＋リアルタイム進捗） */
struct dl_job {
	struct zip_src *z;
	uint64_t doff, total;
	size_t chunk_sz;
	int nchunks;
	uint8_t *done_map;
	volatile LONG next_idx;
	volatile LONG failed;
	volatile LONG64 got_bytes;
	HANDLE out_file;
	FILE *done_fp;
	CRITICAL_SECTION cs;
	wchar_t err[256];
};

static DWORD WINAPI dl_worker(void *arg)
{
	struct dl_job *j = arg;
	uint8_t *buf = malloc(j->chunk_sz);
	if (!buf) {
		InterlockedExchange(&j->failed, 1);
		return 0;
	}
	for (;;) {
		if (InterlockedCompareExchange(&j->failed, 0, 0) || is_cancelled(j->z->cancel))
			break;
		int idx = (int)InterlockedIncrement(&j->next_idx) - 1;
		if (idx >= j->nchunks)
			break;
		if (j->done_map[idx])
			continue;
		uint64_t off = (uint64_t)idx * j->chunk_sz;
		size_t len = (j->total - off) < j->chunk_sz ? (size_t)(j->total - off) : j->chunk_sz;
		wchar_t lerr[256] = L"";
		int r = zip_read_range(j->z, j->doff + off, len, buf, &j->got_bytes, lerr, 256);
		if (r != 0) {
			EnterCriticalSection(&j->cs);
			if (!j->err[0] && lerr[0])
				wcsncpy(j->err, lerr, 255);
			LeaveCriticalSection(&j->cs);
			if (r < 0)
				InterlockedExchange(&j->failed, 1);
			break;
		}
		EnterCriticalSection(&j->cs);
		LARGE_INTEGER pos = {.QuadPart = (LONGLONG)off};
		DWORD w = 0;
		int wok = SetFilePointerEx(j->out_file, pos, NULL, FILE_BEGIN) && WriteFile(j->out_file, buf, (DWORD)len, &w, NULL) && w == (DWORD)len;
		if (wok && j->done_fp) {
			fprintf(j->done_fp, "%d\n", idx);
			fflush(j->done_fp);
		}
		if (!wok && !j->err[0])
			swprintf(j->err, 256, L"ディスクへの書き込みに失敗しました (%lu)", GetLastError());
		LeaveCriticalSection(&j->cs);
		if (!wok) {
			InterlockedExchange(&j->failed, 1);
			break;
		}
	}
	free(buf);
	return 0;
}

static int zip_download_entry(struct zip_src *z, const struct zip_ent *e, const wchar_t *out_path, const wchar_t *disp_name, ydki_cb_t cb,
			      void *cb_ctx, uint64_t base_bytes, uint64_t all_total, wchar_t *err, size_t errcap)
{
	if (file_exists_w(out_path) && file_size_w(out_path) == e->usz) {
		emit(cb, cb_ctx, YDKI_STEP_DOWNLOAD, (int)(((base_bytes + e->usz) * 1000ull) / (all_total ? all_total : 1)),
		     L"IPSW ファイルをダウンロードしています...", disp_name, L"既存ファイルを再利用: %ls", disp_name);
		return 0;
	}
	if (e->comp == 8 || e->usz <= (32u << 20)) {
		uint8_t *mem = NULL;
		size_t mlen = 0;
		int r = zip_read_mem(z, e, &mem, &mlen, err, errcap);
		if (r != 0)
			return r;
		wchar_t tmp[MAX_PATH + 16];
		swprintf(tmp, sizeof tmp / sizeof tmp[0], L"%ls.part", out_path);
		HANDLE hf = CreateFileW(tmp, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
		DWORD w = 0;
		int ok = hf != INVALID_HANDLE_VALUE && WriteFile(hf, mem, (DWORD)mlen, &w, NULL) && w == (DWORD)mlen;
		if (hf != INVALID_HANDLE_VALUE)
			CloseHandle(hf);
		free(mem);
		if (!ok || !MoveFileExW(tmp, out_path, MOVEFILE_REPLACE_EXISTING)) {
			DeleteFileW(tmp);
			swprintf(err, errcap, L"ファイルの保存に失敗しました: %ls", disp_name);
			return -1;
		}
		return 0;
	}
	if (e->comp != 0) {
		swprintf(err, errcap, L"未対応の圧縮方式です (%u): %ls", e->comp, disp_name);
		return -1;
	}
	uint64_t doff = 0;
	if (zip_data_offset(z, e, &doff, err, errcap) < 0)
		return -1;

	const size_t CH = 16u << 20;
	int nchunks = (int)((e->usz + CH - 1) / CH);
	uint8_t *dmap = calloc((size_t)nchunks, 1);
	if (!dmap)
		return -1;

	wchar_t part_path[MAX_PATH + 16], done_path[MAX_PATH + 16];
	swprintf(part_path, sizeof part_path / sizeof part_path[0], L"%ls.part", out_path);
	swprintf(done_path, sizeof done_path / sizeof done_path[0], L"%ls.done", out_path);

	uint64_t already = 0;
	int resume = file_exists_w(part_path) && file_size_w(part_path) == e->usz && file_exists_w(done_path);
	if (resume) {
		FILE *rf = _wfopen(done_path, L"r");
		if (rf) {
			int idx = 0;
			while (fscanf(rf, "%d", &idx) == 1) {
				if (idx >= 0 && idx < nchunks && !dmap[idx]) {
					dmap[idx] = 1;
					uint64_t off = (uint64_t)idx * CH;
					already += (e->usz - off) < CH ? (e->usz - off) : CH;
				}
			}
			fclose(rf);
		}
	} else {
		DeleteFileW(done_path);
	}

	HANDLE hf = CreateFileW(part_path, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ, NULL, resume ? OPEN_EXISTING : CREATE_ALWAYS,
				FILE_ATTRIBUTE_NORMAL, NULL);
	if (hf == INVALID_HANDLE_VALUE) {
		free(dmap);
		swprintf(err, errcap, L"一時ファイルを作成できませんでした (%lu)", GetLastError());
		return -1;
	}
	if (!resume) {
		LARGE_INTEGER sz = {.QuadPart = (LONGLONG)e->usz};
		if (!SetFilePointerEx(hf, sz, NULL, FILE_BEGIN) || !SetEndOfFile(hf)) {
			CloseHandle(hf);
			free(dmap);
			swprintf(err, errcap, L"ディスクの空き容量が不足している可能性があります");
			return -1;
		}
	}

	struct dl_job job;
	memset(&job, 0, sizeof job);
	job.z = z;
	job.doff = doff;
	job.total = e->usz;
	job.chunk_sz = CH;
	job.nchunks = nchunks;
	job.done_map = dmap;
	job.out_file = hf;
	job.done_fp = _wfopen(done_path, L"a");
	InitializeCriticalSection(&job.cs);

	emit(cb, cb_ctx, YDKI_STEP_DOWNLOAD, (int)(((base_bytes + already) * 1000ull) / (all_total ? all_total : 1)),
	     L"IPSW ファイルをダウンロードしています...", disp_name, L"ダウンロード開始: %ls (%.2f GB)", disp_name, (double)e->usz / 1e9);

	int nthr = z->is_http ? 4 : 1;
	if (nthr > nchunks)
		nthr = nchunks;
	HANDLE th[4] = {0};
	for (int i = 0; i < nthr; i++)
		th[i] = CreateThread(NULL, 0, dl_worker, &job, 0, NULL);

	DWORD t0 = GetTickCount();
	for (;;) {
		DWORD wr = WaitForMultipleObjects((DWORD)nthr, th, TRUE, 400);
		uint64_t newly = (uint64_t)InterlockedCompareExchange64(&job.got_bytes, 0, 0);
		uint64_t cur = already + newly;
		if (cur > e->usz)
			cur = e->usz;
		double el = (double)(GetTickCount() - t0) / 1000.0;
		double mbps = el > 0.2 ? ((double)newly / (1024.0 * 1024.0)) / el : 0.0;
		int pct = all_total ? (int)(((base_bytes + cur) * 1000ull) / all_total) : 0;
		wchar_t det[256];
		swprintf(det, 256, L"%ls  —  %.2f / %.2f GB  (%.1f MB/s)", disp_name, (double)cur / 1e9, (double)e->usz / 1e9, mbps);
		emit(cb, cb_ctx, YDKI_STEP_DOWNLOAD, pct, L"IPSW ファイルをダウンロードしています...", det, NULL);
		if (wr == WAIT_OBJECT_0)
			break;
	}
	for (int i = 0; i < nthr; i++)
		if (th[i])
			CloseHandle(th[i]);

	DeleteCriticalSection(&job.cs);
	if (job.done_fp)
		fclose(job.done_fp);
	CloseHandle(hf);
	free(dmap);

	if (is_cancelled(z->cancel))
		return 1;
	if (job.failed) {
		swprintf(err, errcap, L"%ls", job.err[0] ? job.err : L"ダウンロードに失敗しました");
		return -1;
	}
	if (!MoveFileExW(part_path, out_path, MOVEFILE_REPLACE_EXISTING)) {
		swprintf(err, errcap, L"ダウンロード済みファイルの確定に失敗しました");
		return -1;
	}
	DeleteFileW(done_path);
	return 0;
}

/* --- BuildManifest.plist (XML) パーサー --- */

struct ipsw_meta {
	char version[32];
	char build[32];
	char device_class[64];
	char variant[128];
	char os[256], os_rh[256], os_tc[256];
	char cos[256], cos_rh[256], cos_tc[256];
	char capp[256], capp_rh[256], capp_tc[256];
};

static int plist_get_string_after(const char *s, const char *end, const char *key, char *out, size_t cap)
{
	char pat[128];
	snprintf(pat, sizeof pat, "<key>%s</key>", key);
	const char *p = strstr(s, pat);
	if (!p || p >= end)
		return 0;
	p += strlen(pat);
	const char *st = strstr(p, "<string>");
	if (!st || st >= end)
		return 0;
	st += 8;
	const char *se = strstr(st, "</string>");
	if (!se || se > end)
		return 0;
	size_t n = (size_t)(se - st);
	if (n >= cap)
		n = cap - 1;
	memcpy(out, st, n);
	out[n] = 0;
	return 1;
}

static const char *find_matching_dict_end(const char *dict_start)
{
	const char *p = dict_start;
	int depth = 0;
	while (*p) {
		if (!strncmp(p, "<dict>", 6)) {
			depth++;
			p += 6;
		} else if (!strncmp(p, "</dict>", 7)) {
			depth--;
			p += 7;
			if (depth == 0)
				return p;
		} else {
			p++;
		}
	}
	return NULL;
}

static int plist_manifest_path(const char *man_s, const char *man_e, const char *entry_key, char *out, size_t cap)
{
	char pat[128];
	snprintf(pat, sizeof pat, "<key>%s</key>", entry_key);
	const char *p = strstr(man_s, pat);
	if (!p || p >= man_e)
		return 0;
	const char *ds = strstr(p, "<dict>");
	if (!ds || ds >= man_e)
		return 0;
	const char *de = find_matching_dict_end(ds);
	if (!de || de > man_e)
		return 0;
	return plist_get_string_after(ds, de, "Path", out, cap);
}

static int parse_build_manifest(const char *xml, struct ipsw_meta *m, wchar_t *err, size_t errcap)
{
	memset(m, 0, sizeof *m);
	const char *xml_end = xml + strlen(xml);
	plist_get_string_after(xml, xml_end, "ProductVersion", m->version, sizeof m->version);
	plist_get_string_after(xml, xml_end, "ProductBuildVersion", m->build, sizeof m->build);

	const char *bi_key = strstr(xml, "<key>BuildIdentities</key>");
	if (!bi_key) {
		swprintf(err, errcap, L"BuildManifest.plist に BuildIdentities が見つかりません");
		return -1;
	}
	const char *arr = strstr(bi_key, "<array>");
	if (!arr)
		return -1;

	const char *best_s = NULL, *best_e = NULL;
	int best_prio = 0;
	const char *p = arr + 7;
	while (*p) {
		while (*p && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n'))
			p++;
		if (!strncmp(p, "</array>", 8))
			break;
		if (strncmp(p, "<dict>", 6) != 0) {
			p++;
			continue;
		}
		const char *de = find_matching_dict_end(p);
		if (!de)
			break;
		const char *ik = strstr(p, "<key>Info</key>");
		if (ik && ik < de) {
			const char *ids = strstr(ik, "<dict>");
			const char *ide = ids ? find_matching_dict_end(ids) : NULL;
			if (ids && ide && ide <= de) {
				char dc[64] = "", rb[64] = "", var[128] = "";
				plist_get_string_after(ids, ide, "DeviceClass", dc, sizeof dc);
				plist_get_string_after(ids, ide, "RestoreBehavior", rb, sizeof rb);
				plist_get_string_after(ids, ide, "Variant", var, sizeof var);
				int prio = 0;
				if (!strncmp(dc, "vma2", 4) && !strcmp(rb, "Erase"))
					prio = 2;
				else if (strstr(var, "macOS") && !strcmp(rb, "Erase"))
					prio = 1;
				if (prio > best_prio) {
					best_prio = prio;
					best_s = p;
					best_e = de;
					strcpy(m->device_class, dc);
					strcpy(m->variant, var);
				}
			}
		}
		p = de;
	}
	if (!best_s) {
		swprintf(err, errcap, L"macOS 用の Erase BuildIdentity が見つかりませんでした");
		return -1;
	}
	const char *mk = strstr(best_s, "<key>Manifest</key>");
	const char *ms = mk ? strstr(mk, "<dict>") : NULL;
	const char *me = ms ? find_matching_dict_end(ms) : NULL;
	if (!ms || !me || me > best_e) {
		swprintf(err, errcap, L"BuildManifest.plist の Manifest 解析に失敗しました");
		return -1;
	}
	plist_manifest_path(ms, me, "OS", m->os, sizeof m->os);
	plist_manifest_path(ms, me, "SystemVolume", m->os_rh, sizeof m->os_rh);
	plist_manifest_path(ms, me, "StaticTrustCache", m->os_tc, sizeof m->os_tc);
	plist_manifest_path(ms, me, "Cryptex1,SystemOS", m->cos, sizeof m->cos);
	plist_manifest_path(ms, me, "Cryptex1,SystemVolume", m->cos_rh, sizeof m->cos_rh);
	plist_manifest_path(ms, me, "Cryptex1,SystemTrustCache", m->cos_tc, sizeof m->cos_tc);
	plist_manifest_path(ms, me, "Cryptex1,AppOS", m->capp, sizeof m->capp);
	plist_manifest_path(ms, me, "Cryptex1,AppVolume", m->capp_rh, sizeof m->capp_rh);
	plist_manifest_path(ms, me, "Cryptex1,AppTrustCache", m->capp_tc, sizeof m->capp_tc);
	if (!m->os[0] || !m->cos[0]) {
		swprintf(err, errcap, L"BuildManifest.plist に OS または Cryptex のパスがありません");
		return -1;
	}
	return 0;
}

static void write_meta_json(const wchar_t *path, const struct ipsw_meta *m, const wchar_t *url_w)
{
	char url[512];
	wide_to_utf8(url_w, url, sizeof url);
	FILE *f = _wfopen(path, L"wb");
	if (!f)
		return;
	fprintf(f,
		"{\n"
		"  \"version\": \"%s\",\n"
		"  \"build\": \"%s\",\n"
		"  \"device_class\": \"%s\",\n"
		"  \"variant\": \"%s\",\n"
		"  \"os\": \"%s\",\n"
		"  \"os_root_hash\": \"%s\",\n"
		"  \"os_trustcache\": \"%s\",\n"
		"  \"cryptex_os\": \"%s\",\n"
		"  \"cryptex_os_root_hash\": \"%s\",\n"
		"  \"cryptex_os_trustcache\": \"%s\",\n"
		"  \"cryptex_app\": \"%s\",\n"
		"  \"cryptex_app_root_hash\": \"%s\",\n"
		"  \"cryptex_app_trustcache\": \"%s\",\n"
		"  \"url\": \"%s\"\n"
		"}\n",
		m->version, m->build, m->device_class, m->variant, m->os, m->os_rh, m->os_tc, m->cos, m->cos_rh, m->cos_tc, m->capp, m->capp_rh,
		m->capp_tc, url);
	fclose(f);
}

/* --- 疎 GPT ディスク作成 (mksparse-gpt) --- */

static void make_gpt_hdr(uint8_t out[512], uint64_t cur, uint64_t backup, uint64_t first_u, uint64_t last_u, const uint8_t dguid[16],
			 uint64_t tbl_lba, uint32_t tbl_crc)
{
	memset(out, 0, 512);
	memcpy(out, "EFI PART", 8);
	wr32(out + 8, 0x00010000u);
	wr32(out + 12, 92u);
	wr64(out + 24, cur);
	wr64(out + 32, backup);
	wr64(out + 40, first_u);
	wr64(out + 48, last_u);
	memcpy(out + 56, dguid, 16);
	wr64(out + 72, tbl_lba);
	wr32(out + 80, 128u);
	wr32(out + 84, 128u);
	wr32(out + 88, tbl_crc);
	wr32(out + 16, crc32_calc(out, 92));
}

static void put_utf16_name(uint8_t dst[72], const char *ascii)
{
	memset(dst, 0, 72);
	for (size_t i = 0; ascii[i] && i < 36; i++)
		dst[i * 2] = (uint8_t)ascii[i];
}

static int mksparse_gpt(const wchar_t *os_dmg, const wchar_t *out_img, int size_gb, ydki_cb_t cb, void *ctx, volatile LONG *cancel, wchar_t *err,
			size_t errcap)
{
	HANDLE hs = CreateFileW(os_dmg, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, NULL);
	if (hs == INVALID_HANDLE_VALUE) {
		swprintf(err, errcap, L"os.dmg を開けませんでした");
		return -1;
	}
	LARGE_INTEGER src_sz_li = {0};
	uint8_t head[4096];
	DWORD got = 0;
	if (!GetFileSizeEx(hs, &src_sz_li) || !ReadFile(hs, head, 4096, &got, NULL) || got != 4096 || memcmp(head + 0x20, "NXSB", 4) != 0) {
		CloseHandle(hs);
		swprintf(err, errcap, L"os.dmg が有効な APFS コンテナではありません");
		return -1;
	}
	LARGE_INTEGER z0 = {0};
	SetFilePointerEx(hs, z0, NULL, FILE_BEGIN);

	uint64_t src_sz = (uint64_t)src_sz_li.QuadPart;
	uint64_t total_bytes = (uint64_t)size_gb * (1ull << 30);
	uint64_t total_lba = total_bytes / 512;
	uint64_t efi_first = 40, efi_last = 409639, apfs_first = 409640, last_u = total_lba - 34;
	uint64_t os_aligned = ((src_sz + 4095) / 4096) * 4096;
	uint64_t apfs_last = apfs_first + (os_aligned / 512) - 1;
	if (apfs_last > last_u) {
		CloseHandle(hs);
		swprintf(err, errcap, L"ディスク容量 (%d GB) が OS イメージに対して小さすぎます", size_gb);
		return -1;
	}

	static const uint8_t efi_type[16] = {0x28, 0x73, 0x2A, 0xC1, 0x1F, 0xF8, 0xD2, 0x11, 0xBA, 0x4B, 0x00, 0xA0, 0xC9, 0x3E, 0xC9, 0x3B};
	static const uint8_t apfs_type[16] = {0xEF, 0x57, 0x34, 0x7C, 0x00, 0x00, 0xAA, 0x11, 0xAA, 0x11, 0x00, 0x30, 0x65, 0x43, 0xEC, 0xAC};
	uint8_t dguid[16], eguid[16], aguid[16];
	rand_uuid_le(dguid);
	rand_uuid_le(eguid);
	rand_uuid_le(aguid);

	uint8_t *table = calloc(128, 128);
	memcpy(table, efi_type, 16);
	memcpy(table + 16, eguid, 16);
	wr64(table + 32, efi_first);
	wr64(table + 40, efi_last);
	put_utf16_name(table + 56, "EFI System Partition");

	memcpy(table + 128, apfs_type, 16);
	memcpy(table + 128 + 16, aguid, 16);
	wr64(table + 128 + 32, apfs_first);
	wr64(table + 128 + 40, apfs_last);
	put_utf16_name(table + 128 + 56, "Apple_APFS");
	uint32_t tcrc = crc32_calc(table, 128 * 128);

	uint8_t mbr[512] = {0}, g1[512], g2[512];
	mbr[446 + 1] = 0x00;
	mbr[446 + 2] = 0x02;
	mbr[446 + 3] = 0x00;
	mbr[446 + 4] = 0xEE;
	mbr[446 + 5] = 0xFF;
	mbr[446 + 6] = 0xFF;
	mbr[446 + 7] = 0xFF;
	wr32(mbr + 446 + 8, 1);
	wr32(mbr + 446 + 12, total_lba - 1 > 0xFFFFFFFFull ? 0xFFFFFFFFu : (uint32_t)(total_lba - 1));
	mbr[510] = 0x55;
	mbr[511] = 0xAA;
	make_gpt_hdr(g1, 1, total_lba - 1, 34, last_u, dguid, 2, tcrc);
	make_gpt_hdr(g2, total_lba - 1, 1, 34, last_u, dguid, total_lba - 33, tcrc);

	HANDLE ho = CreateFileW(out_img, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
	if (ho == INVALID_HANDLE_VALUE) {
		free(table);
		CloseHandle(hs);
		swprintf(err, errcap, L"ディスクイメージを作成できませんでした (%lu)", GetLastError());
		return -1;
	}
	DWORD ret = 0;
	DeviceIoControl(ho, FSCTL_SET_SPARSE, NULL, 0, NULL, 0, &ret, NULL);

	DWORD w = 0;
	int ok = WriteFile(ho, mbr, 512, &w, NULL) && WriteFile(ho, g1, 512, &w, NULL) && WriteFile(ho, table, 128 * 128, &w, NULL);
	const size_t CH = 4u << 20;
	uint8_t *buf = malloc(CH);
	if (!buf)
		ok = 0;
	uint64_t apfs_off = apfs_first * 512, pos = 0;
	DWORD last_tick = GetTickCount();
	while (ok && pos < src_sz) {
		if (is_cancelled(cancel)) {
			free(buf);
			free(table);
			CloseHandle(hs);
			CloseHandle(ho);
			DeleteFileW(out_img);
			return 1;
		}
		DWORD want = (DWORD)(src_sz - pos > CH ? CH : src_sz - pos);
		if (!ReadFile(hs, buf, want, &got, NULL) || got == 0) {
			ok = 0;
			break;
		}
		int nz = 0;
		for (DWORD i = 0; i < got; i += 8) {
			if (i + 8 <= got) {
				if (*(uint64_t *)(buf + i) != 0) {
					nz = 1;
					break;
				}
			} else if (buf[i]) {
				nz = 1;
				break;
			}
		}
		if (nz) {
			LARGE_INTEGER li = {.QuadPart = (LONGLONG)(apfs_off + pos)};
			if (!SetFilePointerEx(ho, li, NULL, FILE_BEGIN) || !WriteFile(ho, buf, got, &w, NULL) || w != got) {
				ok = 0;
				break;
			}
		}
		pos += got;
		DWORD now = GetTickCount();
		if (now - last_tick >= 400 || pos == src_sz) {
			last_tick = now;
			int pct = 500 + (int)((pos * 500ull) / (src_sz ? src_sz : 1));
			wchar_t det[128];
			swprintf(det, 128, L"ディスクイメージを作成中 (%.2f / %.2f GB)", (double)pos / 1e9, (double)src_sz / 1e9);
			emit(cb, ctx, YDKI_STEP_EXTRACT, pct, L"ARM64 ファイルの展開とディスク作成...", det, NULL);
		}
	}
	if (ok) {
		LARGE_INTEGER bpos = {.QuadPart = (LONGLONG)((total_lba - 33) * 512)};
		ok = SetFilePointerEx(ho, bpos, NULL, FILE_BEGIN) && WriteFile(ho, table, 128 * 128, &w, NULL) && WriteFile(ho, g2, 512, &w, NULL);
	}
	free(buf);
	free(table);
	CloseHandle(hs);
	CloseHandle(ho);
	if (!ok) {
		DeleteFileW(out_img);
		swprintf(err, errcap, L"ディスクイメージの作成に失敗しました");
		return -1;
	}
	return 0;
}

/* --- USTAR tar + Payload GPT イメージ作成 (mkpayload) --- */

static int tar_write_hdr(HANDLE h, const char *name, uint64_t size, char typeflag)
{
	uint8_t b[512];
	memset(b, 0, sizeof b);
	/* 100 文字を超える場合は USTAR prefix へ分割 */
	size_t nlen = strlen(name);
	if (nlen <= 100) {
		memcpy(b, name, nlen);
	} else {
		const char *sl = strrchr(name, '/');
		if (!sl || (size_t)(sl - name) > 155 || strlen(sl + 1) > 100)
			return -1;
		memcpy(b + 345, name, (size_t)(sl - name));
		memcpy(b, sl + 1, strlen(sl + 1));
	}
	snprintf((char *)b + 100, 8, "%07o", typeflag == '5' ? 0755 : 0755);
	snprintf((char *)b + 108, 8, "%07o", 0);
	snprintf((char *)b + 116, 8, "%07o", 0);
	snprintf((char *)b + 124, 12, "%011llo", (unsigned long long)size);
	snprintf((char *)b + 136, 12, "%011llo", 1700000000ull);
	memset(b + 148, ' ', 8);
	b[156] = (uint8_t)typeflag;
	memcpy(b + 257, "ustar", 6);
	b[263] = '0';
	b[264] = '0';
	memcpy(b + 265, "root", 4);
	memcpy(b + 297, "wheel", 5);
	unsigned sum = 0;
	for (int i = 0; i < 512; i++)
		sum += b[i];
	snprintf((char *)b + 148, 8, "%06o", sum);
	b[155] = ' ';
	DWORD w = 0;
	return WriteFile(h, b, 512, &w, NULL) && w == 512 ? 0 : -1;
}

static int tar_add_file(HANDLE ht, const wchar_t *disk_path, const char *tar_name)
{
	HANDLE hf = CreateFileW(disk_path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, NULL);
	if (hf == INVALID_HANDLE_VALUE)
		return -1;
	LARGE_INTEGER sz = {0};
	if (!GetFileSizeEx(hf, &sz)) {
		CloseHandle(hf);
		return -1;
	}
	if (tar_write_hdr(ht, tar_name, (uint64_t)sz.QuadPart, '0') < 0) {
		CloseHandle(hf);
		return -1;
	}
	uint8_t buf[65536];
	uint64_t left = (uint64_t)sz.QuadPart;
	while (left > 0) {
		DWORD want = (DWORD)(left > sizeof buf ? sizeof buf : left), got = 0, w = 0;
		if (!ReadFile(hf, buf, want, &got, NULL) || got != want || !WriteFile(ht, buf, got, &w, NULL) || w != got) {
			CloseHandle(hf);
			return -1;
		}
		left -= got;
	}
	CloseHandle(hf);
	size_t pad = (512 - (size_t)(sz.QuadPart % 512)) % 512;
	if (pad) {
		uint8_t z[512] = {0};
		DWORD w = 0;
		if (!WriteFile(ht, z, (DWORD)pad, &w, NULL) || w != (DWORD)pad)
			return -1;
	}
	return 0;
}

static int tar_add_tree(HANDLE ht, const wchar_t *dir, const char *prefix, int skip_go_sh)
{
	wchar_t pat[MAX_PATH + 8];
	swprintf(pat, sizeof pat / sizeof pat[0], L"%ls\\*", dir);
	WIN32_FIND_DATAW fd;
	HANDLE h = FindFirstFileW(pat, &fd);
	if (h == INVALID_HANDLE_VALUE)
		return -1;
	int r = 0;
	do {
		if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L".."))
			continue;
		if (skip_go_sh && !wcscmp(fd.cFileName, L"go.sh"))
			continue;
		wchar_t full[MAX_PATH];
		swprintf(full, MAX_PATH, L"%ls\\%ls", dir, fd.cFileName);
		char fn[256], tn[384];
		wide_to_utf8(fd.cFileName, fn, sizeof fn);
		snprintf(tn, sizeof tn, "%s/%s", prefix, fn);
		if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
			r |= tar_write_hdr(ht, tn, 0, '5');
			r |= tar_add_tree(ht, full, tn, 0);
		} else {
			r |= tar_add_file(ht, full, tn);
		}
	} while (r == 0 && FindNextFileW(h, &fd));
	FindClose(h);
	return r;
}

static int mkpayload_img(const wchar_t *out_img, const wchar_t *stage_dir, const wchar_t *const *raws, int nraws, wchar_t *err, size_t errcap)
{
	wchar_t tar_path[MAX_PATH + 16], go_path[MAX_PATH + 16];
	swprintf(tar_path, sizeof tar_path / sizeof tar_path[0], L"%ls.tar", out_img);
	swprintf(go_path, sizeof go_path / sizeof go_path[0], L"%ls\\go.sh", stage_dir);

	HANDLE ht = CreateFileW(tar_path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
	if (ht == INVALID_HANDLE_VALUE) {
		swprintf(err, errcap, L"ペイロード tar を作成できませんでした");
		return -1;
	}
	int ok = tar_add_file(ht, go_path, "ydk/go.sh") == 0 && tar_add_tree(ht, stage_dir, "ydk", 1) == 0;
	uint8_t z1k[1024] = {0};
	DWORD w = 0;
	ok = ok && WriteFile(ht, z1k, sizeof z1k, &w, NULL) && w == sizeof z1k;
	CloseHandle(ht);
	if (!ok) {
		DeleteFileW(tar_path);
		swprintf(err, errcap, L"ペイロード tar の生成に失敗しました");
		return -1;
	}

	const wchar_t *parts[8];
	uint64_t sizes[8], first_lba[8], last_lba[8];
	int nparts = 1 + nraws;
	parts[0] = tar_path;
	for (int i = 0; i < nraws; i++)
		parts[1 + i] = raws[i];

	uint64_t lba = 40;
	for (int i = 0; i < nparts; i++) {
		sizes[i] = file_size_w(parts[i]);
		uint64_t n = ((sizes[i] + 4095) / 4096) * 8;
		if (n == 0)
			n = 8;
		first_lba[i] = lba;
		last_lba[i] = lba + n - 1;
		lba += n;
	}
	uint64_t total_lba = lba + 40;

	static const uint8_t raw_guid[16] = {0xAF, 0x3D, 0xC6, 0x0F, 0x83, 0x84, 0x72, 0x47, 0x8E, 0x79, 0x3D, 0x69, 0xD8, 0x47, 0x7D, 0xE4};
	uint8_t *table = calloc(128, 128);
	for (int i = 0; i < nparts; i++) {
		uint8_t *e = table + i * 128;
		memcpy(e, raw_guid, 16);
		rand_uuid_le(e + 16);
		wr64(e + 32, first_lba[i]);
		wr64(e + 40, last_lba[i]);
		char nm[16];
		snprintf(nm, sizeof nm, "ydk%d", i + 1);
		put_utf16_name(e + 56, nm);
	}
	uint32_t tcrc = crc32_calc(table, 128 * 128);
	uint8_t dguid[16], mbr[512] = {0}, g1[512], g2[512];
	rand_uuid_le(dguid);
	mbr[446 + 2] = 0x02;
	mbr[446 + 4] = 0xEE;
	mbr[446 + 5] = mbr[446 + 6] = mbr[446 + 7] = 0xFF;
	wr32(mbr + 446 + 8, 1);
	wr32(mbr + 446 + 12, (uint32_t)(total_lba - 1));
	mbr[510] = 0x55;
	mbr[511] = 0xAA;
	make_gpt_hdr(g1, 1, total_lba - 1, 34, total_lba - 34, dguid, 2, tcrc);
	make_gpt_hdr(g2, total_lba - 1, 1, 34, total_lba - 34, dguid, total_lba - 33, tcrc);

	HANDLE ho = CreateFileW(out_img, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
	if (ho == INVALID_HANDLE_VALUE) {
		free(table);
		DeleteFileW(tar_path);
		swprintf(err, errcap, L"ペイロードイメージを作成できませんでした");
		return -1;
	}
	ok = WriteFile(ho, mbr, 512, &w, NULL) && WriteFile(ho, g1, 512, &w, NULL) && WriteFile(ho, table, 128 * 128, &w, NULL);
	const size_t CH = 4u << 20;
	uint8_t *buf = malloc(CH);
	if (!buf)
		ok = 0;
	for (int i = 0; ok && i < nparts; i++) {
		LARGE_INTEGER pos = {.QuadPart = (LONGLONG)(first_lba[i] * 512)};
		if (!SetFilePointerEx(ho, pos, NULL, FILE_BEGIN)) {
			ok = 0;
			break;
		}
		HANDLE hs = CreateFileW(parts[i], GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, NULL);
		if (hs == INVALID_HANDLE_VALUE) {
			ok = 0;
			break;
		}
		uint64_t left = sizes[i];
		while (left > 0 && ok) {
			DWORD want = (DWORD)(left > CH ? CH : left), got = 0;
			if (!ReadFile(hs, buf, want, &got, NULL) || got == 0 || !WriteFile(ho, buf, got, &w, NULL) || w != got) {
				ok = 0;
				break;
			}
			left -= got;
		}
		CloseHandle(hs);
	}
	if (ok) {
		LARGE_INTEGER bp = {.QuadPart = (LONGLONG)((total_lba - 33) * 512)};
		ok = SetFilePointerEx(ho, bp, NULL, FILE_BEGIN) && WriteFile(ho, table, 128 * 128, &w, NULL) && WriteFile(ho, g2, 512, &w, NULL);
	}
	free(buf);
	free(table);
	CloseHandle(ho);
	DeleteFileW(tar_path);
	if (!ok) {
		DeleteFileW(out_img);
		swprintf(err, errcap, L"ペイロードイメージの書き込みに失敗しました");
		return -1;
	}
	return 0;
}

/* --- 共有キャッシュ & dyld 抽出 (純 C: apfs.c + zbmdec.exe) --- */

struct dsc_list {
	char names[256][128];
	int n;
};

static void on_dyld_entry(const char *name, void *ctx)
{
	struct dsc_list *l = ctx;
	if (!strncmp(name, "dyld_shared_cache_arm64e", 24) && l->n < 256) {
		strncpy(l->names[l->n], name, 127);
		l->names[l->n][127] = 0;
		l->n++;
	}
}

static int extract_arm64_files(const wchar_t *root, const wchar_t *ipsw_dir, ydki_cb_t cb, void *ctx, volatile LONG *cancel, wchar_t *err,
			       size_t errcap)
{
	wchar_t arm_dir[MAX_PATH], cos_dmg[MAX_PATH], os_dmg[MAX_PATH], zbm[MAX_PATH];
	swprintf(arm_dir, MAX_PATH, L"%ls\\arm64", ipsw_dir);
	swprintf(cos_dmg, MAX_PATH, L"%ls\\cryptex-os.dmg", ipsw_dir);
	swprintf(os_dmg, MAX_PATH, L"%ls\\os.dmg", ipsw_dir);
	swprintf(zbm, MAX_PATH, L"%ls\\build\\zbmdec.exe", root);
	mkdirs_w(arm_dir);

	struct apfs a;
	if (apfs_open(&a, cos_dmg) < 0 || a.nvols < 1) {
		wchar_t ae[256];
		utf8_to_wide(a.err, ae, 256);
		swprintf(err, errcap, L"cryptex-os.dmg を開けませんでした: %ls", ae);
		return -1;
	}
	struct dsc_list dl = {0};
	apfs_vol_dir(&a, 0, "/System/Library/dyld", on_dyld_entry, &dl);
	if (dl.n == 0) {
		apfs_close(&a);
		swprintf(err, errcap, L"cryptex-os.dmg 内に ARM64e 共有キャッシュが見つかりませんでした");
		return -1;
	}

	for (int i = 0; i < dl.n; i++) {
		if (is_cancelled(cancel)) {
			apfs_close(&a);
			return 1;
		}
		wchar_t wn[128], dst[MAX_PATH + 64];
		utf8_to_wide(dl.names[i], wn, 128);
		swprintf(dst, sizeof dst / sizeof dst[0], L"%ls\\%ls", arm_dir, wn);
		int pct = (i * 420) / dl.n;
		wchar_t det[256];
		swprintf(det, 256, L"共有キャッシュを展開中 (%d / %d): %ls", i + 1, dl.n, wn);
		emit(cb, ctx, YDKI_STEP_EXTRACT, pct, L"ARM64 ファイルの展開とディスク作成...", det, NULL);
		if (file_exists_w(dst) && file_size_w(dst) > 0)
			continue;
		char ap[256];
		snprintf(ap, sizeof ap, "/System/Library/dyld/%s", dl.names[i]);
		if (apfs_extract_file(&a, 0, ap, dst, zbm) < 0) {
			wchar_t ae[256];
			utf8_to_wide(a.err, ae, 256);
			apfs_close(&a);
			swprintf(err, errcap, L"共有キャッシュ %ls の展開に失敗しました: %ls", wn, ae);
			return -1;
		}
	}
	apfs_close(&a);

	/* os.dmg から /usr/lib/dyld を直接抽出 (decmpfs type 8 LZVN を内蔵復号) */
	wchar_t dyld_dst[MAX_PATH + 32];
	swprintf(dyld_dst, sizeof dyld_dst / sizeof dyld_dst[0], L"%ls\\dyld", arm_dir);
	if (!file_exists_w(dyld_dst) || file_size_w(dyld_dst) == 0) {
		emit(cb, ctx, YDKI_STEP_EXTRACT, 450, L"ARM64 ファイルの展開とディスク作成...", L"/usr/lib/dyld を展開しています...",
		     L"os.dmg から /usr/lib/dyld を抽出しています...");
		struct apfs oa;
		if (apfs_open(&oa, os_dmg) < 0 || oa.nvols < 1) {
			swprintf(err, errcap, L"os.dmg を開けませんでした");
			return -1;
		}
		if (apfs_extract_file(&oa, 0, "/usr/lib/dyld", dyld_dst, zbm) < 0) {
			wchar_t ae[256];
			utf8_to_wide(oa.err, ae, 256);
			apfs_close(&oa);
			swprintf(err, errcap, L"/usr/lib/dyld の抽出に失敗しました: %ls", ae);
			return -1;
		}
		apfs_close(&oa);
	}

	/* GPU バンドルと isc.img を配置 */
	wchar_t src_b[MAX_PATH], dst_b[MAX_PATH], src_i[MAX_PATH], dst_i[MAX_PATH];
	swprintf(src_b, MAX_PATH, L"%ls\\download\\arm64\\reims-graphics.bundle", root);
	swprintf(dst_b, MAX_PATH, L"%ls\\reims-graphics.bundle", arm_dir);
	if (!dir_exists_w(dst_b) && dir_exists_w(src_b))
		copy_tree_w(src_b, dst_b);
	swprintf(src_i, MAX_PATH, L"%ls\\download\\arm64\\isc.img", root);
	swprintf(dst_i, MAX_PATH, L"%ls\\isc.img", arm_dir);
	if (!file_exists_w(dst_i) && file_exists_w(src_i))
		copy_sparse_file_w(src_i, dst_i);
	return 0;
}

/* --- AEA 復号実行 (build\aeadec.exe 直接呼び出し＋進捗監視) --- */

static int decrypt_one_aea(HINTERNET sess, const wchar_t *root, const wchar_t *aea_path, const wchar_t *out_dmg, const wchar_t *disp, int step_base,
			   int step_span, ydki_cb_t cb, void *ctx, volatile LONG *cancel, wchar_t *err, size_t errcap)
{
	if (file_exists_w(out_dmg) && file_size_w(out_dmg) > 0) {
		emit(cb, ctx, YDKI_STEP_DECRYPT, step_base + step_span, L"システムイメージを復号しています...", disp, L"復号済みファイルを再利用: %ls", disp);
		return 0;
	}
	wchar_t aeadec[MAX_PATH];
	swprintf(aeadec, MAX_PATH, L"%ls\\build\\aeadec.exe", root);
	if (!file_exists_w(aeadec)) {
		swprintf(err, errcap, L"復号ツール (build\\aeadec.exe) が見つかりません");
		return -1;
	}

	emit(cb, ctx, YDKI_STEP_DECRYPT, step_base, L"システムイメージを復号しています...", L"復号鍵を取得しています...", L"復号鍵を取得中: %ls", disp);
	uint8_t key[32];
	int kr = aea_extract_key(sess, aea_path, key, cancel, err, errcap);
	if (kr != 0)
		return kr;

	wchar_t key_path[MAX_PATH + 16], tmp_dmg[MAX_PATH + 16];
	swprintf(key_path, sizeof key_path / sizeof key_path[0], L"%ls.key", aea_path);
	swprintf(tmp_dmg, sizeof tmp_dmg / sizeof tmp_dmg[0], L"%ls.tmp", out_dmg);
	HANDLE hk = CreateFileW(key_path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
	DWORD w = 0;
	int kok = hk != INVALID_HANDLE_VALUE && WriteFile(hk, key, 32, &w, NULL) && w == 32;
	if (hk != INVALID_HANDLE_VALUE)
		CloseHandle(hk);
	if (!kok) {
		swprintf(err, errcap, L"一時鍵ファイルを作成できませんでした");
		return -1;
	}

	wchar_t cmd[MAX_PATH * 4 + 64];
	swprintf(cmd, sizeof cmd / sizeof cmd[0], L"\"%ls\" \"%ls\" \"%ls\" \"%ls\"", aeadec, aea_path, key_path, tmp_dmg);
	STARTUPINFOW si = {.cb = sizeof si};
	PROCESS_INFORMATION pi = {0};
	if (!CreateProcessW(aeadec, cmd, NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi)) {
		DeleteFileW(key_path);
		swprintf(err, errcap, L"aeadec.exe を起動できませんでした (%lu)", GetLastError());
		return -1;
	}
	uint64_t est = file_size_w(aea_path) * 2;
	emit(cb, ctx, YDKI_STEP_DECRYPT, step_base + 20, L"システムイメージを復号しています...", disp, L"復号と展開を実行中: %ls", disp);
	for (;;) {
		DWORD wr = WaitForSingleObject(pi.hProcess, 400);
		if (is_cancelled(cancel)) {
			TerminateProcess(pi.hProcess, 1);
			WaitForSingleObject(pi.hProcess, 3000);
			CloseHandle(pi.hThread);
			CloseHandle(pi.hProcess);
			DeleteFileW(key_path);
			DeleteFileW(tmp_dmg);
			return 1;
		}
		uint64_t cur = file_size_w(tmp_dmg);
		int frac = est ? (int)((cur * (uint64_t)(step_span - 20)) / est) : 0;
		if (frac > step_span - 20)
			frac = step_span - 20;
		wchar_t det[160];
		swprintf(det, 160, L"%ls を復号中... (%.2f GB 出力済み)", disp, (double)cur / 1e9);
		emit(cb, ctx, YDKI_STEP_DECRYPT, step_base + 20 + frac, L"システムイメージを復号しています...", det, NULL);
		if (wr == WAIT_OBJECT_0)
			break;
	}
	DWORD ec = 1;
	GetExitCodeProcess(pi.hProcess, &ec);
	CloseHandle(pi.hThread);
	CloseHandle(pi.hProcess);
	DeleteFileW(key_path);
	if (ec != 0 || !MoveFileExW(tmp_dmg, out_dmg, MOVEFILE_REPLACE_EXISTING)) {
		DeleteFileW(tmp_dmg);
		swprintf(err, errcap, L"%ls の復号に失敗しました (終了コード %lu)", disp, ec);
		return -1;
	}
	emit(cb, ctx, YDKI_STEP_DECRYPT, step_base + step_span, L"システムイメージを復号しています...", disp, L"復号完了: %ls (%.2f GB)", disp,
	     (double)file_size_w(out_dmg) / 1e9);
	return 0;
}

/* --- Recovery 直接駆動 (PowerShell / Python ゼロ) --- */

static double bmp_mean_luma(const wchar_t *path)
{
	HANDLE h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
	if (h == INVALID_HANDLE_VALUE)
		return 0.0;
	LARGE_INTEGER sz = {0};
	if (!GetFileSizeEx(h, &sz) || sz.QuadPart < 54 || sz.QuadPart > (32ll << 20)) {
		CloseHandle(h);
		return 0.0;
	}
	uint8_t *b = malloc((size_t)sz.QuadPart);
	DWORD got = 0;
	int ok = b && ReadFile(h, b, (DWORD)sz.QuadPart, &got, NULL) && got == (DWORD)sz.QuadPart && b[0] == 'B' && b[1] == 'M';
	CloseHandle(h);
	if (!ok) {
		free(b);
		return 0.0;
	}
	uint32_t off = rd32(b + 10);
	int32_t w = (int32_t)rd32(b + 18), hh = (int32_t)rd32(b + 22);
	uint16_t bpp = rd16(b + 28);
	int bypp = bpp / 8;
	if (w <= 0 || hh == 0 || bypp < 3 || off >= got) {
		free(b);
		return 0.0;
	}
	int ah = hh < 0 ? -hh : hh;
	uint32_t stride = (uint32_t)((w * bypp + 3) & ~3);
	double sum = 0;
	int cnt = 0;
	for (int y = 0; y < ah; y += 8) {
		uint64_t row = (uint64_t)off + (uint64_t)y * stride;
		if (row + (uint64_t)w * bypp > got)
			break;
		for (int x = 0; x < w; x += 16) {
			sum += b[row + (size_t)x * bypp];
			cnt++;
		}
	}
	free(b);
	return cnt ? sum / cnt : 0.0;
}

static void append_input_line(const wchar_t *inp_path, const char *line)
{
	HANDLE h = CreateFileW(inp_path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
	if (h == INVALID_HANDLE_VALUE)
		return;
	DWORD w = 0;
	WriteFile(h, line, (DWORD)strlen(line), &w, NULL);
	WriteFile(h, "\n", 1, &w, NULL);
	CloseHandle(h);
}

struct rec_pipe_ctx {
	HANDLE rd;
	FILE *logf;
	volatile LONG started;
	volatile LONG ok;
	volatile LONG failed;
	volatile LONG panicked;
	char fail_msg[256];
};

static DWORD WINAPI rec_pump_thread(void *arg)
{
	struct rec_pipe_ctx *c = arg;
	char buf[4096], line[1024];
	size_t ln = 0;
	DWORD got = 0;
	while (ReadFile(c->rd, buf, sizeof buf, &got, NULL) && got > 0) {
		if (c->logf) {
			fwrite(buf, 1, got, c->logf);
			fflush(c->logf);
		}
		for (DWORD i = 0; i < got; i++) {
			char ch = buf[i];
			if (ch == '\r')
				continue;
			if (ch == '\n' || ln + 1 >= sizeof line) {
				line[ln] = 0;
				if (!strstr(line, "echo ")) {
					if (strstr(line, "YDK-JOB-START"))
						InterlockedExchange(&c->started, 1);
					if (strstr(line, "YDK-JOB-OK"))
						InterlockedExchange(&c->ok, 1);
					const char *fl = strstr(line, "YDK-JOB-FAIL");
					if (fl) {
						strncpy(c->fail_msg, fl, sizeof c->fail_msg - 1);
						InterlockedExchange(&c->failed, 1);
					}
					if (strstr(line, "panic("))
						InterlockedExchange(&c->panicked, 1);
				}
				ln = 0;
			} else {
				line[ln++] = ch;
			}
		}
	}
	return 0;
}

static wchar_t *make_env_block_with(const wchar_t *const *extras, int nextras)
{
	wchar_t *cur = GetEnvironmentStringsW();
	if (!cur)
		return NULL;
	size_t cap = 65536, len = 0;
	wchar_t *out = malloc(cap * sizeof(wchar_t));
	if (!out) {
		FreeEnvironmentStringsW(cur);
		return NULL;
	}
	for (const wchar_t *p = cur; *p; p += wcslen(p) + 1) {
		const wchar_t *eq = wcschr(p, L'=');
		int skip = 0;
		if (eq && eq > p) {
			size_t kl = (size_t)(eq - p);
			for (int i = 0; i < nextras; i++) {
				const wchar_t *ee = wcschr(extras[i], L'=');
				if (ee && (size_t)(ee - extras[i]) == kl && !_wcsnicmp(p, extras[i], kl)) {
					skip = 1;
					break;
				}
			}
		}
		if (skip)
			continue;
		size_t l = wcslen(p) + 1;
		while (len + l + 2 > cap) {
			cap *= 2;
			out = realloc(out, cap * sizeof(wchar_t));
		}
		memcpy(out + len, p, l * sizeof(wchar_t));
		len += l;
	}
	FreeEnvironmentStringsW(cur);
	for (int i = 0; i < nextras; i++) {
		size_t l = wcslen(extras[i]) + 1;
		while (len + l + 2 > cap) {
			cap *= 2;
			out = realloc(out, cap * sizeof(wchar_t));
		}
		memcpy(out + len, extras[i], l * sizeof(wchar_t));
		len += l;
	}
	out[len] = 0;
	return out;
}

static int run_recovery_job(const wchar_t *root, const wchar_t *target_img, const wchar_t *payload_img, const wchar_t *nvram_override,
			    const wchar_t *log_dir, int cpus, int step_id, const wchar_t *headline, ydki_cb_t cb, void *ctx, volatile LONG *cancel,
			    wchar_t *err, size_t errcap)
{
	mkdirs_w(log_dir);
	wchar_t play[MAX_PATH], work[MAX_PATH], exe[MAX_PATH], dylib[MAX_PATH];
	swprintf(play, MAX_PATH, L"%ls\\build\\play-s3", root);
	swprintf(work, MAX_PATH, L"%ls\\download\\work", root);
	swprintf(exe, MAX_PATH, L"%ls\\ydkd-xnu.exe", play);
	swprintf(dylib, MAX_PATH, L"%ls\\xnu.dylib", play);

	wchar_t inp[MAX_PATH + 32], fbd[MAX_PATH + 32], nvr[MAX_PATH + 32], bootlog[MAX_PATH + 32];
	swprintf(inp, sizeof inp / sizeof inp[0], L"%ls\\input.txt", log_dir);
	swprintf(fbd, sizeof fbd / sizeof fbd[0], L"%ls\\fb.bmp", log_dir);
	if (nvram_override && nvram_override[0])
		wcsncpy(nvr, nvram_override, MAX_PATH + 31);
	else
		swprintf(nvr, sizeof nvr / sizeof nvr[0], L"%ls\\nvram.bin", log_dir);
	nvr[MAX_PATH + 31] = 0;
	swprintf(bootlog, sizeof bootlog / sizeof bootlog[0], L"%ls\\boot.log", log_dir);
	HANDLE hi = CreateFileW(inp, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
	if (hi != INVALID_HANDLE_VALUE)
		CloseHandle(hi);

	/* ydkd-xnu.exe の引数を play.ps1 -RecoveryGui と同一構成で組み立てる */
	wchar_t *cmd = calloc(8192, sizeof(wchar_t));
	if (!cmd)
		return -1;
	int pos = swprintf(cmd, 8192,
			   L"\"%ls\" --boot --watchdog=0 --mem=6144 --cpus=%d "
			   L"--boot-args=\"rd=disk0s1 ydk_recovery=1 ydk_lang=ja:0 -no_panic_dialog\" "
			   L"--disk=\"%ls\\basesystem26.img:ro\" --patchdir=\"%ls\\bs26\" --rtpatch=\"%ls\\rtpatch\" "
			   L"--nvram=\"%ls\" --disk=\"%ls\" --disk=\"%ls\"",
			   exe, cpus > 0 ? cpus : 6, work, work, work, nvr, target_img, payload_img);

	const wchar_t *k_play[3] = {L"xnu-kexts", L"gfx-kexts", L"hid-kexts"};
	for (int i = 0; i < 3; i++) {
		wchar_t kd[MAX_PATH + 32];
		swprintf(kd, sizeof kd / sizeof kd[0], L"%ls\\%ls", play, k_play[i]);
		if (dir_exists_w(kd))
			pos += swprintf(cmd + pos, 8192 - pos, L" --kextdir=\"%ls\"", kd);
	}
	const wchar_t *k_work[5] = {L"hid26", L"kdk26-kc", L"kdk26-apfs", L"kdk26-di", L"kdk26-fsc"};
	for (int i = 0; i < 5; i++) {
		wchar_t kd[MAX_PATH + 32];
		swprintf(kd, sizeof kd / sizeof kd[0], L"%ls\\%ls", work, k_work[i]);
		if (dir_exists_w(kd))
			pos += swprintf(cmd + pos, 8192 - pos, L" --kextdir=\"%ls\"", kd);
	}
	pos += swprintf(cmd + pos, 8192 - pos, L" --fb=1280x800 \"%ls\"", dylib);

	wchar_t e_inp[MAX_PATH + 48], e_fbd[MAX_PATH + 48];
	swprintf(e_inp, sizeof e_inp / sizeof e_inp[0], L"YDK_INPUT_FILE=%ls", inp);
	swprintf(e_fbd, sizeof e_fbd / sizeof e_fbd[0], L"YDK_FB_DUMP=%ls", fbd);
	const wchar_t *extras[6] = {L"YDK_PLAIN=1", L"YDK_TRAP=debug", L"YDK_FB_MINIMIZED=1", e_inp, e_fbd, L"YDK_FB_DUMP_EVERY=4"};
	wchar_t *envblk = make_env_block_with(extras, 6);

	SECURITY_ATTRIBUTES sa = {sizeof sa, NULL, TRUE};
	HANDLE prd = NULL, pwr = NULL;
	CreatePipe(&prd, &pwr, &sa, 0);
	SetHandleInformation(prd, HANDLE_FLAG_INHERIT, 0);

	STARTUPINFOW si = {.cb = sizeof si, .dwFlags = STARTF_USESTDHANDLES, .hStdOutput = pwr, .hStdError = pwr, .hStdInput = INVALID_HANDLE_VALUE};
	PROCESS_INFORMATION pi = {0};
	BOOL ok = CreateProcessW(exe, cmd, NULL, NULL, TRUE, CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT, envblk, play, &si, &pi);
	CloseHandle(pwr);
	free(envblk);
	free(cmd);
	if (!ok) {
		CloseHandle(prd);
		swprintf(err, errcap, L"Recovery 環境 (ydkd-xnu.exe) を起動できませんでした (%lu)", GetLastError());
		return -1;
	}

	struct rec_pipe_ctx pctx;
	memset(&pctx, 0, sizeof pctx);
	pctx.rd = prd;
	pctx.logf = _wfopen(bootlog, L"wb");
	HANDLE pth = CreateThread(NULL, 0, rec_pump_thread, &pctx, 0, NULL);

	DWORD t0 = GetTickCount();
	int lit = 0, tries = 0;
	DWORD next_send = 0;
	int timed_out = 0;
	const DWORD TIMEOUT_MS = 1200000u; /* 20 分 */

	emit(cb, ctx, step_id, 50, headline, L"Recovery 環境を起動しています（30〜60 秒ほどかかります）...", L"Recovery 環境を起動しました");

	for (;;) {
		DWORD wr = WaitForSingleObject(pi.hProcess, 1000);
		DWORD el_ms = GetTickCount() - t0;
		DWORD el_s = el_ms / 1000;

		if (is_cancelled(cancel)) {
			TerminateProcess(pi.hProcess, 1);
			WaitForSingleObject(pi.hProcess, 5000);
			break;
		}
		if (InterlockedCompareExchange(&pctx.panicked, 0, 0) || el_ms > TIMEOUT_MS) {
			timed_out = (el_ms > TIMEOUT_MS);
			TerminateProcess(pi.hProcess, 1);
			WaitForSingleObject(pi.hProcess, 5000);
			break;
		}

		int started = (int)InterlockedCompareExchange(&pctx.started, 0, 0);
		if (!started) {
			if (!lit) {
				wchar_t pat[MAX_PATH + 32];
				swprintf(pat, sizeof pat / sizeof pat[0], L"%ls\\fb-*.bmp", log_dir);
				WIN32_FIND_DATAW fd;
				HANDLE fh = FindFirstFileW(pat, &fd);
				if (fh != INVALID_HANDLE_VALUE) {
					do {
						wchar_t fp[MAX_PATH + 32];
						swprintf(fp, sizeof fp / sizeof fp[0], L"%ls\\%ls", log_dir, fd.cFileName);
						double lum = bmp_mean_luma(fp);
						DeleteFileW(fp);
						if (lum >= 15.0) {
							lit = 1;
							next_send = el_ms + 10000;
							emit(cb, ctx, step_id, 250, headline, L"Recovery 画面を検出しました。処理を開始します...",
							     L"Recovery 画面が起動しました (%lu 秒)", (unsigned long)el_s);
							break;
						}
					} while (FindNextFileW(fh, &fd));
					FindClose(fh);
				}
			} else if (el_ms >= next_send) {
				if (++tries > 10) {
					TerminateProcess(pi.hProcess, 1);
					WaitForSingleObject(pi.hProcess, 5000);
					break;
				}
				/* Shift+Cmd+T でターミナルを開き、ペイロードの go.sh を実行 */
				append_input_line(inp, "d e05b;d 2a;d 14;u 14;u 2a;u e05b");
				Sleep(4500);
				append_input_line(inp, "tmkdir -p /private/var/tmp/ydk\\n");
				Sleep(600);
				append_input_line(inp, "tfor d in /dev/rdisk*s1\\n");
				Sleep(600);
				append_input_line(inp,
						  "tdo [ \"$(dd if=$d bs=4096 count=1 2>/dev/null | head -c 9)\" = ydk/go.sh ] && dd if=$d bs=1m "
						  "2>/dev/null | tar -xqf - -C /private/var/tmp ydk/go.sh && echo $d > /private/var/tmp/ydk/dev\\n");
				Sleep(800);
				append_input_line(inp, "tdone\\n");
				Sleep(600);
				append_input_line(inp, "tsh /private/var/tmp/ydk/go.sh\\n");
				next_send = (GetTickCount() - t0) + 20000;
				emit(cb, ctx, step_id, 350, headline, L"Recovery ターミナルへ初期化コマンドを送信しました...", NULL);
			} else {
				wchar_t det[128];
				swprintf(det, 128, L"Recovery 環境の起動を待っています... (%lu:%02lu)", (unsigned long)(el_s / 60),
					 (unsigned long)(el_s % 60));
				emit(cb, ctx, step_id, lit ? 280 : 120, headline, det, NULL);
			}
		} else {
			wchar_t det[160];
			int pct = 450 + (int)(el_s < 200 ? el_s * 2 : 450);
			if (pct > 950)
				pct = 950;
			swprintf(det, 160, L"ディスク構成スクリプトを実行中... (経過 %lu:%02lu)", (unsigned long)(el_s / 60), (unsigned long)(el_s % 60));
			emit(cb, ctx, step_id, pct, headline, det, NULL);
		}
		if (wr == WAIT_OBJECT_0)
			break;
	}

	CloseHandle(pi.hThread);
	CloseHandle(pi.hProcess);
	WaitForSingleObject(pth, 5000);
	CloseHandle(pth);
	CloseHandle(prd);
	if (pctx.logf)
		fclose(pctx.logf);

	if (is_cancelled(cancel))
		return 1;
	if (InterlockedCompareExchange(&pctx.ok, 0, 0)) {
		emit(cb, ctx, step_id, 1000, headline, L"完了しました", L"Recovery 処理が正常に完了しました");
		return 0;
	}
	if (timed_out)
		swprintf(err, errcap, L"Recovery 処理がタイムアウトしました (ログ: %ls)", bootlog);
	else if (InterlockedCompareExchange(&pctx.panicked, 0, 0))
		swprintf(err, errcap, L"Recovery 起動中にカーネルパニックが発生しました (ログ: %ls)", bootlog);
	else if (pctx.fail_msg[0]) {
		wchar_t fm[256];
		utf8_to_wide(pctx.fail_msg, fm, 256);
		swprintf(err, errcap, L"Recovery 処理でエラーが発生しました: %ls", fm);
	} else
		swprintf(err, errcap, L"Recovery 処理が完了前に終了しました (ログ: %ls)", bootlog);
	return -1;
}

/* --- AOT キャッシュ作成 (build\play-a64\a64aot.exe 直接呼び出し) --- */

static int run_cmd_capture_last(const wchar_t *exe, wchar_t *cmd, char *last_line, size_t cap)
{
	SECURITY_ATTRIBUTES sa = {sizeof sa, NULL, TRUE};
	HANDLE pr = NULL, pw = NULL;
	if (!CreatePipe(&pr, &pw, &sa, 0))
		return -1;
	SetHandleInformation(pr, HANDLE_FLAG_INHERIT, 0);
	STARTUPINFOW si = {.cb = sizeof si, .dwFlags = STARTF_USESTDHANDLES, .hStdOutput = pw, .hStdError = pw};
	PROCESS_INFORMATION pi = {0};
	BOOL ok = CreateProcessW(exe, cmd, NULL, NULL, TRUE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi);
	CloseHandle(pw);
	if (!ok) {
		CloseHandle(pr);
		return -1;
	}
	char buf[4096];
	size_t len = 0;
	DWORD got = 0;
	while (len + 1 < sizeof buf && ReadFile(pr, buf + len, (DWORD)(sizeof buf - 1 - len), &got, NULL) && got > 0)
		len += got;
	buf[len] = 0;
	WaitForSingleObject(pi.hProcess, 10000);
	DWORD ec = 1;
	GetExitCodeProcess(pi.hProcess, &ec);
	CloseHandle(pi.hThread);
	CloseHandle(pi.hProcess);
	CloseHandle(pr);
	if (ec != 0)
		return -1;
	while (len > 0 && (buf[len - 1] == '\r' || buf[len - 1] == '\n' || buf[len - 1] == ' '))
		buf[--len] = 0;
	char *nl = strrchr(buf, '\n');
	const char *src = nl ? nl + 1 : buf;
	size_t sl = strlen(src);
	if (sl >= cap)
		sl = cap - 1;
	memcpy(last_line, src, sl);
	last_line[sl] = 0;
	return 0;
}

int ydki_build_aot(const wchar_t *root, const wchar_t *ipsw_dir, const wchar_t *version, int force_rebuild, ydki_cb_t cb, void *ctx,
		   volatile LONG *cancel, wchar_t *out_aot_root, size_t out_cap, wchar_t *err, size_t errcap)
{
	wchar_t aot_exe[MAX_PATH], arm_dir[MAX_PATH], dsc[MAX_PATH + 64];
	swprintf(aot_exe, MAX_PATH, L"%ls\\build\\play-a64\\a64aot.exe", root);
	swprintf(arm_dir, MAX_PATH, L"%ls\\arm64", ipsw_dir);
	swprintf(dsc, sizeof dsc / sizeof dsc[0], L"%ls\\dyld_shared_cache_arm64e", arm_dir);
	if (!file_exists_w(aot_exe)) {
		swprintf(err, errcap, L"AOT 変換ツール (build\\play-a64\\a64aot.exe) が見つかりません");
		return -1;
	}
	if (!file_exists_w(dsc)) {
		swprintf(err, errcap, L"共有キャッシュ (%ls) が見つかりません", dsc);
		return -1;
	}

	/* 共有キャッシュ UUID 取得 */
	uint8_t hd[0x68];
	HANDLE hf = CreateFileW(dsc, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
	DWORD got = 0;
	int hok = hf != INVALID_HANDLE_VALUE && ReadFile(hf, hd, sizeof hd, &got, NULL) && got == sizeof hd;
	if (hf != INVALID_HANDLE_VALUE)
		CloseHandle(hf);
	wchar_t uuid[36] = L"";
	if (hok) {
		for (int i = 0; i < 16; i++)
			swprintf(uuid + i * 2, 4, L"%02x", hd[0x58 + i]);
		uuid[32] = 0;
	}

	wchar_t parent[MAX_PATH], aot_root[MAX_PATH];
	wcsncpy(parent, ipsw_dir, MAX_PATH - 1);
	parent[MAX_PATH - 1] = 0;
	wchar_t *sl = wcsrchr(parent, L'\\');
	if (sl)
		*sl = 0;

	/* 既存候補を確認 (<dir>\aot → <dir>\aot-<ver> → 親\aot-<ver>) */
	const wchar_t *wver = (version && version[0]) ? version : L"27.3";
	wchar_t cands[3][MAX_PATH];
	swprintf(cands[0], MAX_PATH, L"%ls\\aot", ipsw_dir);
	swprintf(cands[1], MAX_PATH, L"%ls\\aot-%ls", ipsw_dir, wver);
	swprintf(cands[2], MAX_PATH, L"%ls\\aot-%ls", parent, wver);

	wchar_t cmd[MAX_PATH * 3 + 128];
	if (!force_rebuild && uuid[0]) {
		for (int i = 0; i < 3; i++) {
			if (!dir_exists_w(cands[i]))
				continue;
			swprintf(cmd, sizeof cmd / sizeof cmd[0], L"\"%ls\" --root \"%ls\" where", aot_exe, cands[i]);
			char vdir_u8[MAX_PATH] = "";
			if (run_cmd_capture_last(aot_exe, cmd, vdir_u8, sizeof vdir_u8) == 0) {
				wchar_t vdir[MAX_PATH], dm[MAX_PATH + 64];
				utf8_to_wide(vdir_u8, vdir, MAX_PATH);
				swprintf(dm, sizeof dm / sizeof dm[0], L"%ls\\%ls.dmaot", vdir, uuid);
				if (file_exists_w(dm)) {
					if (out_aot_root && out_cap > 0) {
						wcsncpy(out_aot_root, cands[i], out_cap - 1);
						out_aot_root[out_cap - 1] = 0;
					}
					emit(cb, ctx, YDKI_STEP_AOT, 1000, L"既存の高速化キャッシュを利用します", dm,
					     L"同じバージョンの高速化キャッシュが既に存在するためスキップしました");
					return 0;
				}
			}
		}
	}

	/* 新規作成先: 既に <dir>\aot-<ver> がある時だけそれを再利用、それ以外は <dir>\aot にまとめて管理する */
	if (dir_exists_w(cands[1]) && !dir_exists_w(cands[0]))
		wcsncpy(aot_root, cands[1], MAX_PATH - 1);
	else
		wcsncpy(aot_root, cands[0], MAX_PATH - 1);
	aot_root[MAX_PATH - 1] = 0;
	mkdirs_w(aot_root);

	const wchar_t *extras[1] = {L"YDK_A64_LOOP_PROMO=1"};
	wchar_t *envblk = make_env_block_with(extras, 1);

	/* 1) build-dmap */
	swprintf(cmd, sizeof cmd / sizeof cmd[0], L"\"%ls\" --root \"%ls\" build-dmap \"%ls\" / !/System/iOSSupport/", aot_exe, aot_root, arm_dir);
	STARTUPINFOW si = {.cb = sizeof si};
	PROCESS_INFORMATION pi = {0};
	emit(cb, ctx, YDKI_STEP_AOT, -1, L"高速化キャッシュ (AOT) を作成しています...", L"共有キャッシュを事前変換中（数分かかります）...",
	     L"共有キャッシュの AOT 変換を開始しました (出力先: %ls)", aot_root);
	if (!CreateProcessW(aot_exe, cmd, NULL, NULL, FALSE, CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT, envblk, root, &si, &pi)) {
		free(envblk);
		swprintf(err, errcap, L"a64aot.exe の起動に失敗しました");
		return -1;
	}
	DWORD t0 = GetTickCount();
	for (;;) {
		DWORD wr = WaitForSingleObject(pi.hProcess, 500);
		if (is_cancelled(cancel)) {
			TerminateProcess(pi.hProcess, 1);
			WaitForSingleObject(pi.hProcess, 3000);
			CloseHandle(pi.hThread);
			CloseHandle(pi.hProcess);
			free(envblk);
			return 1;
		}
		DWORD el_s = (GetTickCount() - t0) / 1000;
		wchar_t det[160];
		swprintf(det, 160, L"共有キャッシュを事前変換しています... (経過 %lu:%02lu)", (unsigned long)(el_s / 60), (unsigned long)(el_s % 60));
		emit(cb, ctx, YDKI_STEP_AOT, -1, L"高速化キャッシュ (AOT) を作成しています...", det, NULL);
		if (wr == WAIT_OBJECT_0)
			break;
	}
	DWORD ec = 1;
	GetExitCodeProcess(pi.hProcess, &ec);
	CloseHandle(pi.hThread);
	CloseHandle(pi.hProcess);
	if (ec != 0) {
		free(envblk);
		swprintf(err, errcap, L"共有キャッシュの AOT 変換に失敗しました (終了コード %lu)", ec);
		return -1;
	}

	/* 2) build-bin-dmap dyld */
	wchar_t dyld[MAX_PATH + 32];
	swprintf(dyld, sizeof dyld / sizeof dyld[0], L"%ls\\dyld", arm_dir);
	if (file_exists_w(dyld)) {
		emit(cb, ctx, YDKI_STEP_AOT, -1, L"dyld の高速化キャッシュを作成しています...", dyld, L"dyld の事前変換を実行中...");
		swprintf(cmd, sizeof cmd / sizeof cmd[0], L"\"%ls\" --root \"%ls\" build-bin-dmap \"%ls\"", aot_exe, aot_root, dyld);
		if (CreateProcessW(aot_exe, cmd, NULL, NULL, FALSE, CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT, envblk, root, &si, &pi)) {
			WaitForSingleObject(pi.hProcess, INFINITE);
			CloseHandle(pi.hThread);
			CloseHandle(pi.hProcess);
		}
	}
	free(envblk);
	if (out_aot_root && out_cap > 0) {
		wcsncpy(out_aot_root, aot_root, out_cap - 1);
		out_aot_root[out_cap - 1] = 0;
	}
	emit(cb, ctx, YDKI_STEP_AOT, 1000, L"高速化キャッシュの作成が完了しました", aot_root, L"高速化キャッシュを作成しました: %ls", aot_root);
	return 0;
}

static int run_aot_step(const wchar_t *root, const wchar_t *ipsw_dir, const char *ver_utf8, ydki_cb_t cb, void *ctx, volatile LONG *cancel,
			wchar_t *err, size_t errcap)
{
	wchar_t aot_exe[MAX_PATH], wver[32];
	swprintf(aot_exe, MAX_PATH, L"%ls\\build\\play-a64\\a64aot.exe", root);
	if (!file_exists_w(aot_exe)) {
		emit(cb, ctx, YDKI_STEP_AOT, 1000, L"高速化キャッシュの作成をスキップしました", L"a64aot.exe が見つからないためスキップしました",
		     L"a64aot.exe が見つからないため AOT 作成をスキップします");
		return 0;
	}
	utf8_to_wide(ver_utf8, wver, 32);
	return ydki_build_aot(root, ipsw_dir, wver, 0, cb, ctx, cancel, NULL, 0, err, errcap);
}

/* --- 事前チェック --- */

int ydki_check_prereqs(const wchar_t *root, wchar_t *err, size_t errcap)
{
	wchar_t p[MAX_PATH + 64];
	swprintf(p, sizeof p / sizeof p[0], L"%ls\\build\\play-s3\\ydkd-xnu.exe", root);
	if (!file_exists_w(p)) {
		swprintf(err, errcap, L"Recovery 実行環境 (build\\play-s3\\ydkd-xnu.exe) が見つかりません");
		return 0;
	}
	swprintf(p, sizeof p / sizeof p[0], L"%ls\\download\\work\\basesystem26.img", root);
	if (!file_exists_w(p)) {
		swprintf(err, errcap, L"Recovery イメージ (download\\work\\basesystem26.img) が見つかりません");
		return 0;
	}
	swprintf(p, sizeof p / sizeof p[0], L"%ls\\build\\aeadec.exe", root);
	if (!file_exists_w(p)) {
		swprintf(err, errcap, L"復号ツール (build\\aeadec.exe) が見つかりません");
		return 0;
	}
	swprintf(p, sizeof p / sizeof p[0], L"%ls\\build\\zbmdec.exe", root);
	if (!file_exists_w(p)) {
		swprintf(err, errcap, L"展開ツール (build\\zbmdec.exe) が見つかりません");
		return 0;
	}
	swprintf(p, sizeof p / sizeof p[0], L"%ls\\download\\arm64\\reims-graphics.bundle", root);
	if (!dir_exists_w(p)) {
		swprintf(err, errcap, L"GPU ゲストバンドル (download\\arm64\\reims-graphics.bundle) が見つかりません");
		return 0;
	}
	swprintf(p, sizeof p / sizeof p[0], L"%ls\\download\\arm64\\isc.img", root);
	if (!file_exists_w(p)) {
		swprintf(err, errcap, L"ARM64 補助イメージ (download\\arm64\\isc.img) が見つかりません");
		return 0;
	}
	return 1;
}

/* --- メイン 6 ステップ実行 --- */

int ydki_run_install(const wchar_t *root, const struct ydki_opts *opts, ydki_cb_t cb, void *ctx, volatile LONG *cancel,
		     wchar_t *out_image, size_t out_image_cap, wchar_t *err, size_t errcap)
{
	if (!ydki_check_prereqs(root, err, errcap))
		return -1;
	if (wcschr(opts->out_dir, L' ')) {
		swprintf(err, errcap, L"保存先フォルダのパスにスペースを含めないでください");
		return -1;
	}
	mkdirs_w(opts->out_dir);

	wchar_t target_img[MAX_PATH + 32];
	swprintf(target_img, sizeof target_img / sizeof target_img[0], L"%ls\\target.img", opts->out_dir);
	if (file_exists_w(target_img)) {
		struct apfs chk;
		struct apfs_bootinfo cbi;
		int complete = (apfs_open(&chk, target_img) == 0 && apfs_bootinfo(&chk, &cbi) == 0 && cbi.nsnap >= 1);
		apfs_close(&chk);
		if (complete) {
			swprintf(err, errcap, L"保存先に既に完成済みの macOS (target.img) が存在します。別のフォルダを指定してください");
			return -1;
		}
		/* 途中で中断・失敗した未完了イメージを削除してやり直す (ダウンロード・復号済みファイルは再利用) */
		DeleteFileW(target_img);
	}

	HINTERNET sess = http_open_session();
	if (!sess) {
		swprintf(err, errcap, L"ネットワーク通信 (WinHTTP) を初期化できませんでした");
		return -1;
	}

	/* === ステップ 1: IPSW インデックス解析＆ダウンロード === */
	emit(cb, ctx, YDKI_STEP_DOWNLOAD, 0, L"IPSW の構成情報を読み込んでいます...", opts->source, L"IPSW の解析を開始します: %ls", opts->source);
	struct zip_src z;
	if (zip_open_src(&z, sess, opts->source, cancel, err, errcap) < 0) {
		WinHttpCloseHandle(sess);
		return -1;
	}
	const struct zip_ent *bm_ent = zip_find(&z, "BuildManifest.plist");
	if (!bm_ent) {
		zip_close_src(&z);
		WinHttpCloseHandle(sess);
		swprintf(err, errcap, L"IPSW 内に BuildManifest.plist が見つかりません");
		return -1;
	}
	uint8_t *bm_raw = NULL;
	size_t bm_len = 0;
	int r = zip_read_mem(&z, bm_ent, &bm_raw, &bm_len, err, errcap);
	if (r != 0) {
		zip_close_src(&z);
		WinHttpCloseHandle(sess);
		return r;
	}
	struct ipsw_meta meta;
	if (parse_build_manifest((const char *)bm_raw, &meta, err, errcap) < 0) {
		free(bm_raw);
		zip_close_src(&z);
		WinHttpCloseHandle(sess);
		return -1;
	}
	wchar_t bm_path[MAX_PATH + 32], meta_path[MAX_PATH + 32];
	swprintf(bm_path, sizeof bm_path / sizeof bm_path[0], L"%ls\\BuildManifest.plist", opts->out_dir);
	swprintf(meta_path, sizeof meta_path / sizeof meta_path[0], L"%ls\\meta.json", opts->out_dir);
	HANDLE hbm = CreateFileW(bm_path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
	if (hbm != INVALID_HANDLE_VALUE) {
		DWORD w = 0;
		WriteFile(hbm, bm_raw, (DWORD)bm_len, &w, NULL);
		CloseHandle(hbm);
	}
	free(bm_raw);
	write_meta_json(meta_path, &meta, opts->source);

	wchar_t wver[32], wbld[32];
	utf8_to_wide(meta.version, wver, 32);
	utf8_to_wide(meta.build, wbld, 32);
	emit(cb, ctx, YDKI_STEP_DOWNLOAD, 10, L"IPSW ファイルをダウンロードしています...", wver, L"対象バージョン: macOS %ls (%ls)", wver, wbld);

	struct {
		const char *zname;
		const wchar_t *out_name;
		int required;
	} dl_list[9] = {
		{meta.os_rh, L"os.root_hash", 1},
		{meta.os_tc, L"os.trustcache", 0},
		{meta.cos_rh, L"cryptex-os.root_hash", 1},
		{meta.cos_tc, L"cryptex-os.trustcache", 1},
		{meta.capp_rh, L"cryptex-app.root_hash", 1},
		{meta.capp_tc, L"cryptex-app.trustcache", 1},
		{meta.capp, L"cryptex-app.dmg", 1},
		{meta.cos, L"cryptex-os.dmg.aea", 1},
		{meta.os, L"os.dmg.aea", 1},
	};
	uint64_t all_bytes = 0;
	for (int i = 0; i < 9; i++) {
		const struct zip_ent *e = zip_find(&z, dl_list[i].zname);
		if (e)
			all_bytes += e->usz;
	}
	uint64_t done_bytes = 0;
	for (int i = 0; i < 9; i++) {
		const struct zip_ent *e = zip_find(&z, dl_list[i].zname);
		if (!e) {
			if (dl_list[i].required) {
				zip_close_src(&z);
				WinHttpCloseHandle(sess);
				swprintf(err, errcap, L"IPSW 内に必須ファイル %ls が見つかりません", dl_list[i].out_name);
				return -1;
			}
			continue;
		}
		wchar_t dst[MAX_PATH + 32];
		swprintf(dst, sizeof dst / sizeof dst[0], L"%ls\\%ls", opts->out_dir, dl_list[i].out_name);
		r = zip_download_entry(&z, e, dst, dl_list[i].out_name, cb, ctx, done_bytes, all_bytes, err, errcap);
		if (r != 0) {
			zip_close_src(&z);
			WinHttpCloseHandle(sess);
			return r;
		}
		done_bytes += e->usz;
	}
	zip_close_src(&z);
	emit(cb, ctx, YDKI_STEP_DOWNLOAD, 1000, L"ダウンロードが完了しました", L"必要な IPSW ファイルを取得しました", L"ステップ 1 完了");

	/* === ステップ 2: システムイメージの復号 === */
	wchar_t os_aea[MAX_PATH + 32], os_dmg[MAX_PATH + 32], cos_aea[MAX_PATH + 32], cos_dmg[MAX_PATH + 32], capp_dmg[MAX_PATH + 32];
	swprintf(os_aea, sizeof os_aea / sizeof os_aea[0], L"%ls\\os.dmg.aea", opts->out_dir);
	swprintf(os_dmg, sizeof os_dmg / sizeof os_dmg[0], L"%ls\\os.dmg", opts->out_dir);
	swprintf(cos_aea, sizeof cos_aea / sizeof cos_aea[0], L"%ls\\cryptex-os.dmg.aea", opts->out_dir);
	swprintf(cos_dmg, sizeof cos_dmg / sizeof cos_dmg[0], L"%ls\\cryptex-os.dmg", opts->out_dir);
	swprintf(capp_dmg, sizeof capp_dmg / sizeof capp_dmg[0], L"%ls\\cryptex-app.dmg", opts->out_dir);

	r = decrypt_one_aea(sess, root, cos_aea, cos_dmg, L"cryptex-os.dmg", 0, 350, cb, ctx, cancel, err, errcap);
	if (r == 0)
		r = decrypt_one_aea(sess, root, os_aea, os_dmg, L"os.dmg", 350, 650, cb, ctx, cancel, err, errcap);
	WinHttpCloseHandle(sess);
	if (r != 0)
		return r;

	/* === ステップ 3: ARM64 共有キャッシュ / dyld 抽出 + 省容量 GPT ディスク作成 === */
	r = extract_arm64_files(root, opts->out_dir, cb, ctx, cancel, err, errcap);
	if (r != 0)
		return r;
	int size_gb = opts->size_gb >= 40 ? opts->size_gb : 80;
	r = mksparse_gpt(os_dmg, target_img, size_gb, cb, ctx, cancel, err, errcap);
	if (r != 0)
		return r;
	emit(cb, ctx, YDKI_STEP_EXTRACT, 1000, L"ディスクイメージを作成しました", target_img, L"ステップ 3 完了 (%d GB 省容量ディスク)", size_gb);

	/* === ステップ 4: Recovery 1/2 (ボリューム初期化・Data 構築・Cryptex 配置) === */
	SYSTEMTIME st;
	GetLocalTime(&st);
	wchar_t log_root[MAX_PATH + 64], log1[MAX_PATH + 64], log2[MAX_PATH + 64], stage1[MAX_PATH + 64], stage2[MAX_PATH + 64],
		pay_img[MAX_PATH + 32];
	swprintf(log_root, sizeof log_root / sizeof log_root[0], L"%ls\\build\\logs\\install-%04u%02u%02u-%02u%02u%02u", root, st.wYear, st.wMonth,
		 st.wDay, st.wHour, st.wMinute, st.wSecond);
	swprintf(log1, sizeof log1 / sizeof log1[0], L"%ls\\pass1", log_root);
	swprintf(log2, sizeof log2 / sizeof log2[0], L"%ls\\pass2", log_root);
	swprintf(stage1, sizeof stage1 / sizeof stage1[0], L"%ls\\payload", log1);
	swprintf(stage2, sizeof stage2 / sizeof stage2[0], L"%ls\\payload", log2);
	swprintf(pay_img, sizeof pay_img / sizeof pay_img[0], L"%ls\\_payload.img", opts->out_dir);
	mkdirs_w(stage1);
	mkdirs_w(stage2);

	const wchar_t *copy_files[6] = {L"BuildManifest.plist", L"os.root_hash", L"cryptex-os.root_hash", L"cryptex-os.trustcache",
					L"cryptex-app.root_hash", L"cryptex-app.trustcache"};
	for (int i = 0; i < 6; i++) {
		wchar_t s[MAX_PATH + 32], d[MAX_PATH + 64];
		swprintf(s, sizeof s / sizeof s[0], L"%ls\\%ls", opts->out_dir, copy_files[i]);
		swprintf(d, sizeof d / sizeof d[0], L"%ls\\%ls", stage1, copy_files[i]);
		CopyFileW(s, d, FALSE);
	}
	wchar_t bsrc[MAX_PATH], bdst[MAX_PATH + 64];
	swprintf(bsrc, MAX_PATH, L"%ls\\download\\arm64\\reims-graphics.bundle", root);
	swprintf(bdst, sizeof bdst / sizeof bdst[0], L"%ls\\reims-graphics.bundle", stage1);
	copy_tree_w(bsrc, bdst);

	uint64_t target_bytes = (uint64_t)size_gb * (1ull << 30);
	static const char kPass1Body[] =
		"mkdir /private/var/tmp/ydk/lock 2>/dev/null || exit 0\n"
		"exec >/dev/console 2>&1\n"
		"echo YDK-JOB-START\n"
		"PAY=$(cat /private/var/tmp/ydk/dev)\n"
		"RAW=${PAY%1}\n"
		"fail() { echo \"YDK-JOB-FAIL $*\"; sync; shutdown -h now; exit 1; }\n"
		"done_ok() { sync; echo YDK-JOB-OK; shutdown -h now; exit 0; }\n"
		"set -x\n"
		"TDEV=\n"
		"for d in /dev/disk?; do\n"
		"  diskutil info $d | grep -q \"($TARGET_BYTES Bytes)\" && TDEV=${d#/dev/}\n"
		"done\n"
		"[ -n \"$TDEV\" ] || { diskutil list; fail \"target disk not found\"; }\n"
		"synth() { diskutil list | awk -v p=\"${TDEV}s2\" '/Physical Store/ && $0 ~ p {print prev} {if ($1 ~ /^\\/dev\\/disk/) prev=$1}' | sed 's|^/dev/||'; }\n"
		"SYNTH=$(synth)\n"
		"[ -n \"$SYNTH\" ] || { diskutil list; fail \"container not found\"; }\n"
		"vol() { diskutil list /dev/$SYNTH | awk -v n=\"$1\" '/APFS Volume/ && index($0, \"APFS Volume \" n \" \") {print $NF; exit}'; }\n"
		"SYSVOL=$(diskutil list /dev/$SYNTH | awk '/APFS Volume/ && /Macintosh HD/ && !/Data/ {print $NF; exit}')\n"
		"[ -n \"$SYSVOL\" ] || { diskutil list; fail \"System volume not found\"; }\n"
		"T=/private/var/tmp\n"
		"SYS=$T/ipsw_sys\n"
		"mkdir -p $SYS\n"
		"PART=$(diskutil info /dev/${TDEV}s2 | sed -n 's/.*Disk Size:.*(\\([0-9]*\\) Bytes).*/\\1/p')\n"
		"if [ \"$PART\" -lt $((TARGET_BYTES - 1073741824)) ]; then\n"
		"  diskutil apfs resizeContainer /dev/${TDEV}s2 0 || fail resizeContainer\n"
		"fi\n"
		"diskutil unmount force /dev/$SYSVOL\n"
		"[ -n \"$(vol 'Macintosh HD - Data')\" ] || diskutil apfs addVolume /dev/$SYNTH APFS 'Macintosh HD - Data' -role D -nomount || fail \"addVolume Data\"\n"
		"[ -n \"$(vol Preboot)\" ] || diskutil apfs addVolume /dev/$SYNTH APFS Preboot -role B -nomount || fail \"addVolume Preboot\"\n"
		"[ -n \"$(vol VM)\" ] || diskutil apfs addVolume /dev/$SYNTH APFS VM -role V -nomount || fail \"addVolume VM\"\n"
		"[ -n \"$(vol Recovery)\" ] || diskutil apfs addVolume /dev/$SYNTH APFS Recovery -role R -nomount || fail \"addVolume Recovery\"\n"
		"[ -n \"$(vol Update)\" ] || diskutil apfs addVolume /dev/$SYNTH APFS Update -nomount || fail \"addVolume Update\"\n"
		"DATAVOL=$(vol 'Macintosh HD - Data')\n"
		"PBVOL=$(vol Preboot)\n"
		"[ -n \"$DATAVOL\" ] && [ -n \"$PBVOL\" ] || fail \"Data or Preboot missing\"\n"
		"DATAUUID=$(diskutil info /dev/$DATAVOL | awk '/Volume UUID:/{print $NF}')\n"
		"[ ${#DATAUUID} = 36 ] || fail \"Data UUID\"\n"
		"DATA=$T/ipsw_data\n"
		"PB=$T/ipsw_pb\n"
		"mkdir -p $DATA $PB\n"
		"diskutil unmount force /dev/$DATAVOL\n"
		"diskutil unmount force /dev/$PBVOL\n"
		"mount_apfs -o rdonly /dev/$SYSVOL $SYS || fail \"mount System\"\n"
		"mount_apfs /dev/$DATAVOL $DATA || fail \"mount Data\"\n"
		"mount_apfs /dev/$PBVOL $PB || fail \"mount Preboot\"\n"
		"if [ ! -f $PB/.ydk-data-done ]; then\n"
		"  ditto $SYS/System/Library/Templates/Data $DATA || fail \"ditto Data template\"\n"
		"  touch $PB/.ydk-data-done\n"
		"fi\n"
		"mkdir -p $DATA/Users/Shared $DATA/Applications $DATA/Library/GPUBundles $DATA/private/var/vm $DATA/private/var/tmp $DATA/private/tmp $DATA/private/var/folders $DATA/private/var/db/com.apple.xpc.launchd\n"
		"chmod 1777 $DATA/private/tmp $DATA/private/var/tmp $DATA/Users/Shared\n"
		"ST=$PB/.ydk-stage\n"
		"rm -rf $ST; mkdir -p $ST\n"
		"dd if=$PAY bs=1m 2>/dev/null | tar -xf - -C $ST --strip-components=1 || fail \"extract payload\"\n"
		"[ -f $ST/BuildManifest.plist ] || fail \"payload\"\n"
		"rm -rf $DATA/Library/GPUBundles/reims-graphics.bundle\n"
		"cp -R $ST/reims-graphics.bundle $DATA/Library/GPUBundles/ || fail \"copy GPU bundle\"\n"
		"chown -R 0:0 $DATA/Library/GPUBundles\n"
		"DP=$DATA/private/var/db/com.apple.xpc.launchd/disabled.plist\n"
		"{\n"
		"  printf '<?xml version=\"1.0\" encoding=\"UTF-8\"?>\\n'\n"
		"  printf '<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\\n'\n"
		"  printf '<plist version=\"1.0\"><dict>\\n'\n"
		"  printf '<key>com.apple.ospredictiond</key><true/>\\n'\n"
		"  printf '</dict></plist>\\n'\n"
		"} > $DP\n"
		"chown 0:0 $DP\n"
		"chmod 644 $DP\n"
		"G=$PB/$DATAUUID\n"
		"CS=System/Library/CoreServices\n"
		"C=$G/cryptex1/current\n"
		"mkdir -p $G/usr/standalone $G/$CS $C $PB/Cryptexes/OS $PB/Cryptexes/App $PB/Cryptexes/ExclaveOS $PB/Cryptexes/Incoming/OS $PB/Cryptexes/Incoming/App\n"
		"cp $ST/os.root_hash $G/usr/standalone/OS.dmg.root_hash || fail \"copy os.root_hash\"\n"
		"cp $SYS/$CS/SystemVersion.plist $G/$CS/SystemVersion.plist || fail \"copy SystemVersion\"\n"
		"cp $SYS/$CS/SystemVersion.plist $C/SystemVersion.plist\n"
		"cp $ST/BuildManifest.plist $C/BuildManifest.plist\n"
		"for k in os app; do\n"
		"  cp $ST/cryptex-$k.root_hash $C/$k.dmg.root_hash || fail \"copy $k root_hash\"\n"
		"  cp $ST/cryptex-$k.trustcache $C/$k.dmg.trustcache || fail \"copy $k trustcache\"\n"
		"done\n"
		"printf '\\x30\\x09\\x16\\x04IM4M\\x02\\x01\\x00' > $C/apticket.x86legacyap.im4m\n"
		"dd if=${RAW}2 of=$C/os.dmg bs=1m || fail \"copy os.dmg\"\n"
		"dd if=${RAW}3 of=$C/app.dmg bs=1m || fail \"copy app.dmg\"\n"
		"rm -f $C/os.clone.dmg\n"
		"cp -c $C/os.dmg $C/os.clone.dmg || fail \"clone os.dmg\"\n"
		"rm -rf $PB/.ydk-stage\n"
		"umount $SYS\n"
		"umount $DATA || fail \"umount Data\"\n"
		"umount $PB || fail \"umount Preboot\"\n"
		"diskutil unmountDisk force /dev/$SYNTH\n"
		"done_ok\n";

	wchar_t go1[MAX_PATH + 64];
	swprintf(go1, sizeof go1 / sizeof go1[0], L"%ls\\go.sh", stage1);
	FILE *fg1 = _wfopen(go1, L"wb");
	if (fg1) {
		fprintf(fg1, "#!/bin/sh\nTARGET_BYTES=%llu\n", (unsigned long long)target_bytes);
		fputs(kPass1Body, fg1);
		fclose(fg1);
	}
	const wchar_t *raws[2] = {cos_dmg, capp_dmg};
	emit(cb, ctx, YDKI_STEP_RECOVERY1, 20, L"macOS ボリュームを初期化しています (1/2)...", L"Recovery へ渡すペイロードを作成中...",
	     L"ステップ 4: ボリューム初期化用のペイロードを作成しています...");
	if (mkpayload_img(pay_img, stage1, raws, 2, err, errcap) < 0)
		return -1;
	r = run_recovery_job(root, target_img, pay_img, NULL, log1, opts->cpus, YDKI_STEP_RECOVERY1, L"macOS ボリュームを初期化しています (1/2)...", cb,
			     ctx, cancel, err, errcap);
	if (r != 0) {
		DeleteFileW(pay_img);
		return r;
	}

	/* System + Data ボリュームグループ結合 */
	char perr[256] = "";
	if (apfs_patch_volgroup(target_img, perr, sizeof perr) < 0) {
		DeleteFileW(pay_img);
		wchar_t we[256];
		utf8_to_wide(perr, we, 256);
		swprintf(err, errcap, L"ボリュームグループの結合に失敗しました: %ls", we);
		return -1;
	}

	/* === ステップ 5: Recovery 2/2 (起動スナップショット作成 + NVRAM AMFI 鍵設定 + 検証) === */
	static const char kPass2Body[] =
		"mkdir /private/var/tmp/ydk/lock 2>/dev/null || exit 0\n"
		"exec >/dev/console 2>&1\n"
		"echo YDK-JOB-START\n"
		"PAY=$(cat /private/var/tmp/ydk/dev)\n"
		"fail() { echo \"YDK-JOB-FAIL $*\"; sync; shutdown -h now; exit 1; }\n"
		"done_ok() { sync; echo YDK-JOB-OK; shutdown -h now; exit 0; }\n"
		"set -x\n"
		"ST2=/private/var/tmp/ydk_st2\n"
		"rm -rf $ST2; mkdir -p $ST2\n"
		"dd if=$PAY bs=1m 2>/dev/null | tar -xf - -C $ST2 --strip-components=1\n"
		"if [ -f $ST2/amfikeys.txt ]; then\n"
		"  nvram -f $ST2/amfikeys.txt || true\n"
		"fi\n"
		"TDEV=\n"
		"for d in /dev/disk?; do\n"
		"  diskutil info $d | grep -q \"($TARGET_BYTES Bytes)\" && TDEV=${d#/dev/}\n"
		"done\n"
		"[ -n \"$TDEV\" ] || { diskutil list; fail \"target disk not found\"; }\n"
		"synth() { diskutil list | awk -v p=\"${TDEV}s2\" '/Physical Store/ && $0 ~ p {print prev} {if ($1 ~ /^\\/dev\\/disk/) prev=$1}' | sed 's|^/dev/||'; }\n"
		"SYNTH=$(synth)\n"
		"[ -n \"$SYNTH\" ] || { diskutil list; fail \"container not found\"; }\n"
		"SYSVOL=$(diskutil list /dev/$SYNTH | awk '/APFS Volume/ && /Macintosh HD/ && !/Data/ {print $NF; exit}')\n"
		"[ -n \"$SYSVOL\" ] || { diskutil list; fail \"System volume not found\"; }\n"
		"SYS=/private/var/tmp/ipsw_sys\n"
		"mkdir -p $SYS\n"
		"snaps() { diskutil apfs listSnapshots /dev/$SYSVOL | grep -c 'Name: *com\\.apple\\.\\(os\\.update-\\|bless\\.\\)'; }\n"
		"diskutil unmount force /dev/$SYSVOL\n"
		"mount_apfs /dev/$SYSVOL $SYS || fail \"mount System\"\n"
		"[ \"$(snaps)\" = 0 ] && bless --folder $SYS/System/Library/CoreServices --bootefi --create-snapshot\n"
		"[ \"$(snaps)\" = 0 ] && bless --mount $SYS --bootefi --create-snapshot\n"
		"N=$(snaps)\n"
		"umount $SYS\n"
		"[ \"$N\" = 1 ] || fail \"snapshots: $N\"\n"
		"diskutil unmountDisk force /dev/$SYNTH\n"
		"done_ok\n";

	wchar_t amfi_src[MAX_PATH], amfi_dst[MAX_PATH + 64], target_nvram[MAX_PATH + 48];
	swprintf(amfi_src, MAX_PATH, L"%ls\\download\\amfi-key\\amfikeys.txt", root);
	swprintf(amfi_dst, sizeof amfi_dst / sizeof amfi_dst[0], L"%ls\\amfikeys.txt", stage2);
	swprintf(target_nvram, sizeof target_nvram / sizeof target_nvram[0], L"%ls.nvram", target_img);
	if (file_exists_w(amfi_src))
		CopyFileW(amfi_src, amfi_dst, FALSE);

	wchar_t go2[MAX_PATH + 64];
	swprintf(go2, sizeof go2 / sizeof go2[0], L"%ls\\go.sh", stage2);
	FILE *fg2 = _wfopen(go2, L"wb");
	if (fg2) {
		fprintf(fg2, "#!/bin/sh\nTARGET_BYTES=%llu\n", (unsigned long long)target_bytes);
		fputs(kPass2Body, fg2);
		fclose(fg2);
	}
	if (mkpayload_img(pay_img, stage2, NULL, 0, err, errcap) < 0)
		return -1;
	r = run_recovery_job(root, target_img, pay_img, target_nvram, log2, opts->cpus, YDKI_STEP_RECOVERY2, L"起動スナップショットを作成しています (2/2)...",
			     cb, ctx, cancel, err, errcap);
	DeleteFileW(pay_img);
	{
		wchar_t pay_rd[MAX_PATH + 48];
		swprintf(pay_rd, sizeof pay_rd / sizeof pay_rd[0], L"%ls.ydkread", pay_img);
		DeleteFileW(pay_rd);
	}
	if (r != 0)
		return r;

	/* APFS 検証 */
	struct apfs va;
	struct apfs_bootinfo bi;
	if (apfs_open(&va, target_img) < 0 || apfs_bootinfo(&va, &bi) < 0 || bi.nsnap != 1) {
		wchar_t ae[256];
		utf8_to_wide(va.err, ae, 256);
		apfs_close(&va);
		swprintf(err, errcap, L"作成したディスクの検証に失敗しました: %ls", ae);
		return -1;
	}
	apfs_close(&va);
	emit(cb, ctx, YDKI_STEP_RECOVERY2, 1000, L"起動スナップショットを作成しました", L"ディスク構成の検証に成功しました",
	     L"ディスク検証完了 (スナップショット数: %d、NVRAM に AMFI 鍵を保存済み)", bi.nsnap);

	/* === ステップ 6: 高速化キャッシュ (AOT) === */
	if (opts->build_aot) {
		r = run_aot_step(root, opts->out_dir, meta.version, cb, ctx, cancel, err, errcap);
		if (r != 0)
			return r;
	} else {
		emit(cb, ctx, YDKI_STEP_AOT, 1000, L"高速化キャッシュの作成はスキップされました", L"後からでも作成できます",
		     L"高速化キャッシュの作成はオプションでオフのためスキップしました");
	}

	if (out_image && out_image_cap > 0) {
		wcsncpy(out_image, target_img, out_image_cap - 1);
		out_image[out_image_cap - 1] = 0;
	}
	return 0;
}
