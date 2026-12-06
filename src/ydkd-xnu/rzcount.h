/*
 * SPDX-License-Identifier: MIT
 *
 * red zone の重なりの数え (internal/design/redzone-veh.md の「実験 E13」)。環境変数 YDK_RZ_COUNT=1 の時だけ使う (既定は使わない)。
 *
 * 例外ごとに、Windows が VEH のために積む記録 (CONTEXT、EXCEPTION_RECORD、XSAVE の見出しと拡張の成分) が、ゲストの
 * [Rsp-128, Rsp) (System V の red zone) に入ったかを、rip ごとに数える。ydkproc (VEH の口) は本当の記録の番地で、
 * ydkd-xnu (デバッガーの口) は記録を積まないので、E13 で確かめた式 (rzc_predict) で「VEH なら重なったか」を出す。
 *
 * 表はプロセスごとのファイル (YDK_RZ_DIR、既定は今のディレクトリの rz-<Windows の pid>.bin) を区画にして置く。
 * ydkproc は TerminateProcess で終わるので、終わりに書き出す所が無い。区画のページはプロセスが消えてもシステムが
 * ファイルに書く。ydkproc と ydkd-xnu は同じファイルを開く (見出しの名前とスライドは ydkd-xnu が書く)。
 * 読むのは exp/e13-veh-frame/rzsum.py。
 *
 * VEH の中で使うので、錠もヒープも stdio も使わない (Interlocked だけ)。
 */
#ifndef YDK_RZCOUNT_H
#define YDK_RZCOUNT_H

#include <windows.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define RZC_MAGIC 0x31435a524b4459ull /* "YDKRZC1" */
#define RZC_VERSION 1
#define RZC_CAP_SHIFT 14
#define RZC_CAP (1u << RZC_CAP_SHIFT) /* rip の欄の数 */
#define RZC_PROBE 64
#define RZC_KINDS 8

/* 例外の種類 */
enum { RZK_PF_R, RZK_PF_W, RZK_PF_X, RZK_SYS_INT3, RZK_INT3, RZK_UD, RZK_OTHER };

struct rzc_ent {
	volatile LONG64 rip; /* 0 = 空き */
	volatile LONG n;      /* この rip の例外の数 */
	volatile LONG n_ovl;  /* うち記録が red zone に入った数 */
	volatile LONG kinds;  /* 種類のビット (1 << RZK_*) */
	volatile LONG max_ovl; /* red zone に入ったバイトの一番多い数 (0〜128) */
	volatile LONG64 mask_or; /* 重なった時の XSTATE のマスクの OR */
};

struct rzc_hdr {
	uint64_t magic;
	uint32_t version;
	uint32_t mode;        /* 1: VEH の本当の記録 (ydkproc)、2: デバッガーの口の見込み (ydkd-xnu) */
	uint32_t winpid;
	int32_t upid;         /* ydkd-xnu が書く */
	char name[64];        /* ydkd-xnu が書く (分かった時) */
	uint64_t slide;       /* 共有キャッシュのスライド (ydkd-xnu が書く。影を置いた時) */
	uint64_t enabled;     /* GetEnabledXStateFeatures */
	volatile LONG64 n_exc, n_ovl, n_noxs, n_dropped;
	volatile LONG64 kind_n[RZC_KINDS], kind_ovl[RZC_KINDS];
	volatile LONG64 ovl_hist[17]; /* 重なったバイト: 0、1〜8、…、121〜128 */
	volatile LONG64 n_ymm;        /* マスクの bit 2 (YMM の上半分) が立っていた数 */
	volatile LONG64 n_top_other;  /* 一番上の書いたものが YMM でも見出しでもなかった数 (この PC では 0 のはず) */
	volatile LONG n_used;
	uint8_t pad[4096 - 8 - 4 * 4 - 64 - 8 * 2 - 8 * 4 - 8 * RZC_KINDS * 2 - 8 * 17 - 8 * 2 - 4];
	struct rzc_ent ent[RZC_CAP];
};
_Static_assert(sizeof(struct rzc_ent) == 32, "rzc_ent");
_Static_assert(offsetof(struct rzc_hdr, ent) == 4096, "rzc_hdr");

/* YDK_RZ_COUNT=1 なら、プロセス winpid の表を開く (無ければ作る)。使わない・開けない時は NULL */
static inline struct rzc_hdr *rzc_open(uint32_t winpid, uint32_t mode)
{
	const char *on = getenv("YDK_RZ_COUNT");
	if (!on || strcmp(on, "1"))
		return NULL;
	const char *dir = getenv("YDK_RZ_DIR");
	char path[MAX_PATH];
	snprintf(path, sizeof path, "%s%srz-%lu.bin", dir && *dir ? dir : "", dir && *dir ? "\\" : "",
		 (unsigned long)winpid);
	if (dir && *dir)
		CreateDirectoryA(dir, NULL);
	HANDLE f = CreateFileA(path, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
			       NULL, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
	if (f == INVALID_HANDLE_VALUE)
		return NULL;
	HANDLE m = CreateFileMappingA(f, NULL, PAGE_READWRITE, 0, sizeof(struct rzc_hdr), NULL);
	CloseHandle(f);
	if (!m)
		return NULL;
	struct rzc_hdr *h = MapViewOfFile(m, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(struct rzc_hdr));
	CloseHandle(m);
	if (!h)
		return NULL;
	if (InterlockedCompareExchange64((volatile LONG64 *)&h->magic, (LONG64)RZC_MAGIC, 0) == 0) {
		h->version = RZC_VERSION;
		h->winpid = winpid;
	}
	if (mode)
		h->mode = mode;
	h->enabled = GetEnabledXStateFeatures();
	return h;
}

/*
 * E13 の式 (Core Ultra 7 155H、Windows build 26300 で、状態 5 つ × int3 とページフォルト × rsp mod 64 の 8 通りの 80 回が
 * 本当の印と全部合った): XSTATE の領域の上端は Rsp を 64 に切り下げた所。YMM の上半分が使われていれば (マスクの
 * bit 2) その下 256 バイトに書き、red zone に 128 − (Rsp mod 64) バイト入る。使われていなければ一番上の書いたものは
 * XSAVE の見出しの終わり (Rsp − (Rsp mod 64) − 256) で、red zone には入らない。ほかの拡張の成分 (AVX-512、AMX、
 * CET_U など) がマスクに立つ機械では、この式は使えない
 */
static inline uint32_t rzc_predict(uint64_t rsp, uint64_t mask)
{
	if (!(mask & 4))
		return 0;
	return 128 - (uint32_t)(rsp % 64);
}

static inline void rzc_note(struct rzc_hdr *h, uint64_t rip, int kind, uint32_t ovl, uint64_t mask)
{
	if (!h)
		return;
	if (ovl > 128)
		ovl = 128;
	InterlockedIncrement64(&h->n_exc);
	InterlockedIncrement64(&h->kind_n[kind]);
	InterlockedIncrement64(&h->ovl_hist[(ovl + 7) / 8]);
	if (mask & 4)
		InterlockedIncrement64(&h->n_ymm);
	if (ovl) {
		InterlockedIncrement64(&h->n_ovl);
		InterlockedIncrement64(&h->kind_ovl[kind]);
	}
	uint64_t k = rip ? rip : 1;
	uint32_t i = (uint32_t)((k * 0x9E3779B97F4A7C15ull) >> (64 - RZC_CAP_SHIFT));
	for (int p = 0; p < RZC_PROBE; p++, i = (i + 1) & (RZC_CAP - 1)) {
		struct rzc_ent *e = &h->ent[i];
		LONG64 cur = e->rip;
		if (cur == 0) {
			cur = InterlockedCompareExchange64(&e->rip, (LONG64)k, 0);
			if (cur == 0) {
				InterlockedIncrement(&h->n_used);
				cur = (LONG64)k;
			}
		}
		if ((uint64_t)cur != k)
			continue;
		InterlockedIncrement(&e->n);
		InterlockedOr(&e->kinds, 1L << kind);
		if (ovl) {
			InterlockedIncrement(&e->n_ovl);
			InterlockedOr64(&e->mask_or, (LONG64)mask);
			LONG old = e->max_ovl;
			while ((LONG)ovl > old) {
				LONG prev = InterlockedCompareExchange(&e->max_ovl, (LONG)ovl, old);
				if (prev == old)
					break;
				old = prev;
			}
		}
		return;
	}
	InterlockedIncrement64(&h->n_dropped);
}

#endif
