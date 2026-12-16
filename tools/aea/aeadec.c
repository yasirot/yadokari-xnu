/*
 * SPDX-License-Identifier: MIT
 *
 * aeadec: Apple の AEA1 (profile 1、AES-256-CTR と HMAC-SHA256、LZFSE) を解く。IPSW の中の .dmg.aea のため (internal/design/arm64.md)。
 *   aeadec <x.dmg.aea> <鍵 (32 バイト。aeakey.py)> <出力>
 * まとまり (256 個) ごとに、1 MB ずつの中身の大きさと SHA-256 が暗号で書いてある。展開した 1 MB ごとに SHA-256 を比べ、違えば止まる。
 * LZFSE の形は、公開されている形式の説明から書き起こした (bvx-、bvx2、bvxn)。
 */
#include <windows.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <immintrin.h>
typedef uint8_t u8; typedef uint16_t u16; typedef uint32_t u32; typedef uint64_t u64; typedef int32_t i32;

/* --- SHA-256、HMAC、HKDF --- */
static const u32 K[64] = {
	0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5, 0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
	0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da, 0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
	0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
	0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};
#define R(x, n) ((x) >> (n) | (x) << (32 - (n)))
static void comp(u32 h[8], const u8 *p)
{
	u32 w[64], s[8];
	for (int i = 0; i < 16; i++) { memcpy(&w[i], p + 4 * i, 4); w[i] = __builtin_bswap32(w[i]); }
	for (int i = 16; i < 64; i++) w[i] = w[i - 16] + (R(w[i - 15], 7) ^ R(w[i - 15], 18) ^ w[i - 15] >> 3) + w[i - 7] + (R(w[i - 2], 17) ^ R(w[i - 2], 19) ^ w[i - 2] >> 10);
	memcpy(s, h, 32);
	for (int i = 0; i < 64; i++) {
		u32 a = s[7] + (R(s[4], 6) ^ R(s[4], 11) ^ R(s[4], 25)) + ((s[4] & s[5]) ^ (~s[4] & s[6])) + K[i] + w[i], b = (R(s[0], 2) ^ R(s[0], 13) ^ R(s[0], 22)) + ((s[0] & s[1]) ^ (s[0] & s[2]) ^ (s[1] & s[2]));
		memmove(s + 1, s, 28); s[4] += a; s[0] = a + b;
	}
	for (int i = 0; i < 8; i++) h[i] += s[i];
}
static void sha(const u8 *pre, const u8 *d, size_t n, u8 out[32]) /* pre は 64 バイトか NULL */
{
	u32 h[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19}; u8 t[128] = {0}; size_t k = 0;
	if (pre) comp(h, pre);
	for (; n - k >= 64; k += 64) comp(h, d + k);
	size_t r = n - k, m = r < 56 ? 64 : 128; memcpy(t, d + k, r); t[r] = 0x80; u64 b = __builtin_bswap64((n + (pre ? 64 : 0)) * 8); memcpy(t + m - 8, &b, 8);
	comp(h, t); if (m == 128) comp(h, t + 64);
	for (int i = 0; i < 8; i++) { u32 v = __builtin_bswap32(h[i]); memcpy(out + 4 * i, &v, 4); }
}
static void hmac(const u8 *k, const u8 *d, size_t n, u8 out[32]) /* 鍵は 32 バイト */
{
	u8 p[64], q[32]; memset(p, 0x36, 64); for (int i = 0; i < 32; i++) p[i] ^= k[i]; sha(p, d, n, q); memset(p, 0x5c, 64); for (int i = 0; i < 32; i++) p[i] ^= k[i]; sha(p, q, 32, out);
}
static void hkdf(const u8 *salt, const u8 *ikm, const char *info, int hasnum, u32 num, u8 *out, size_t n)
{
	static const u8 zero[32]; u8 prk[32], t[32 + 32], o[32]; size_t il = strlen(info), got = 0; hmac(salt ? salt : zero, ikm, 32, prk);
	for (u8 c = 1; got < n; c++) { size_t l = 0; if (c > 1) { memcpy(t, o, 32); l = 32; } memcpy(t + l, info, il); l += il; if (hasnum) { memcpy(t + l, &num, 4); l += 4; } t[l++] = c; hmac(prk, t, l, o); size_t m = n - got < 32 ? n - got : 32; memcpy(out + got, o, m); got += m; }
}
/* --- AES-256-CTR (AES-NI) --- */
static void ctr(const u8 key[32], const u8 iv[16], u8 *d, size_t n)
{
	__m128i k[15], a = _mm_loadu_si128((const __m128i *)key), b = _mm_loadu_si128((const __m128i *)(key + 16)); k[0] = a; k[1] = b; int i = 2;
#define EX(rc) { __m128i t = _mm_shuffle_epi32(_mm_aeskeygenassist_si128(b, rc), 0xff); a = _mm_xor_si128(a, _mm_slli_si128(a, 4)); a = _mm_xor_si128(a, _mm_slli_si128(a, 8)); a = _mm_xor_si128(a, t); k[i++] = a; if (i < 15) { t = _mm_shuffle_epi32(_mm_aeskeygenassist_si128(a, 0), 0xaa); b = _mm_xor_si128(b, _mm_slli_si128(b, 4)); b = _mm_xor_si128(b, _mm_slli_si128(b, 8)); b = _mm_xor_si128(b, t); k[i++] = b; } }
	EX(1) EX(2) EX(4) EX(8) EX(16) EX(32) EX(64)
	u64 hi, lo; memcpy(&hi, iv, 8); memcpy(&lo, iv + 8, 8); hi = __builtin_bswap64(hi); lo = __builtin_bswap64(lo);
	for (size_t o = 0; o < n; o += 16) {
		__m128i x = _mm_xor_si128(_mm_set_epi64x((long long)__builtin_bswap64(lo), (long long)__builtin_bswap64(hi)), k[0]); for (int r = 1; r < 14; r++) x = _mm_aesenc_si128(x, k[r]); x = _mm_aesenclast_si128(x, k[14]);
		if (!++lo) hi++;
		if (n - o >= 16) _mm_storeu_si128((__m128i *)(d + o), _mm_xor_si128(x, _mm_loadu_si128((const __m128i *)(d + o)))); else { u8 t[16]; _mm_storeu_si128((__m128i *)t, x); for (size_t j = 0; j < n - o; j++) d[o + j] ^= t[j]; }
	}
}
/* --- LZFSE --- */
struct ent { u8 k, vb; u16 sym; i32 delta; u32 base; };
static int table(struct ent *t, int ns, const u16 *f, int n, const u8 *vb, const u32 *base)
{
	int c = __builtin_clz((unsigned)ns), at = 0;
	for (int i = 0; i < n; i++) {
		int q = f[i]; if (!q) continue; if (at + q > ns) return -1;
		int k = __builtin_clz((unsigned)q) - c, j0 = ((2 * ns) >> k) - q;
		for (int j = 0; j < q; j++, at++) { t[at].sym = (u16)i; t[at].vb = vb ? vb[i] : 0; t[at].base = base ? base[i] : 0; if (j < j0) { t[at].k = (u8)k; t[at].delta = ((q + j) << k) - ns; } else { t[at].k = (u8)(k - 1); t[at].delta = (j - j0) << (k - 1); } }
	}
	return at == ns || at == 0 ? 0 : -1;
}
struct in { u64 a; int n; const u8 *p, *lo; };
static inline u64 lsb(u64 v, int n) { return n >= 64 ? v : v & ((1ull << n) - 1); }
static int in_init(struct in *s, int bits, const u8 *end, const u8 *lo)
{
	s->lo = lo; s->a = 0;
	if (bits) { if (end - lo < 8) return -1; s->p = end - 8; memcpy(&s->a, s->p, 8); s->n = bits + 64; } else { if (end - lo < 7) return -1; s->p = end - 7; memcpy(&s->a, s->p, 7); s->n = 56; }
	return s->n < 56 || s->n >= 64 || s->a >> s->n ? -1 : 0;
}
static inline int refill(struct in *s)
{
	int n = (63 - s->n) & ~7; const u8 *p = s->p - (n >> 3); if (p < s->lo) return -1; u64 v; memcpy(&v, p, 8); s->p = p; s->a = (n ? s->a << n : s->a) | lsb(v, n); s->n += n; return 0;
}
static inline u64 pull(struct in *s, int n) { s->n -= n; u64 v = s->a >> s->n; s->a = lsb(s->a, s->n); return v; }
static const u8 LX[20] = {[16] = 2, 3, 5, 8}, MX[20] = {[16] = 3, 5, 8, 11}; static u8 DX[64]; static u32 LB[20], MB[20], DB[64];
static void lz_init(void) { u32 l = 0, m = 0, d = 0; for (int i = 0; i < 20; i++) { LB[i] = l; l += 1u << LX[i]; MB[i] = m; m += 1u << MX[i]; } for (int i = 0; i < 64; i++) { DX[i] = (u8)(i / 4); DB[i] = d; d += 1u << DX[i]; } }
static int lzvn(const u8 *s, const u8 *e, u8 *o, u8 *oe, u8 *os)
{
	size_t D = 0;
	while (s < e) {
		u32 c = *s, L = 0, M = 0;
		if (c == 6) return o == oe ? 0 : -1;
		if (c == 0x0e || c == 0x16) { s++; continue; }
		if (c == 0xe0) { L = s[1] + 16u; s += 2; } else if (c > 0xe0 && c < 0xf0) { L = c & 15; s++; }
		else if (c == 0xf0) { M = s[1] + 16u; s += 2; } else if (c > 0xf0) { M = c & 15; s++; }
		else if (c >= 0xa0 && c < 0xc0) { u16 v; memcpy(&v, s + 1, 2); L = c >> 3 & 3; M = ((c & 7) << 2 | (v & 3)) + 3; D = v >> 2; s += 3; }
		else if ((c & 0xf0) == 0x70 || (c & 0xf0) == 0xd0) return -1;
		else { L = c >> 6; M = (c >> 3 & 7) + 3; if ((c & 7) == 7) { u16 v; memcpy(&v, s + 1, 2); D = v; s += 3; } else if ((c & 7) == 6) { if (c < 0x40) return -1; s++; } else { D = (c & 7) << 8 | s[1]; s += 2; } }
		if (L > (size_t)(oe - o) || L > (size_t)(e - s)) return -1; memcpy(o, s, L); o += L; s += L;
		if (M) { if (!D || D > (size_t)(o - os) || M > (size_t)(oe - o)) return -1; for (u32 i = 0; i < M; i++, o++) *o = o[-(ptrdiff_t)D]; }
	}
	return -1;
}
static int lzfse(const u8 *s, size_t n, u8 *out, size_t cap)
{
	const u8 *e = s + n; u8 *o = out, *oe = out + cap;
	for (;;) {
		u32 mg, raw; if (e - s < 4) return -1; memcpy(&mg, s, 4); if (mg == 0x24787662) return o == oe ? 0 : -2;
		if (e - s < 8) return -1; memcpy(&raw, s + 4, 4); if (raw > (size_t)(oe - o)) return -3;
		if (mg == 0x2d787662) { if (raw > (size_t)(e - s - 8)) return -1; memcpy(o, s + 8, raw); o += raw; s += 8 + raw; continue; }
		if (mg == 0x6e787662) { u32 pl; memcpy(&pl, s + 8, 4); if (pl > (size_t)(e - s - 12) || lzvn(s + 12, s + 12 + pl, o, o + raw, out)) return -4; o += raw; s += 12 + pl; continue; }
		if (mg != 0x32787662) return -5;
		u64 v[3]; memcpy(v, s + 8, 24);
#define F(w, at, b) ((u32)(v[w] >> (at) & ((1u << (b)) - 1)))
		u32 nl = F(0, 0, 20), lp = F(0, 20, 20), nm = F(0, 40, 20), mp = F(1, 40, 20), hs = (u32)v[2]; int lbits = (int)F(0, 60, 3) - 7, mbits = (int)F(1, 60, 3) - 7; u32 ls[4] = {F(1, 0, 10), F(1, 10, 10), F(1, 20, 10), F(1, 30, 10)}, st[3] = {F(2, 32, 10), F(2, 42, 10), F(2, 52, 10)};
		if (hs < 32 || (size_t)(e - s) < (size_t)hs + lp + mp || nl > 40000 || nl % 4 || st[0] > 63 || st[1] > 63 || st[2] > 255) return -6;
		u16 fq[360] = {0}; const u8 *p = s + 32, *pe = s + hs; u32 ac = 0; int an = 0;
		static const signed char fn[32] = {2, 3, 2, 5, 2, 3, 2, 8, 2, 3, 2, 5, 2, 3, 2, 14, 2, 3, 2, 5, 2, 3, 2, 8, 2, 3, 2, 5, 2, 3, 2, 14}, fv[32] = {0, 2, 1, 4, 0, 3, 1, -1, 0, 2, 1, 5, 0, 3, 1, -1, 0, 2, 1, 6, 0, 3, 1, -1, 0, 2, 1, 7, 0, 3, 1, -1};
		for (int i = 0; hs > 32 && i < 360; i++) { while (p < pe && an + 8 <= 32) { ac |= (u32)*p++ << an; an += 8; } int b = ac & 31, k = fn[b]; fq[i] = (u16)(k == 8 ? 8 + (ac >> 4 & 15) : k == 14 ? 24 + (ac >> 4 & 0x3ff) : (u32)fv[b]); if (k > an) return -7; ac >>= k; an -= k; }
		static __thread struct ent TL[64], TM[64], TD[256], TX[1024]; static __thread u8 lit[40064];
		if (table(TL, 64, fq, 20, LX, LB) || table(TM, 64, fq + 20, 20, MX, MB) || table(TD, 256, fq + 40, 64, DX, DB) || table(TX, 1024, fq + 104, 256, NULL, NULL)) return -8;
		struct in r; const u8 *q = s + hs;
		if (nl) { if (in_init(&r, lbits, q + lp, s)) return -9; for (u32 i = 0; i < nl; i += 4) { if (refill(&r)) return -10; for (int j = 0; j < 4; j++) { const struct ent *t = &TX[ls[j]]; lit[i + (u32)j] = (u8)t->sym; ls[j] = (u32)(t->delta + (i32)pull(&r, t->k)); } } }
		q += lp; if (in_init(&r, mbits, q + mp, s)) return -11; const u8 *lx = lit, *le = lit + nl; size_t D = 0; u8 *bs = o;
		for (u32 i = 0; i < nm; i++) {
			if (refill(&r)) return -12; u32 val[3]; const struct ent *tb[3] = {TL, TM, TD};
			for (int j = 0; j < 3; j++) { const struct ent *t = &tb[j][st[j]]; u64 w = pull(&r, t->k + t->vb); st[j] = (u32)(t->delta + (i32)(w >> t->vb)); val[j] = t->base + (u32)lsb(w, t->vb); }
			if (val[2]) D = val[2];
			if (val[0] > (size_t)(le - lx) || val[0] + (size_t)val[1] > (size_t)(oe - o)) return -13; memcpy(o, lx, val[0]); o += val[0]; lx += val[0];
			if (val[1]) { if (!D || D > (size_t)(o - out)) return -14; if (D >= val[1]) { memcpy(o, o - D, val[1]); o += val[1]; } else for (u32 x = 0; x < val[1]; x++, o++) *o = o[-(ptrdiff_t)D]; }
		}
		if (o != bs + raw) return -15; s += (size_t)hs + lp + mp;
	}
}
/* --- 入れ物 --- */
static u8 amk[32]; static u32 segsz, per; static u64 total, nseg; static HANDLE in, outf; static u64 *cpos; static volatile LONG next_c, bad, done_c;
static int rd(HANDLE h, u64 at, void *b, size_t n) { while (n) { OVERLAPPED v = {.Offset = (DWORD)at, .OffsetHigh = (DWORD)(at >> 32)}; DWORD g = 0, w = n > 1 << 28 ? 1 << 28 : (DWORD)n; if (!ReadFile(h, b, w, &g, &v) || !g) return -1; at += g; b = (u8 *)b + g; n -= g; } return 0; }
static int heads(u32 c, u8 *h) { u8 ck[32], k[80]; hkdf(NULL, amk, "AEA_CK", 1, c, ck, 32); hkdf(NULL, ck, "AEA_CHEK", 0, 0, k, 80); if (rd(in, cpos[c], h, 40 * per)) return -1; ctr(k + 32, k + 64, h, 40 * per); return 0; }
static DWORD WINAPI work(void *a)
{
	(void)a; u8 *h = malloc(40 * per), *b = malloc(segsz + 4096), *o = malloc(segsz);
	for (;;) {
		u32 c = (u32)InterlockedIncrement(&next_c) - 1; if ((u64)c * per >= nseg || bad) break;
		u8 ck[32]; hkdf(NULL, amk, "AEA_CK", 1, c, ck, 32); if (heads(c, h)) { InterlockedIncrement(&bad); break; } u64 at = cpos[c] + 40 * per + 32 + 32 * per;
		for (u32 j = 0; j < per && (u64)c * per + j < nseg; j++) {
			u32 osz, csz; memcpy(&osz, h + 40 * j, 4); memcpy(&csz, h + 40 * j + 4, 4); u8 k[80], d[32]; hkdf(NULL, ck, "AEA_SK", 1, j, k, 80);
			if (osz > segsz || csz > segsz + 4096 || rd(in, at, b, csz)) { printf("読めない: まとまり %u、%u\n", c, j); InterlockedIncrement(&bad); break; }
			ctr(k + 32, k + 64, b, csz); int r = 0; const u8 *p = b; if (csz != osz) { r = lzfse(b, csz, o, osz); p = o; }
			if (!r) { sha(NULL, p, osz, d); r = memcmp(d, h + 40 * j + 8, 32) ? 99 : 0; }
			if (r) { printf("中身が合わない: まとまり %u、%u (%d、%u → %u)\n", c, j, r, csz, osz); InterlockedIncrement(&bad); break; }
			u64 w = ((u64)c * per + j) * segsz; OVERLAPPED v = {.Offset = (DWORD)w, .OffsetHigh = (DWORD)(w >> 32)}; DWORD g; if (!WriteFile(outf, p, osz, &g, &v) || g != osz) { printf("書けない %lu\n", GetLastError()); InterlockedIncrement(&bad); break; } at += csz;
		}
		InterlockedIncrement(&done_c);
	}
	return 0;
}
int main(int argc, char **argv)
{
	setvbuf(stdout, NULL, _IONBF, 0); lz_init(); u8 key[32], h[12], pr[144], hd[64]; FILE *f = argc == 4 ? fopen(argv[2], "rb") : NULL; if (!f || fread(key, 1, 32, f) != 32) { puts("aeadec <入力> <鍵> <出力>"); return 2; } fclose(f);
	in = CreateFileA(argv[1], GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL); if (in == INVALID_HANDLE_VALUE || rd(in, 0, h, 12) || memcmp(h, "AEA1", 4) || h[4] != 1) { puts("AEA1 の profile 1 でない"); return 2; }
	u32 n, idw; memcpy(&n, h + 8, 4); memcpy(&idw, h + 4, 4); u64 at = 12 + n; rd(in, at, pr, 144); hkdf(pr, key, "AEA_AMK", 1, idw, amk, 32);
	u8 k[80]; hkdf(NULL, amk, "AEA_RHEK", 0, 0, k, 80); memcpy(hd, pr + 64, 48); ctr(k + 32, k + 64, hd, 48); u64 enc; memcpy(&total, hd, 8); memcpy(&enc, hd + 8, 8); memcpy(&segsz, hd + 16, 4); memcpy(&per, hd + 20, 4);
	if (hd[24] != 'e' || hd[25] != 2 || segsz > 1 << 24 || per > 4096 || !segsz || !per) { puts("見出しが読めない (鍵が違うか、知らない形)"); return 2; }
	nseg = (total + segsz - 1) / segsz; u32 nc = (u32)((nseg + per - 1) / per); cpos = calloc(nc + 1, 8); u8 *t = malloc(40 * per); cpos[0] = at + 144;
	for (u32 c = 0; c < nc; c++) { if (heads(c, t)) return 2; u64 q = cpos[c] + 40 * per + 32 + 32 * per; for (u32 j = 0; j < per; j++) { u32 z; memcpy(&z, t + 40 * j + 4, 4); q += z; } cpos[c + 1] = q; }
	LARGE_INTEGER sz; GetFileSizeEx(in, &sz); printf("%llu バイト、1 MB が %llu 個。まとまりの終わり %llu / ファイル %lld\n", (unsigned long long)total, (unsigned long long)nseg, (unsigned long long)cpos[nc], sz.QuadPart);
	outf = CreateFileA(argv[3], GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL); if (outf == INVALID_HANDLE_VALUE) { puts("出力を作れない"); return 2; } LARGE_INTEGER e = {.QuadPart = (LONGLONG)total}; SetFilePointerEx(outf, e, NULL, FILE_BEGIN); SetEndOfFile(outf);
	HANDLE th[12]; for (int i = 0; i < 12; i++) th[i] = CreateThread(NULL, 1 << 20, work, NULL, 0, NULL); WaitForMultipleObjects(12, th, TRUE, INFINITE); CloseHandle(outf);
	printf("%s: まとまり %ld / %u、違い %ld\n", bad ? "失敗" : "全部の SHA-256 が一致", done_c, nc, bad); return bad != 0;
}