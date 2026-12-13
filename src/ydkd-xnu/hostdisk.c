/*
 * SPDX-License-Identifier: MIT
 *
 * ディスク (hostdisk.h)。--disk=ファイル で読み書き、--disk=ファイル:ro で読むだけ。読み書きは位置を指定する
 * ReadFile / WriteFile (OVERLAPPED の Offset) なので、XNU の CPU のスレッドがいくつあっても同時に呼べる。
 * 書けるディスクのファイルが NTFS の疎なファイルなら、ゲストが使わなくなった所 (TRIM / UNMAP) を FSCTL_SET_ZERO_DATA で
 * 穴にする (host ops 版 23 の disk_unmap)。NTFS が返すのは割り当ての単位 (多くは 64KB) を丸ごと含む所だけで、端の
 * 半端な所は 0 を書く
 */
#include <windows.h>
#include <winioctl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "hostdisk.h"
#include "elog.h"
#include "perf.h"
#include "../xnu-arch/include/ydk_xnu/host.h"

#define MAXDISKS 8
static struct ydk_hdisk disks[MAXDISKS];
static HANDLE handles[MAXDISKS];
static char *dpaths[MAXDISKS];

const char *hostdisk_path(uint32_t idx)
{
	return idx < MAXDISKS ? dpaths[idx] : NULL;
}
static uint32_t ndisks;

/*
 * 読んだ所の記録と先読み (macOS の BootCache と同じ考え)。ディスクのファイルが USB の HDD にあり、温まった後でも
 * アプリの起動の間は 10 秒のうち約 10 秒分を HDD の読み (1 回 約 5 ms のシーク) で待っていた (g12b、perf-3.md)。
 * Windows のキャッシュの余地 (使えるメモリ 12〜20 GB) はあるのに、前の起動で読んだ所が残っていない。
 * - 記録: ゲストが読んだ所を 64KB ごとの印にし、<ディスクのファイル>.ydkread に書く (60 秒ごとと、電源を切る時)
 * - 先読み: 起動の時に前の記録を読み、印の所を HDD の上の場所 (LCN) の順に並べ、優先度の低い I/O で読んで Windows の
 *   キャッシュに入れる (ばらばらのシークが、ほぼ一方向の読みになる)。キャッシュはコミットを使わない
 * 環境変数 YDK_DISK_PREFETCH=0 で先読みをしない、YDK_DISK_PREFETCH_MB で上限 (既定 4096)
 */
#define RD_SHIFT 16
static int disk_sync;
static BOOL disk_op(HANDLE h, int write, DWORD ioctl, void *in, DWORD inlen, uint8_t *p, DWORD len, uint64_t off, DWORD *got);
/* 後に回す穴開け (hostdisk_unmap の前で定める) */
static int dq_on;
static volatile ULONGLONG dq_last_io;
static DWORD WINAPI dq_thread(LPVOID arg);
static void dq_before_write(uint32_t idx, uint64_t off, uint64_t len);
static void dq_drain(void);
static uint8_t *rd_bits[MAXDISKS];  /* この起動で読んだ印 */
static uint8_t *rd_old[MAXDISKS];   /* 前の記録 (先読みに使う。書く時に混ぜることがある) */
/*
 * YDK_DISK_RECORD=recent (12-09、todo の coldlaunch): 前の起動より古い 2 回分の記録 (<ディスク>.ydkread.1、.ydkread.2)。fresh は
 * 直前の 1 回だけを先読みするので、直前に Safari を開かなかった起動 (iPad のシミュレーターなど) の次は、Safari の 1 回目が冷たい
 * (1 回目の区間の disk 1,317 ms。直前が Safari を開いた起動なら 91 ms。20261209-013835 と 014054)
 */
#define RD_HIST 2
static uint8_t *rd_hist[MAXDISKS][RD_HIST];
static char rd_path[MAXDISKS][MAX_PATH * 2];
static char disk_path[MAXDISKS][MAX_PATH * 2];
static SRWLOCK rd_save_lock = SRWLOCK_INIT;

static size_t rd_bytes(uint32_t idx)
{
	return (size_t)(((disks[idx].size + (1ull << RD_SHIFT) - 1) >> RD_SHIFT) + 7) / 8;
}

static int rd_fresh(void);
static uint64_t rd_cap_marks(void);
static volatile LONG64 rd_nset[MAXDISKS]; /* この起動で立てた印の数 (YDK_DISK_RECORD=fresh の上限のため) */

static void rd_mark(uint32_t idx, uint64_t off, uint64_t len)
{
	uint8_t *b = rd_bits[idx];
	if (!b || !len)
		return;
	/*
	 * YDK_DISK_RECORD=fresh: 印は先読みの上限 (YDK_DISK_PREFETCH_MB、既定 4 GB) の数まで。重い回 (iPad のシミュレーターなど) は 1 回で
	 * 8 GB 読み、次の起動の先読みが場所の順の頭の 4 GB だけになった (12-08)。上限までにすれば、起動して早く読んだ所が残る
	 */
	if (rd_fresh() >= 1 && (uint64_t)rd_nset[idx] >= rd_cap_marks())
		return;
	for (uint64_t k = off >> RD_SHIFT, e = (off + len - 1) >> RD_SHIFT; k <= e; k++) {
		uint8_t m = (uint8_t)(1u << (k & 7));
		if (!(b[k >> 3] & m) && !(__atomic_fetch_or(&b[k >> 3], m, __ATOMIC_RELAXED) & m))
			InterlockedIncrement64(&rd_nset[idx]);
	}
}

/* 先読みの上限 (MB) を印の数に */
static uint64_t rd_cap_marks(void)
{
	static uint64_t v;
	if (!v) {
		const char *e = getenv("YDK_DISK_PREFETCH_MB");
		v = ((uint64_t)(e && atoi(e) > 0 ? atoi(e) : 4096) << 20) >> RD_SHIFT;
	}
	return v;
}

static uint64_t rd_count(const uint8_t *b, size_t n)
{
	uint64_t c = 0;
	for (size_t i = 0; i < n; i++)
		c += (uint64_t)__builtin_popcount(b[i]);
	return c;
}

struct rd_hdr {
	char magic[8];
	uint64_t size;
	uint32_t shift, pad;
};

/*
 * 記録を書く。この起動の印が前の記録の半分より少なければ (起動の途中で止めたなど) 前の記録と混ぜる。
 * 環境変数 YDK_DISK_RECORD=fresh (12-08、todo の coldlaunch): 混ぜるのは起動して 120 秒未満の時 (途中で止めた起動) だけ。前の形は、
 * 一度大きな起動 (iPad のシミュレーターや Xcode) があると、それより後のふつうの起動の印が毎回「半分より少ない」になって混ぜ続け、
 * 記録が積み上がった (12-04 の 1.6 GB → 12-08 の 24.5 GB)。先読みは場所の順に上限 (4 GB) までなので、今の起動で読む所が先読み
 * されなくなっていた
 */
static ULONGLONG rd_t0;
/* 0: 前の形、1: fresh、2: recent (fresh と同じ書き方に、古い 2 回分の世代を足す) */
static int rd_fresh(void)
{
	static int v = -1;
	if (v < 0) {
		const char *e = getenv("YDK_DISK_RECORD");
		v = !e ? 0 : !strcmp(e, "fresh") ? 1 : !strcmp(e, "recent") ? 2 : 0;
	}
	return v;
}

static int rd_write(const char *path, uint64_t size, const uint8_t *bits, size_t n)
{
	char tmp[sizeof rd_path[0] + 8];
	snprintf(tmp, sizeof tmp, "%s.tmp", path);
	FILE *f = fopen(tmp, "wb");
	if (!f)
		return 0;
	struct rd_hdr h = {"YDKRD1", size, RD_SHIFT, 0};
	int ok = fwrite(&h, sizeof h, 1, f) == 1 && fwrite(bits, 1, n, f) == n;
	ok &= fclose(f) == 0;
	if (ok)
		ok = MoveFileExA(tmp, path, MOVEFILE_REPLACE_EXISTING) != 0;
	else
		DeleteFileA(tmp);
	return ok;
}

static uint8_t *rd_read(const char *path, uint64_t size, size_t n)
{
	FILE *f = fopen(path, "rb");
	if (!f)
		return NULL;
	struct rd_hdr h;
	uint8_t *b = malloc(n);
	if (!(b && fread(&h, sizeof h, 1, f) == 1 && !memcmp(h.magic, "YDKRD1", 7) && h.size == size && h.shift == RD_SHIFT &&
	      fread(b, 1, n, f) == n)) {
		free(b);
		b = NULL;
	}
	fclose(f);
	return b;
}

/*
 * recent: 起動して 120 秒を過ぎて初めて書く時に、世代を 1 つずらす (.ydkread.1 → .ydkread.2、起動の時に読んだ前の記録 → .ydkread.1)。
 * 120 秒より前に止めた起動は世代をずらさず、fresh と同じく前の記録と混ぜて .ydkread に書く
 */
static int rd_rotated;
static void rd_rotate(void)
{
	for (uint32_t i = 0; i < ndisks; i++) {
		if (!rd_bits[i] || !rd_old[i])
			continue;
		char p1[sizeof rd_path[0] + 4], p2[sizeof rd_path[0] + 4];
		snprintf(p1, sizeof p1, "%s.1", rd_path[i]);
		snprintf(p2, sizeof p2, "%s.2", rd_path[i]);
		DeleteFileA(p2);
		MoveFileExA(p1, p2, MOVEFILE_REPLACE_EXISTING);
		rd_write(p1, disks[i].size, rd_old[i], rd_bytes(i));
	}
}

static void rd_save(void)
{
	AcquireSRWLockExclusive(&rd_save_lock);
	int may_merge = !rd_fresh() || GetTickCount64() - rd_t0 < 120000;
	if (rd_fresh() == 2 && !may_merge && !rd_rotated) {
		rd_rotate();
		rd_rotated = 1;
	}
	for (uint32_t i = 0; i < ndisks; i++) {
		if (!rd_bits[i])
			continue;
		size_t n = rd_bytes(i);
		uint8_t *out = malloc(n);
		if (!out)
			continue;
		memcpy(out, rd_bits[i], n);
		uint64_t cur = rd_count(out, n);
		if (cur == 0) {
			free(out);
			continue;
		}
		if (may_merge && rd_old[i] && cur < rd_count(rd_old[i], n) / 2)
			for (size_t k = 0; k < n; k++)
				out[k] |= rd_old[i][k];
		rd_write(rd_path[i], disks[i].size, out, n);
		free(out);
	}
	ReleaseSRWLockExclusive(&rd_save_lock);
}

static DWORD WINAPI rd_saver(LPVOID arg)
{
	(void)arg;
	for (;;) {
		Sleep(60000);
		rd_save();
	}
	return 0;
}

struct pf_item {
	uint64_t lcn, off;
};

static int pf_cmp(const void *a, const void *b)
{
	const struct pf_item *x = a, *y = b;
	return x->lcn < y->lcn ? -1 : x->lcn > y->lcn;
}

/* 前の記録の所を、HDD の上の場所の順に読んでキャッシュに入れる */
static DWORD WINAPI rd_prefetch(LPVOID arg)
{
	uint32_t idx = (uint32_t)(uintptr_t)arg;
	const uint8_t *bits = rd_old[idx];
	size_t nb = rd_bytes(idx);
	const char *e = getenv("YDK_DISK_PREFETCH_MB");
	uint64_t cap = (uint64_t)(e && atoi(e) > 0 ? atoi(e) : 4096) << 20;
	ULONGLONG t0 = GetTickCount64();
	HANDLE h = CreateFileA(disk_path[idx], GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING,
			       FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED, NULL);
	if (h == INVALID_HANDLE_VALUE)
		return 1;
	/* 優先度の低い I/O (ゲストの読みを先に通す) */
	FILE_IO_PRIORITY_HINT_INFO pri = {IoPriorityHintLow};
	SetFileInformationByHandle(h, FileIoPriorityHintInfo, &pri, sizeof pri);
	/* クラスターの大きさ */
	DWORD spc = 0, bps = 0, fc = 0, tc = 0;
	char root[4] = {disk_path[idx][0], ':', '\\', 0};
	if (disk_path[idx][1] != ':' || !GetDiskFreeSpaceA(root, &spc, &bps, &fc, &tc) || !spc || !bps) {
		CloseHandle(h);
		return 1;
	}
	uint64_t csize = (uint64_t)spc * bps;
	/* ファイルの場所の地図 (VCN → LCN)。穴は LCN が -1 */
	size_t mapsz = 1 << 20;
	RETRIEVAL_POINTERS_BUFFER *rp = NULL;
	for (;;) {
		rp = malloc(mapsz);
		if (!rp)
			break;
		STARTING_VCN_INPUT_BUFFER in;
		memset(&in, 0, sizeof in);
		DWORD got = 0;
		OVERLAPPED ov = {0};
		ov.hEvent = CreateEventA(NULL, TRUE, FALSE, NULL);
		BOOL ok = DeviceIoControl(h, FSCTL_GET_RETRIEVAL_POINTERS, &in, sizeof in, rp, (DWORD)mapsz, NULL, &ov);
		if (!ok && GetLastError() == ERROR_IO_PENDING)
			ok = GetOverlappedResult(h, &ov, &got, TRUE);
		DWORD le = ok ? 0 : GetLastError();
		CloseHandle(ov.hEvent);
		if (ok)
			break;
		free(rp);
		rp = NULL;
		if (le != ERROR_MORE_DATA || mapsz >= (64u << 20))
			break;
		mapsz *= 4;
	}
	/*
	 * 読む印の組 (順に読み、合わせて上限まで)。ふだんは前の記録 1 つ。recent で古い世代があれば、ある世代すべてに出る所 (毎回
	 * 読む所: ログインなど) → 直前の起動だけの所 (古い世代のどれかと重なる所も) → 古い世代だけの所。
	 * 前は 1 つ目を「2 つ以上の世代に出る所」にしていて、直近 3 回のうち 2 回がシミュレーターの時、sim と sim の重なりがその組に入って
	 * 上限 4 GB の 3,907 MB を占め、Safari の所 (古い世代だけ) が 95 / 413 MB しか読めなかった (12-09 の 085856。Safari の 1 回目 4.87 秒)
	 */
	const uint8_t *cls[3] = {bits, NULL, NULL};
	uint8_t *own[3] = {NULL, NULL, NULL};
	int ncls = 1;
	if (rd_fresh() == 2 && (rd_hist[idx][0] || rd_hist[idx][1])) {
		for (int c = 0; c < 3; c++)
			own[c] = calloc(1, nb);
		if (own[0] && own[1] && own[2]) {
			const uint8_t *h1 = rd_hist[idx][0], *h2 = rd_hist[idx][1];
			for (size_t k = 0; k < nb; k++) {
				uint8_t x0 = bits[k], x1 = h1 ? h1[k] : 0, x2 = h2 ? h2[k] : 0;
				uint8_t all = (uint8_t)(x0 & (h1 ? x1 : 0xff) & (h2 ? x2 : 0xff));
				own[0][k] = all;
				own[1][k] = (uint8_t)(x0 & ~all);
				own[2][k] = (uint8_t)((x1 | x2) & ~all & ~x0);
			}
			for (int c = 0; c < 3; c++)
				cls[c] = own[c];
			ncls = 3;
		}
	}
	const uint64_t BLK = 1ull << RD_SHIFT, RUN = 1ull << 20;
	uint8_t *buf = VirtualAlloc(NULL, RUN, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
	uint64_t done = 0, nio = 0, nall = 0, cdone[3] = {0, 0, 0}, cset[3] = {0, 0, 0};
	/*
	 * 組ごとの枠。世代すべての組は上限まで。その後の残りは、直前の起動だけと古い世代だけで半分ずつ分ける (片方が
	 * 半分より小さければ余りは相手へ)。前は順に読んで、直前の起動が重い回 (シミュレーター) の次に古い世代の組が 0 になった
	 * (12-09 の 074316。Safari の 1 回目 4.47 秒)
	 */
	uint64_t budget[3] = {cap, cap, cap};
	for (int c = 0; c < ncls; c++) {
		cset[c] = rd_count(cls[c], nb);
		nall += cset[c];
	}
	for (int c = 0; c < ncls; c++) {
		const uint8_t *cb = cls[c];
		uint64_t nset = cset[c];
		if (c == 1 && ncls == 3) {
			uint64_t rem = done < cap ? cap - done : 0, half = rem / 2;
			uint64_t s1 = cset[1] * BLK, s2 = cset[2] * BLK;
			budget[2] = s2 < half ? s2 : s1 < half ? rem - s1 : half;
			budget[1] = rem - budget[2];
		}
		struct pf_item *it = rp && nset && done < cap && cdone[c] < budget[c] ? malloc(nset * sizeof *it) : NULL;
		size_t n = 0;
		if (it) {
			uint64_t vcn = (uint64_t)rp->StartingVcn.QuadPart;
			for (DWORD x = 0; x < rp->ExtentCount; x++) {
				uint64_t next = (uint64_t)rp->Extents[x].NextVcn.QuadPart;
				int64_t lcn = rp->Extents[x].Lcn.QuadPart;
				if (lcn >= 0) {
					uint64_t lo = vcn * csize, hi = next * csize;
					for (uint64_t k = lo >> RD_SHIFT; (k << RD_SHIFT) < hi && n < nset; k++) {
						uint64_t boff = k << RD_SHIFT;
						if (boff < lo || !(cb[k >> 3] & (1u << (k & 7))))
							continue;
						it[n].off = boff;
						it[n].lcn = (uint64_t)lcn + (boff - lo) / csize;
						n++;
					}
				}
				vcn = next;
			}
			qsort(it, n, sizeof *it, pf_cmp);
		}
		/* 場所もファイルの位置も続く所はまとめて (1MB まで) 読む */
		for (size_t i = 0; buf && it && i < n && done < cap && cdone[c] < budget[c];) {
			size_t j = i + 1;
			while (j < n && (j - i) * BLK < RUN && it[j].off == it[j - 1].off + BLK &&
			       it[j].lcn == it[j - 1].lcn + BLK / csize)
				j++;
			uint64_t len = (j - i) * BLK;
			if (it[i].off + len > disks[idx].size)
				len = disks[idx].size - it[i].off;
			DWORD got = 0;
			(void)disk_op(h, 0, 0, NULL, 0, buf, (DWORD)len, it[i].off, &got);
			done += got;
			cdone[c] += got;
			nio++;
			i = j;
		}
		free(it);
	}
	free(rp);
	if (buf)
		VirtualFree(buf, 0, MEM_RELEASE);
	for (int c = 0; c < 3; c++)
		free(own[c]);
	CloseHandle(h);
	eprintf("ydkd-xnu: ディスク %u の先読み: 前の記録 %.0f MB のうち %.0f MB を %llu 回で %.1f 秒\n", idx,
		(double)nall * BLK / 1048576.0, (double)done / 1048576.0, (unsigned long long)nio,
		(double)(GetTickCount64() - t0) / 1000.0);
	if (ncls == 3)
		eprintf("ydkd-xnu: ディスク %u の先読み (recent): 世代すべてに出る所 %.0f / %.0f MB、直前の起動だけ %.0f / %.0f MB、古い世代だけ %.0f / %.0f MB\n",
			idx, (double)cdone[0] / 1048576.0, (double)cset[0] * BLK / 1048576.0, (double)cdone[1] / 1048576.0,
			(double)cset[1] * BLK / 1048576.0, (double)cdone[2] / 1048576.0, (double)cset[2] * BLK / 1048576.0);
	return 0;
}

/* ディスクを足した時: 記録の印を用意し、前の記録があれば先読みを始める */
static void rd_start(uint32_t idx, const char *path)
{
	snprintf(disk_path[idx], sizeof disk_path[idx], "%s", path);
	snprintf(rd_path[idx], sizeof rd_path[idx], "%s.ydkread", path);
	if (!rd_t0)
		rd_t0 = GetTickCount64();
	size_t n = rd_bytes(idx);
	rd_bits[idx] = calloc(1, n);
	if (!rd_bits[idx])
		return;
	rd_old[idx] = rd_read(rd_path[idx], disks[idx].size, n);
	if (rd_fresh() == 2) {
		for (int g = 0; g < RD_HIST; g++) {
			char p[sizeof rd_path[0] + 4];
			snprintf(p, sizeof p, "%s.%d", rd_path[idx], g + 1);
			rd_hist[idx][g] = rd_read(p, disks[idx].size, n);
		}
	}
	static int saver;
	if (!saver++)
		CloseHandle(CreateThread(NULL, 0, rd_saver, NULL, 0, NULL));
	const char *e = getenv("YDK_DISK_PREFETCH");
	if (rd_old[idx] && !disk_sync && !(e && *e == '0'))
		CloseHandle(CreateThread(NULL, 0, rd_prefetch, (LPVOID)(uintptr_t)idx, 0, NULL));
}

/*
 * ファイルは FILE_FLAG_OVERLAPPED で開き、I/O ごとにイベントを持って終わりまで待つ (呼ぶ側から見れば今までどおり同期)。
 * 同期のハンドルでは Windows がファイルのオブジェクトの錠で I/O を 1 つずつ通すので、ある CPU のキャッシュに無い読み
 * (USB の HDD のシーク) や長い穴開け (1 回 0.5 秒のことがある) の間、ほかの CPU の読みはキャッシュに当たるものでも待つ
 * (internal/design/perf-3.md の 3)。環境変数 YDK_DISK_SYNC=1 で前の形 (同期のハンドル。disk_sync は上で宣言)
 */
/* YDK_PERF: 種類 (読む、書く、穴) × 入った時にほかの I/O が走っていたか × 時間 (2 の冪の µs) の度数 */
#define DH_N 18
static volatile LONG io_inflight;
static volatile LONG64 dh_n[3][2][DH_N], dh_t[3][2][DH_N];
/* 穴を 64KB の単位だけにした (hostdisk_unmap): 単位より小さくて何もしなかった回数、穴にしなかった端のバイト数 */
static volatile LONG64 unmap_skip_calls, unmap_skip_bytes;

static void dh_add(int kind, int others, uint64_t tsc)
{
	if (!ydk_perf)
		return;
	uint64_t us = (uint64_t)((double)tsc / perf_tsc_per_us());
	int b = us ? 64 - __builtin_clzll(us) : 0;
	if (b >= DH_N)
		b = DH_N - 1;
	InterlockedIncrement64(&dh_n[kind][others][b]);
	InterlockedAdd64(&dh_t[kind][others][b], (LONG64)tsc);
}

void hostdisk_perf_dump(double tsc_per_us)
{
	static const char *const kn[3] = {"読む", "書く", "穴"};
	eprintf("ydkd-xnu: perf: ディスクの I/O の時間の度数 (%s。入った時にほかの I/O が無かった / あった。µs の上限: 回数/合計ms)\n",
		disk_sync ? "同期のハンドル" : "overlapped");
	for (int k = 0; k < 3; k++)
		for (int o = 0; o < 2; o++) {
			char line[1536];
			int n = snprintf(line, sizeof line, "ydkd-xnu: perf:   %s %s:", kn[k], o ? "ほかあり" : "ひとり"), any = 0;
			for (int b = 0; b < DH_N && n < (int)sizeof line - 64; b++) {
				if (!dh_n[k][o][b])
					continue;
				any = 1;
				n += snprintf(line + n, sizeof line - (size_t)n, b == DH_N - 1 ? " >=%llu:%lld/%.0f" : " <%llu:%lld/%.0f",
					b == DH_N - 1 ? 1ull << (DH_N - 2) : 1ull << b, (long long)dh_n[k][o][b],
					(double)dh_t[k][o][b] / tsc_per_us / 1000.0);
			}
			if (any)
				eprintf("%s\n", line);
		}
	eprintf("ydkd-xnu: perf: 穴は 64KB の単位だけ: 単位より小さくて何もしなかった %lld 回、端を残した合計 %.1f MB\n",
		(long long)unmap_skip_calls, (double)unmap_skip_bytes / 1048576.0);
}

/*
 * 遅い I/O の記録 (YDK_PERF の時。perf-3.md の 6 の「1 回 1〜4 秒の書き込み」の元を分ける): 65 ms 以上かかった I/O を
 * 1 行ずつ (400 行まで)。起動からの時刻、場所、大きさ、ほかに走っていた I/O の数、直前 5 秒に書いたバイト数 (Windows の
 * 書き込みの絞りなら、大きな書き込みの続いた後に出る)、この起動で穴にした範囲に掛かるか (疎なファイルの割り当てなら、
 * 穴に書く時に出る)
 */
#define SLOW_MS 65
#define SLOW_MAX 400
static volatile LONG slow_logged;
static ULONGLONG disk_t0;
#define UMR_MAX 65536
static struct umr {
	uint64_t off, len;
	ULONGLONG ms;
} umr[UMR_MAX];
static volatile LONG umr_n;
#define WB_N 64
static volatile LONG64 wb_id[WB_N], wb_bytes[WB_N];

static void wb_add(uint64_t bytes)
{
	LONG64 b = (LONG64)(GetTickCount64() / 100);
	int i = (int)(b % WB_N);
	if (wb_id[i] != b) {
		InterlockedExchange64(&wb_bytes[i], 0);
		InterlockedExchange64(&wb_id[i], b);
	}
	InterlockedAdd64(&wb_bytes[i], (LONG64)bytes);
}

/* 直前 secs 秒 (今の 100 ms を含む) に書いたバイト数 */
static uint64_t wb_recent(int secs)
{
	LONG64 b = (LONG64)(GetTickCount64() / 100);
	uint64_t s = 0;
	for (int i = 0; i < WB_N; i++)
		if (wb_id[i] > b - secs * 10 && wb_id[i] <= b)
			s += (uint64_t)wb_bytes[i];
	return s;
}

static void slow_log(int kind, uint64_t off, uint64_t len, double ms, int others)
{
	if (!ydk_perf || ms < SLOW_MS || InterlockedIncrement(&slow_logged) > SLOW_MAX)
		return;
	ULONGLONG now = GetTickCount64();
	int hits = 0;
	double age = -1;
	LONG n = umr_n < UMR_MAX ? umr_n : UMR_MAX;
	for (LONG i = 0; kind != 2 && i < n; i++) {
		if (umr[i].off < off + len && off < umr[i].off + umr[i].len) {
			hits++;
			age = (double)(now - umr[i].ms) / 1000.0;
		}
	}
	static const char *const kn[3] = {"読み", "書き", "穴"};
	eprintf("ydkd-xnu: disk: 遅い%s %.0f ms (起動から %.1f 秒) 場所 %#llx 大きさ %llu、ほかの I/O %d、直前 5 秒の書き %.1f MB、"
		"穴にした範囲 %d 個に掛かる%s%.1f%s\n", kn[kind], ms, (double)(now - disk_t0) / 1000.0, (unsigned long long)off,
		(unsigned long long)len, others, (double)wb_recent(5) / 1048576.0, hits, hits ? " (最後は " : "", hits ? age : 0.0,
		hits ? " 秒前)" : "");
}

/* 1 つの I/O を出して終わるまで待つ。読む / 書く / FSCTL (ioctl != 0) */
static __thread HANDLE tls_io_ev;
static BOOL disk_op(HANDLE h, int write, DWORD ioctl, void *in, DWORD inlen, uint8_t *p, DWORD len, uint64_t off, DWORD *got)
{
	OVERLAPPED ov = {0};
	ov.Offset = (DWORD)off;
	ov.OffsetHigh = (DWORD)(off >> 32);
	if (disk_sync)
		return ioctl ? DeviceIoControl(h, ioctl, in, inlen, NULL, 0, got, NULL)
			     : write ? WriteFile(h, p, len, got, &ov) : ReadFile(h, p, len, got, &ov);
	if (!tls_io_ev) {
		tls_io_ev = CreateEventA(NULL, TRUE, FALSE, NULL);
		if (!tls_io_ev)
			return FALSE;
	} else {
		ResetEvent(tls_io_ev);
	}
	ov.hEvent = tls_io_ev;
	BOOL ok = ioctl ? DeviceIoControl(h, ioctl, in, inlen, NULL, 0, NULL, &ov)
			: write ? WriteFile(h, p, len, NULL, &ov) : ReadFile(h, p, len, NULL, &ov);
	if (ok || GetLastError() == ERROR_IO_PENDING)
		ok = GetOverlappedResult(h, &ov, got, TRUE); /* 終わるまで待つ (同期で終わった時も数をここで取る) */
	return ok;
}
/* 返した (unmap) 回数とバイト数 (終わる時に出す) */
static volatile LONG64 unmap_calls, unmap_bytes, unmap_fail;

int hostdisk_add(const char *spec, char *err, size_t errlen)
{
	if (ndisks == MAXDISKS) {
		snprintf(err, errlen, "--disk は %d 個まで", MAXDISKS);
		return -1;
	}
	char path[MAX_PATH * 2];
	snprintf(path, sizeof path, "%s", spec);
	int ro = 0;
	size_t n = strlen(path);
	if (n > 3 && !strcmp(path + n - 3, ":ro")) {
		path[n - 3] = 0;
		ro = 1;
	}
	if (ndisks == 0) {
		const char *e = getenv("YDK_DISK_SYNC");
		disk_sync = e && *e == '1';
		disk_t0 = GetTickCount64();
	}
	HANDLE h = CreateFileA(path, GENERIC_READ | (ro ? 0 : GENERIC_WRITE), FILE_SHARE_READ, NULL, OPEN_EXISTING,
			       FILE_ATTRIBUTE_NORMAL | (disk_sync ? 0 : FILE_FLAG_OVERLAPPED), NULL);
	if (h == INVALID_HANDLE_VALUE) {
		snprintf(err, errlen, "ディスクのファイルを開けない: %s (エラー %lu)", path, GetLastError());
		return -1;
	}
	LARGE_INTEGER sz;
	if (!GetFileSizeEx(h, &sz) || sz.QuadPart < 512 || (sz.QuadPart & 511)) {
		snprintf(err, errlen, "ディスクのファイルの大きさが 512 の倍数でない: %s", path);
		CloseHandle(h);
		return -1;
	}
	/* 疎なファイルなら穴を開けられる (疎でないファイルに FSCTL_SET_ZERO_DATA をすると、0 を本当に書く) */
	uint32_t flags = 0;
	BY_HANDLE_FILE_INFORMATION fi;
	if (!ro && GetFileInformationByHandle(h, &fi) && (fi.dwFileAttributes & FILE_ATTRIBUTE_SPARSE_FILE))
		flags |= YDK_HDISK_UNMAP;
	if ((flags & YDK_HDISK_UNMAP) && dq_on < 0) {
		/* 穴開けを後に回す (下の hostdisk_unmap の前の注釈)。YDK_DISK_UNMAP_DEFER=0 で前の形 */
		const char *e = getenv("YDK_DISK_UNMAP_DEFER");
		dq_on = !(e && *e == '0');
		if (dq_on)
			CloseHandle(CreateThread(NULL, 0, dq_thread, NULL, 0, NULL));
	}
	disks[ndisks] = (struct ydk_hdisk){(uint64_t)sz.QuadPart, (uint32_t)ro, flags};
	dpaths[ndisks] = _strdup(path);
	handles[ndisks++] = h;
	/* 読んだ所の記録と先読みは書けるディスクだけ (起動のイメージなど読むだけのものは小さい) */
	if (!ro)
		rd_start(ndisks - 1, path);
	return 0;
}

const struct ydk_hdisk *hostdisk_table(uint32_t *n)
{
	*n = ndisks;
	return disks;
}

int32_t hostdisk_io(uint32_t idx, uint32_t write, uint64_t off, uint64_t buf, uint64_t len)
{
	if (idx >= ndisks || off > disks[idx].size || len > disks[idx].size - off || (write && disks[idx].readonly))
		return -1;
	uint8_t *p = (uint8_t *)(uintptr_t)buf;
	dq_last_io = GetTickCount64();
	if (!write)
		rd_mark(idx, off, len);
	else
		dq_before_write(idx, off, len);
	LONG inflight = InterlockedIncrement(&io_inflight);
	int others = inflight > 1;
	uint64_t t0 = __rdtsc(), off0 = off, len0 = len;
	int32_t ret = 0;
	while (len) {
		DWORD chunk = len > (1u << 30) ? (1u << 30) : (DWORD)len, got = 0;
		if (!disk_op(handles[idx], (int)write, 0, NULL, 0, p, chunk, off, &got) || got != chunk) {
			ret = -1;
			break;
		}
		p += chunk;
		off += chunk;
		len -= chunk;
	}
	InterlockedDecrement(&io_inflight);
	uint64_t dt = __rdtsc() - t0;
	dh_add(write ? 1 : 0, others, dt);
	if (ydk_perf) {
		if (write)
			wb_add(len0);
		slow_log(write ? 1 : 0, off0, len0, (double)dt / perf_tsc_per_us() / 1000.0, (int)inflight - 1);
	}
	return ret;
}

static void aio_drain(void);

void hostdisk_flush(void)
{
	aio_drain(); /* 非同期ディスク I/O の進行中のものを待つ */
	dq_drain(); /* 後に回した穴開けの残り */
	for (uint32_t i = 0; i < ndisks; i++)
		if (!disks[i].readonly)
			FlushFileBuffers(handles[i]);
	rd_save(); /* 電源を切る / 起動し直す時: 読んだ所の記録 */
}

/*
 * 穴にする単位 (NTFS の疎なファイルの割り当ての単位。クラスター 4KB の 16 倍)。FSCTL_SET_ZERO_DATA は単位を丸ごと含む所
 * だけを返し、端の半端な所には 0 を書く。APFS は mount のたびに空き全部 (約 9,000 か所、59 GB) を返すので、その端の 0 の
 * 書き込み (数百 MB) がキャッシュに溜まり、次のゲストの書き込みが Windows の書き込みの絞りで 20 秒待っていた (起動の
 * 10.7 秒に出した 4KB の書き込みが 30.8 秒に返った。perf-3.md の 10)。ydkdisk の TRIM は「返した所を読むと 0」を約束
 * しない (UNMAP だけを見せている) ので、端は返さずにそのまま残す。単位より小さい範囲は何もしない
 */
#define UNMAP_UNIT 65536ull

/* 穴を開ける ([off, off + len)、単位の境)。その場で FSCTL_SET_ZERO_DATA */
static int32_t punch_now(uint32_t idx, uint64_t off, uint64_t len)
{
	FILE_ZERO_DATA_INFORMATION z;
	z.FileOffset.QuadPart = (LONGLONG)off;
	z.BeyondFinalZero.QuadPart = (LONGLONG)(off + len);
	DWORD got = 0;
	LONG inflight = InterlockedIncrement(&io_inflight);
	int others = inflight > 1;
	uint64_t t0 = __rdtsc();
	BOOL ok = disk_op(handles[idx], 0, FSCTL_SET_ZERO_DATA, &z, sizeof z, NULL, 0, 0, &got);
	InterlockedDecrement(&io_inflight);
	uint64_t dt = __rdtsc() - t0;
	dh_add(2, others, dt);
	if (!ok) {
		InterlockedIncrement64(&unmap_fail);
		return -1;
	}
	if (ydk_perf) {
		LONG i = InterlockedIncrement(&umr_n) - 1;
		if (i < UMR_MAX)
			umr[i] = (struct umr){off, len, GetTickCount64()};
		slow_log(2, off, len, (double)dt / perf_tsc_per_us() / 1000.0, (int)inflight - 1);
	}
	InterlockedIncrement64(&unmap_calls);
	InterlockedAdd64(&unmap_bytes, (LONG64)len);
	return 0;
}

/*
 * 穴開けを後に回す (既定。環境変数 YDK_DISK_UNMAP_DEFER=0 で前の形 = その場で開ける)。Windows の FSCTL_SET_ZERO_DATA は
 * 1 回 200〜700 ms かかることがあり、その間は同じファイルの読みも待つ。読みは YdkDisk の錠を持っているので、ゲストの
 * ページインが全部その後ろに並んでいた (g12h: 遅い読みはどれも穴開けと同じ時刻。1 ms を超えたフォルトの見本の半分以上が
 * YdkDisk の錠)。ゲストの TRIM は範囲を覚えるだけにし、ゲストのディスクの I/O が DQ_IDLE_MS 止んだ時に裏のスレッドが
 * 少しずつ開け、残りは電源を切る時 (hostdisk_flush) に開ける (上限 DQ_DRAIN_MS。開けきれなかった所は中身が残るだけ)。
 * 約束: 覚えた範囲に後から書き込みが来たら、その分を外す (書いた中身を消さない)。開けている途中の範囲への書き込みは、
 * 開け終わるまで待つ。読みは変えない (ydkdisk の TRIM は「返した所を読むと 0」を約束しないので、古い中身が見えてよい)
 */
#define DQ_MAX 262144
#define DQ_IDLE_MS 3000
#define DQ_PIECE (64ull << 20)
#define DQ_DRAIN_MS 20000
struct dq_range {
	uint64_t lo, hi;
};
static struct dq {
	struct dq_range *v;
	size_t n, cap;
	uint64_t busy_lo, busy_hi; /* 開けている途中 (無ければ 0, 0) */
} dq[MAXDISKS];
static SRWLOCK dq_lock = SRWLOCK_INIT;
static CONDITION_VARIABLE dq_cv = CONDITION_VARIABLE_INIT;
static int dq_on = -1;
static volatile LONG64 dq_deferred, dq_deferred_bytes, dq_bg_n, dq_bg_bytes, dq_cut_n, dq_drop_bytes, dq_wait_n;

/* v[i].hi > x になる最初の i (並びは lo の順で重ならない) */
static size_t dq_first(const struct dq *q, uint64_t x)
{
	size_t l = 0, r = q->n;
	while (l < r) {
		size_t m = (l + r) / 2;
		if (q->v[m].hi > x)
			r = m;
		else
			l = m + 1;
	}
	return l;
}

/* [lo, hi) を足す (隣と重なれば合わせる)。表が一杯なら -1。dq_lock を排他で持って */
static int dq_add(struct dq *q, uint64_t lo, uint64_t hi)
{
	size_t i = dq_first(q, lo > 0 ? lo - 1 : 0), j = i;
	while (j < q->n && q->v[j].lo <= hi) {
		if (q->v[j].lo < lo)
			lo = q->v[j].lo;
		if (q->v[j].hi > hi)
			hi = q->v[j].hi;
		j++;
	}
	if (j == i) {
		if (q->n == q->cap) {
			size_t c = q->cap ? q->cap * 2 : 1024;
			if (c > DQ_MAX)
				return -1;
			struct dq_range *nv = realloc(q->v, c * sizeof *nv);
			if (!nv)
				return -1;
			q->v = nv;
			q->cap = c;
		}
		memmove(&q->v[i + 1], &q->v[i], (q->n - i) * sizeof *q->v);
		q->n++;
	} else if (j > i + 1) {
		memmove(&q->v[i + 1], &q->v[j], (q->n - j) * sizeof *q->v);
		q->n -= j - i - 1;
	}
	q->v[i].lo = lo;
	q->v[i].hi = hi;
	return 0;
}

/* [lo, hi) を外す (書き込みが来た)。dq_lock を排他で持って */
static void dq_cut(struct dq *q, uint64_t lo, uint64_t hi)
{
	size_t i = dq_first(q, lo);
	while (i < q->n && q->v[i].lo < hi) {
		struct dq_range r = q->v[i];
		InterlockedIncrement64(&dq_cut_n);
		if (r.lo < lo && r.hi > hi) {
			/* 真ん中に書いた: 2 つに分ける */
			q->v[i].hi = lo;
			if (q->n == q->cap) {
				/* 分けられない (表が一杯): 右の残りは開けないことにする */
				return;
			}
			memmove(&q->v[i + 2], &q->v[i + 1], (q->n - i - 1) * sizeof *q->v);
			q->v[i + 1].lo = hi;
			q->v[i + 1].hi = r.hi;
			q->n++;
			return;
		}
		if (r.lo < lo) {
			q->v[i].hi = lo;
			i++;
		} else if (r.hi > hi) {
			q->v[i].lo = hi;
			return;
		} else {
			memmove(&q->v[i], &q->v[i + 1], (q->n - i - 1) * sizeof *q->v);
			q->n--;
		}
	}
}

/* 1 つ取り出して開ける (DQ_PIECE まで)。取り出せたら 1 */
static int dq_punch_one(uint32_t idx)
{
	struct dq *q = &dq[idx];
	AcquireSRWLockExclusive(&dq_lock);
	if (!q->n) {
		ReleaseSRWLockExclusive(&dq_lock);
		return 0;
	}
	uint64_t lo = q->v[0].lo, hi = q->v[0].hi;
	if (hi - lo > DQ_PIECE) {
		hi = lo + DQ_PIECE;
		q->v[0].lo = hi;
	} else {
		memmove(&q->v[0], &q->v[1], (q->n - 1) * sizeof *q->v);
		q->n--;
	}
	q->busy_lo = lo;
	q->busy_hi = hi;
	ReleaseSRWLockExclusive(&dq_lock);
	/* 書き込みで端が削られて単位の境でなくなった所は、単位を丸ごと含む所だけ開ける */
	uint64_t a = (lo + UNMAP_UNIT - 1) & ~(UNMAP_UNIT - 1), b = hi & ~(UNMAP_UNIT - 1);
	if (b > a)
		(void)punch_now(idx, a, b - a);
	AcquireSRWLockExclusive(&dq_lock);
	q->busy_lo = q->busy_hi = 0;
	ReleaseSRWLockExclusive(&dq_lock);
	WakeAllConditionVariable(&dq_cv);
	InterlockedIncrement64(&dq_bg_n);
	InterlockedAdd64(&dq_bg_bytes, (LONG64)(b > a ? b - a : 0));
	return 1;
}

static DWORD WINAPI dq_thread(LPVOID arg)
{
	(void)arg;
	for (;;) {
		Sleep(500);
		for (uint32_t i = 0; i < ndisks; i++) {
			/* ゲストのディスクの I/O が止んでいる間だけ、1 つずつ */
			while (GetTickCount64() - dq_last_io >= DQ_IDLE_MS && dq_punch_one(i)) {
			}
		}
	}
	return 0;
}

/* hostdisk_io の書き込みの前: 覚えた穴の範囲から外し、開けている途中なら待つ */
static void dq_before_write(uint32_t idx, uint64_t off, uint64_t len)
{
	struct dq *q = &dq[idx];
	if (dq_on <= 0)
		return;
	AcquireSRWLockExclusive(&dq_lock);
	while (q->busy_hi > off && q->busy_lo < off + len) {
		InterlockedIncrement64(&dq_wait_n);
		SleepConditionVariableSRW(&dq_cv, &dq_lock, INFINITE, 0);
	}
	if (q->n)
		dq_cut(q, off, off + len);
	ReleaseSRWLockExclusive(&dq_lock);
}

/* 電源を切る時: 残りを開ける (上限 DQ_DRAIN_MS。残った所は開けない) */
static void dq_drain(void)
{
	if (dq_on <= 0)
		return;
	ULONGLONG t0 = GetTickCount64();
	uint64_t before = (uint64_t)dq_bg_bytes;
	for (uint32_t i = 0; i < ndisks; i++)
		while (GetTickCount64() - t0 < DQ_DRAIN_MS && dq_punch_one(i)) {
		}
	uint64_t left = 0;
	AcquireSRWLockExclusive(&dq_lock);
	for (uint32_t i = 0; i < ndisks; i++) {
		for (size_t k = 0; k < dq[i].n; k++)
			left += dq[i].v[k].hi - dq[i].v[k].lo;
		dq[i].n = 0;
	}
	ReleaseSRWLockExclusive(&dq_lock);
	InterlockedAdd64(&dq_drop_bytes, (LONG64)left);
	eprintf("ydkd-xnu: 後に回した穴開け: 覚えた %lld 回 (%.1f MB)、裏で開けた %lld 回 (%.1f MB)、終わりに開けた %.1f MB (%.1f 秒)、"
		"開けずに残した %.1f MB、書き込みで外した %lld 回、書き込みが開け終わりを待った %lld 回\n", (long long)dq_deferred,
		(double)dq_deferred_bytes / 1048576.0, (long long)dq_bg_n, (double)dq_bg_bytes / 1048576.0,
		(double)((uint64_t)dq_bg_bytes - before) / 1048576.0, (double)(GetTickCount64() - t0) / 1000.0, (double)left / 1048576.0,
		(long long)dq_cut_n, (long long)dq_wait_n);
}

int32_t hostdisk_unmap(uint32_t idx, uint64_t off, uint64_t len)
{
	if (idx >= ndisks || !(disks[idx].flags & YDK_HDISK_UNMAP) || off > disks[idx].size || len > disks[idx].size - off)
		return -1;
	uint64_t a = (off + UNMAP_UNIT - 1) & ~(UNMAP_UNIT - 1), b = (off + len) & ~(UNMAP_UNIT - 1);
	if (b <= a) {
		InterlockedIncrement64(&unmap_skip_calls);
		InterlockedAdd64(&unmap_skip_bytes, (LONG64)len);
		return 0;
	}
	InterlockedAdd64(&unmap_skip_bytes, (LONG64)(len - (b - a)));
	if (dq_on > 0) {
		AcquireSRWLockExclusive(&dq_lock);
		int r = dq_add(&dq[idx], a, b);
		ReleaseSRWLockExclusive(&dq_lock);
		if (r == 0) {
			InterlockedIncrement64(&dq_deferred);
			InterlockedAdd64(&dq_deferred_bytes, (LONG64)(b - a));
			return 0;
		}
		/* 表が一杯: その場で開ける */
	}
	return punch_now(idx, a, b - a);
}

int hostdisk_unmap_stats(uint64_t *calls, uint64_t *bytes, uint64_t *fails)
{
	*calls = (uint64_t)unmap_calls;
	*bytes = (uint64_t)unmap_bytes;
	*fails = (uint64_t)unmap_fail;
	return *calls || *fails;
}

/*
 * --- 非同期ディスク I/O (版 37。ydk_disk_async=1/2) ---
 *
 * XNU の vCPU スレッドの上で ReadFile / WriteFile を同期で待つと、キャッシュミスや書き込みの間その CPU が
 * 完全にブロックされ、UI や他プロセスの応答が止まる。ワーカースレッドに投げて vCPU を即解放し、完了時に
 * mailbox を増やして CPU 0 を起こす。
 */
#define AIO_Q 64
#define AIO_WORKERS 4
struct aio_comp {
	uint32_t tag;
	int32_t ret;
};
static struct ydk_disk_req aio_q[AIO_Q];
static uint32_t aio_qhead, aio_qtail;
static SRWLOCK aio_qlock = SRWLOCK_INIT;
static CONDITION_VARIABLE aio_qcv = CONDITION_VARIABLE_INIT;
static struct aio_comp aio_c[AIO_Q];
static uint32_t aio_chead, aio_ctail;
static SRWLOCK aio_clock = SRWLOCK_INIT;
static volatile int32_t aio_mb;
static volatile LONG aio_inflight;
static volatile LONG aio_started;
static void (*aio_wake_fn)(void);

static DWORD WINAPI aio_worker(LPVOID arg)
{
	(void)arg;
	for (;;) {
		struct ydk_disk_req r;
		AcquireSRWLockExclusive(&aio_qlock);
		while (aio_qhead == aio_qtail)
			SleepConditionVariableSRW(&aio_qcv, &aio_qlock, INFINITE, 0);
		r = aio_q[aio_qtail % AIO_Q];
		aio_qtail++;
		ReleaseSRWLockExclusive(&aio_qlock);

		int32_t ret = hostdisk_io(r.idx, r.write & 1u, r.off, r.buf, r.len);

		AcquireSRWLockExclusive(&aio_clock);
		aio_c[aio_chead % AIO_Q].tag = r.tag;
		aio_c[aio_chead % AIO_Q].ret = ret;
		aio_chead++;
		ReleaseSRWLockExclusive(&aio_clock);

		InterlockedIncrement((volatile LONG *)&aio_mb);
		if (aio_wake_fn)
			aio_wake_fn();
		InterlockedDecrement(&aio_inflight);
	}
	return 0;
}

static void aio_ensure_workers(void)
{
	if (InterlockedCompareExchange(&aio_started, 1, 0) == 0) {
		for (int i = 0; i < AIO_WORKERS; i++) {
			HANDLE th = CreateThread(NULL, 0, aio_worker, NULL, 0, NULL);
			if (th)
				CloseHandle(th);
		}
	}
}

void hostdisk_set_wake(void (*wake)(void))
{
	aio_wake_fn = wake;
}

volatile int32_t *hostdisk_mailbox(void)
{
	return &aio_mb;
}

int32_t hostdisk_io_submit(const struct ydk_disk_req *req)
{
	if (!req || req->idx >= ndisks || req->off > disks[req->idx].size || req->len > disks[req->idx].size - req->off ||
	    ((req->write & 1u) && disks[req->idx].readonly))
		return -1;
	aio_ensure_workers();
	AcquireSRWLockExclusive(&aio_qlock);
	if (aio_qhead - aio_qtail >= AIO_Q - 1) {
		ReleaseSRWLockExclusive(&aio_qlock);
		return -2; /* キュー満杯: arch 層は同期パスにフォールバック */
	}
	InterlockedIncrement(&aio_inflight);
	aio_q[aio_qhead % AIO_Q] = *req;
	aio_qhead++;
	ReleaseSRWLockExclusive(&aio_qlock);
	WakeConditionVariable(&aio_qcv);
	return 0;
}

int32_t hostdisk_io_poll(uint32_t *tag, int32_t *ret)
{
	AcquireSRWLockExclusive(&aio_clock);
	if (aio_chead == aio_ctail) {
		ReleaseSRWLockExclusive(&aio_clock);
		return 0;
	}
	struct aio_comp c = aio_c[aio_ctail % AIO_Q];
	aio_ctail++;
	ReleaseSRWLockExclusive(&aio_clock);
	*tag = c.tag;
	*ret = c.ret;
	return 1;
}

static void aio_drain(void)
{
	ULONGLONG t0 = GetTickCount64();
	while (aio_inflight > 0 && GetTickCount64() - t0 < 5000)
		Sleep(1);
}
