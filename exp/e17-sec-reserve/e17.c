/*
 * 実験 E17: メモリの影 (internal/todo/decisions-2026-12-04.md の「2」の三手目) の前提をホストだけで確かめる。
 *
 *   gcc -O2 -Wall -o e17.exe e17.c && e17.exe <dscws-*.bin>
 *
 * ページファイル裏の SEC_RESERVE の区画 (影と同じ大きさ) を親 (ydkd-xnu の役) が作り、
 * 1. 粒 (64KB) を埋める費用: 親のビューで MEM_COMMIT して 64KB を書く
 * 2. 子 (ydkproc の役、CREATE_SUSPENDED) の placeholder に、埋まった並びだけ PAGE_EXECUTE_READ のビューで置けるか
 * 3. 置いたビューを VirtualProtectEx で書ける保護に上げられるか (区画のハンドルの権限ごと: 全部 / 読む・実行だけ)
 * 4. 埋まっていない所 (コミットしていない) を読むと何が起きるか (親のビューで。例外の種類)
 * 5. ビューを並べる費用: ビット表の 2MB の単位の実際の並び (本数の多いもの、中くらい、1 本) で、placeholder を切って
 *    並びごとにビューを置き、外して placeholder をまとめ直すまで。今の形 (単位に 1 枚) と比べる
 * 6. プロセスを消す時間: 子に 350 単位ぶんのビュー (平均の本数 / 1 本) を置いて TerminateProcess から終わるまで
 */
#include <windows.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define GRAN (64ull << 10)
#define UNIT (2ull << 20)
#define BPU (UNIT / GRAN) /* 単位あたりの粒 32 */
#define CHILD_BASE 0x7e0000000000ull

typedef PVOID(WINAPI *VirtualAlloc2_t)(HANDLE, PVOID, SIZE_T, ULONG, ULONG, void *, ULONG);
typedef PVOID(WINAPI *MapViewOfFile3_t)(HANDLE, HANDLE, PVOID, ULONG64, SIZE_T, ULONG, ULONG, void *, ULONG);
typedef BOOL(WINAPI *UnmapViewOfFile2_t)(HANDLE, PVOID, ULONG);
static VirtualAlloc2_t va2;
static MapViewOfFile3_t mv3;
static UnmapViewOfFile2_t uv2;
static LARGE_INTEGER qpf;

static double now_us(void)
{
	LARGE_INTEGER t;
	QueryPerformanceCounter(&t);
	return (double)t.QuadPart * 1e6 / (double)qpf.QuadPart;
}

/* ビット表 (shadow.c の ws_dump) の本体の mapping と「今まで」の印 */
static struct {
	uint64_t addr, size, foff;
	uint32_t kind, prot;
} maps[64];
static uint32_t nmaps;
static uint64_t npg0, total;
static uint32_t *cum;

static int load(const char *path)
{
	FILE *f = fopen(path, "rb");
	char magic[8];
	uint32_t hv[2];
	uint64_t npg[2];
	if (!f || fread(magic, 1, 8, f) != 8 || memcmp(magic, "YDKDSCWS", 8) || fread(hv, 4, 2, f) != 2 || hv[1] > 64 ||
	    fread(maps, sizeof maps[0], hv[1], f) != hv[1] || fread(npg, 8, 2, f) != 2)
		return -1;
	nmaps = hv[1];
	npg0 = npg[0];
	size_t nw = (size_t)((npg0 + 31) >> 5);
	cum = malloc(nw * 4);
	if (!cum || fread(cum, 4, nw, f) != nw)
		return -1;
	fclose(f);
	total = npg0 << 12;
	return 0;
}

static int filled(uint64_t foff) /* 粒 foff (64KB) に印があるか */
{
	for (uint64_t p = foff >> 12; p < (foff + GRAN) >> 12 && p < npg0; p++)
		if ((cum[p >> 5] >> (p & 31)) & 1)
			return 1;
	return 0;
}

/* 単位 (区画の位置 u0 から 2MB) の埋まった並び。starts / lens は粒の番号と数。本数を返す */
static int runs_of(uint64_t u0, uint64_t ulen, int *starts, int *lens)
{
	int n = 0, nb = (int)(ulen / GRAN);
	for (int b = 0; b < nb;) {
		if (!filled(u0 + (uint64_t)b * GRAN)) {
			b++;
			continue;
		}
		int e = b;
		while (e < nb && filled(u0 + (uint64_t)e * GRAN))
			e++;
		starts[n] = b;
		lens[n] = e - b;
		n++;
		b = e;
	}
	return n;
}

/* 子の [base, base + ulen) の placeholder に、並びごとのビューを置く。置いたビューの数 (失敗は -1) */
static int place(HANDLE child, HANDLE sec, uint64_t base, uint64_t u0, uint64_t ulen, const int *st, const int *ln, int nr)
{
	/* placeholder を並びの境 (並びの頭と終わり) で切る */
	uint64_t cutpos[2 * BPU + 2];
	int nc = 0;
	for (int i = 0; i < nr; i++) {
		cutpos[nc++] = (uint64_t)st[i] * GRAN;
		cutpos[nc++] = (uint64_t)(st[i] + ln[i]) * GRAN;
	}
	/* 切る: 頭から順に「頭〜次の切れ目」を切り出す */
	uint64_t prev = 0;
	for (int i = 0; i < nc; i++) {
		uint64_t c = cutpos[i];
		if (c == prev || c >= ulen)
			continue;
		if (!VirtualFreeEx(child, (void *)(uintptr_t)(base + prev), c - prev, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER))
			return -1;
		prev = c;
	}
	int nv = 0;
	for (int i = 0; i < nr; i++) {
		uint64_t a = base + (uint64_t)st[i] * GRAN, sz = (uint64_t)ln[i] * GRAN;
		void *v = mv3(sec, child, (void *)(uintptr_t)a, u0 + (uint64_t)st[i] * GRAN, sz, MEM_REPLACE_PLACEHOLDER,
			      PAGE_EXECUTE_READ, NULL, 0);
		if (v != (void *)(uintptr_t)a)
			return -1;
		nv++;
	}
	return nv;
}

/* 置いたビューを外し、placeholder を 1 つにまとめ直す */
static int unplace(HANDLE child, uint64_t base, uint64_t ulen, const int *st, const int *ln, int nr)
{
	for (int i = 0; i < nr; i++)
		if (!uv2(child, (void *)(uintptr_t)(base + (uint64_t)st[i] * GRAN), MEM_PRESERVE_PLACEHOLDER))
			return -1;
	/* 切っていなければ (1 本で単位の全部) まとめ直さない */
	if (!(nr == 1 && st[0] == 0 && (uint64_t)ln[0] * GRAN >= ulen))
		if (!VirtualFreeEx(child, (void *)(uintptr_t)base, ulen, MEM_RELEASE | MEM_COALESCE_PLACEHOLDERS))
			return -1;
	return 0;
}

static HANDLE child_proc(PROCESS_INFORMATION *pi)
{
	char self[MAX_PATH];
	GetModuleFileNameA(NULL, self, sizeof self);
	char cmd[MAX_PATH + 16];
	snprintf(cmd, sizeof cmd, "\"%s\" --child", self);
	STARTUPINFOA si = {sizeof si};
	if (!CreateProcessA(NULL, cmd, NULL, NULL, FALSE, CREATE_SUSPENDED, NULL, NULL, &si, pi))
		return NULL;
	return pi->hProcess;
}

static int cmp_d(const void *a, const void *b)
{
	double x = *(const double *)a, y = *(const double *)b;
	return x < y ? -1 : x > y;
}

static double median(double *v, int n)
{
	qsort(v, (size_t)n, sizeof *v, cmp_d);
	return v[n / 2];
}

int main(int argc, char **argv)
{
	SetConsoleOutputCP(CP_UTF8);
	if (argc >= 2 && !strcmp(argv[1], "--child")) {
		Sleep(INFINITE);
		return 0;
	}
	if (argc < 2) {
		printf("使い方: e17.exe <dscws-*.bin>\n");
		return 1;
	}
	QueryPerformanceFrequency(&qpf);
	HMODULE k = GetModuleHandleA("kernelbase.dll");
	va2 = (VirtualAlloc2_t)(void *)GetProcAddress(k, "VirtualAlloc2");
	mv3 = (MapViewOfFile3_t)(void *)GetProcAddress(k, "MapViewOfFile3");
	uv2 = (UnmapViewOfFile2_t)(void *)GetProcAddress(k, "UnmapViewOfFile2");
	if (load(argv[1]) < 0) {
		printf("ビット表を読めない: %s\n", argv[1]);
		return 1;
	}
	printf("影の大きさ %.1f MB、mapping %u 個\n", (double)total / 1048576.0, nmaps);

	/* 区画: ページファイル裏、SEC_RESERVE、実行も読み書きも許す */
	HANDLE sec = CreateFileMappingA(INVALID_HANDLE_VALUE, NULL, PAGE_EXECUTE_READWRITE | SEC_RESERVE, (DWORD)(total >> 32),
				       (DWORD)total, NULL);
	uint8_t *pv = sec ? MapViewOfFile(sec, FILE_MAP_ALL_ACCESS, 0, 0, 0) : NULL;
	if (!pv) {
		printf("区画を作れない err=%lu\n", GetLastError());
		return 1;
	}
	/* 1. 埋める: 本体の mapping の印のある粒を全部コミットして書く */
	uint8_t *src = malloc(GRAN);
	for (size_t i = 0; i < GRAN; i++)
		src[i] = (uint8_t)(i * 131 + 7);
	uint64_t nfill = 0;
	double t0 = now_us();
	for (uint32_t m = 0; m < nmaps; m++) {
		if (maps[m].kind)
			continue;
		for (uint64_t b = 0; b < maps[m].size; b += GRAN) {
			uint64_t fo = maps[m].foff + b;
			if (!filled(fo))
				continue;
			uint64_t len = maps[m].size - b < GRAN ? maps[m].size - b : GRAN;
			if (!VirtualAlloc(pv + fo, len, MEM_COMMIT, PAGE_READWRITE)) {
				printf("コミットできない err=%lu (%llu 個目)\n", GetLastError(), (unsigned long long)nfill);
				return 1;
			}
			memcpy(pv + fo, src, len);
			nfill++;
		}
	}
	double tf = now_us() - t0;
	MEMORYSTATUSEX ms = {sizeof ms};
	GlobalMemoryStatusEx(&ms);
	printf("1. 埋めた粒 %llu 個 (%.1f MB): 1 粒 %.2f µs (コミット + 64KB の書き)。コミットの残り %.1f GB\n",
	       (unsigned long long)nfill, (double)nfill * 64.0 / 1024.0, tf / (double)nfill,
	       (double)ms.ullAvailPageFile / 1073741824.0);

	/* 4. 埋まっていない所を読む (親のビュー) */
	{
		uint64_t hole = UINT64_MAX;
		for (uint32_t m = 0; m < nmaps && hole == UINT64_MAX; m++)
			for (uint64_t b = 0; !maps[m].kind && b < maps[m].size; b += GRAN)
				if (!filled(maps[m].foff + b)) {
					hole = maps[m].foff + b;
					break;
				}
		/* 落ちずに読めるかを ReadProcessMemory で見る (読めなければ失敗が返る)。ページの状態も */
		uint8_t x = 0;
		SIZE_T got = 0;
		BOOL ok = ReadProcessMemory(GetCurrentProcess(), pv + hole, &x, 1, &got);
		DWORD err = ok ? 0 : GetLastError();
		MEMORY_BASIC_INFORMATION mb;
		VirtualQuery(pv + hole, &mb, sizeof mb);
		printf("4. 埋まっていない所 (位置 %#llx): 読み %s (err=%lu)、状態 %s、保護 %#lx\n", (unsigned long long)hole,
		       ok ? "できた" : "できない", err, mb.State == MEM_COMMIT ? "COMMIT" : mb.State == MEM_RESERVE ? "RESERVE" : "FREE",
		       mb.Protect);
	}

	/* 単位 (2MB、mapping の頭から) ごとの並びを数え、多い / 中くらい / 1 本の単位を選ぶ */
	int st[BPU], ln[BPU];
	uint64_t umax = 0, umid = 0, ufull = 0;
	int rmax = 0, nunits = 0;
	double rsum = 0;
	for (uint32_t m = 0; m < nmaps; m++) {
		if (maps[m].kind)
			continue;
		for (uint64_t u = 0; u + UNIT <= maps[m].size; u += UNIT) {
			int r = runs_of(maps[m].foff + u, UNIT, st, ln);
			if (!r)
				continue;
			nunits++;
			rsum += r;
			if (r > rmax) {
				rmax = r;
				umax = maps[m].foff + u;
			}
			if (r == 3 && !umid)
				umid = maps[m].foff + u;
			if (r == 1 && ln[0] == BPU && !ufull)
				ufull = maps[m].foff + u;
		}
	}
	printf("単位 (2MB) %d 個、並び 平均 %.2f 本、最大 %d 本\n", nunits, rsum / nunits, rmax);

	/* 2 と 3: 子に置けるか、書ける保護に上げられるか */
	PROCESS_INFORMATION pi;
	HANDLE ch = child_proc(&pi);
	if (!ch) {
		printf("子を作れない\n");
		return 1;
	}
	HANDLE ro = NULL;
	DuplicateHandle(GetCurrentProcess(), sec, GetCurrentProcess(), &ro, SECTION_MAP_READ | SECTION_MAP_EXECUTE | SECTION_QUERY,
			FALSE, 0);
	for (int which = 0; which < 2; which++) {
		HANDLE h = which ? ro : sec;
		uint64_t base = CHILD_BASE + (uint64_t)which * (UNIT * 4);
		if (va2(ch, (void *)(uintptr_t)base, UNIT, MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS, NULL, 0) !=
		    (void *)(uintptr_t)base) {
			printf("placeholder を取れない err=%lu\n", GetLastError());
			return 1;
		}
		int nr = runs_of(umid, UNIT, st, ln);
		int nv = place(ch, h, base, umid, UNIT, st, ln, nr);
		DWORD old = 0;
		BOOL up = nv > 0 && VirtualProtectEx(ch, (void *)(uintptr_t)(base + (uint64_t)st[0] * GRAN), 4096, PAGE_EXECUTE_READWRITE, &old);
		DWORD uperr = up ? 0 : GetLastError();
		printf("2/3. ハンドル %s: ビュー %d 枚を置けた%s。書ける保護に上げる: %s (err=%lu)\n",
		       which ? "読む・実行だけ" : "全部の権限", nv, nv < 0 ? " (失敗)" : "", up ? "できた" : "断られた", uperr);
		if (up)
			VirtualProtectEx(ch, (void *)(uintptr_t)(base + (uint64_t)st[0] * GRAN), 4096, PAGE_EXECUTE_READ, &old);
		unplace(ch, base, UNIT, st, ln, nr);
		VirtualFreeEx(ch, (void *)(uintptr_t)base, 0, MEM_RELEASE);
	}

	/* 5. 並べる費用 (置く + 外す)。読む・実行だけのハンドルで */
	{
		struct {
			const char *name;
			uint64_t u0;
			int whole;
		} cases[] = {{"並びの多い単位", umax, 0}, {"3 本の単位", umid, 0}, {"埋まり切った単位", ufull, 0}, {"今の形 (単位に 1 枚)", umid, 1}};
		uint64_t base = CHILD_BASE + 16 * UNIT;
		va2(ch, (void *)(uintptr_t)base, UNIT, MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS, NULL, 0);
		for (int c = 0; c < 4; c++) {
			int nr;
			if (cases[c].whole) {
				nr = 1;
				st[0] = 0;
				ln[0] = BPU;
			} else {
				nr = runs_of(cases[c].u0, UNIT, st, ln);
			}
			double tp[200], tu[200];
			int bad = 0;
			for (int r = 0; r < 200; r++) {
				double a = now_us();
				if (place(ch, ro, base, cases[c].u0, UNIT, st, ln, nr) < 0)
					bad++;
				double b = now_us();
				if (unplace(ch, base, UNIT, st, ln, nr) < 0)
					bad++;
				double e = now_us();
				tp[r] = b - a;
				tu[r] = e - b;
			}
			printf("5. %s (%d 本): 置く %.1f µs、外す %.1f µs (中央値、200 回%s)\n", cases[c].name, nr, median(tp, 200),
			       median(tu, 200), bad ? "、失敗あり" : "");
		}
		VirtualFreeEx(ch, (void *)(uintptr_t)base, 0, MEM_RELEASE);
	}
	TerminateProcess(ch, 0);
	WaitForSingleObject(ch, INFINITE);
	CloseHandle(pi.hThread);
	CloseHandle(ch);

	/* 6. プロセスを消す時間: 350 単位に、並び (umax、umid、ufull を順に) / 1 枚 */
	for (int mode = 0; mode < 2; mode++) {
		double tk[5];
		int views = 0;
		for (int rep = 0; rep < 5; rep++) {
			ch = child_proc(&pi);
			views = 0;
			for (int u = 0; u < 350; u++) {
				uint64_t base = CHILD_BASE + (uint64_t)u * UNIT;
				uint64_t u0 = u % 3 == 0 ? umax : u % 3 == 1 ? umid : ufull;
				va2(ch, (void *)(uintptr_t)base, UNIT, MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS, NULL, 0);
				int nr;
				if (mode) {
					nr = 1;
					st[0] = 0;
					ln[0] = BPU;
				} else {
					nr = runs_of(u0, UNIT, st, ln);
				}
				int nv = place(ch, ro, base, u0, UNIT, st, ln, nr);
				views += nv > 0 ? nv : 0;
			}
			double a = now_us();
			TerminateProcess(ch, 0);
			WaitForSingleObject(ch, INFINITE);
			tk[rep] = now_us() - a;
			CloseHandle(pi.hThread);
			CloseHandle(ch);
		}
		printf("6. %s: ビュー %d 枚の子を消す %.0f µs (中央値、5 回)\n", mode ? "単位に 1 枚" : "並びごと", views, median(tk, 5));
	}
	return 0;
}
