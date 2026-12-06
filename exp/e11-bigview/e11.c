/*
 * 実験 E11: 大きなファイルの区画 (860 MB) のビューを、ほかのプロセスの placeholder に置く。VirtualQueryEx の重さ。
 *
 * internal/design/shared-cache-view.md の 3「Windows の制約」と 4 の M2 を、XNU 抜きで確かめる。
 * 子のプロセスは自分自身を "child <id>" で起動したもの。名前付きの小さな区画 (struct ctl) で頼みを受け、
 * 自分のプロセスの中で読む (ページに触れる) か、VirtualQuery を測る。
 *
 * ビルド (MSYS2 の道具):
 *   PATH=/d/MSYS2/opt/bin:/d/MSYS2/usr/bin:$PATH x86_64-w64-mingw32-gcc -O2 -Wall -o e11.exe e11.c -lpsapi
 * 動かし方: ./e11.exe [--fresh] [--density] [置き場所]   (置き場所に big.bin (860 MB) を作る。既定は tmp。--fresh は作り直す。
 *          --density は 2b (触れ方と VirtualQueryEx) だけ)
 */
#define _WIN32_WINNT 0x0A00
#include <windows.h>
#include <psapi.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <x86intrin.h>

#ifndef MEM_COALESCE_PLACEHOLDERS
#define MEM_COALESCE_PLACEHOLDERS 0x1
#endif
#ifndef MEM_PRESERVE_PLACEHOLDER
#define MEM_PRESERVE_PLACEHOLDER 0x2
#endif
#ifndef MEM_REPLACE_PLACEHOLDER
#define MEM_REPLACE_PLACEHOLDER 0x4000
#endif
#ifndef MEM_RESERVE_PLACEHOLDER
#define MEM_RESERVE_PLACEHOLDER 0x40000
#endif

#define PG 4096ull
#define K64 0x10000ull
#define MB (1ull << 20)
#define FILESZ (860ull * MB)
#define NPAGES (FILESZ / PG)
#define EXEC_PAGE 1000ull
#define EXEC_OFF (EXEC_PAGE * PG + 0x100)
#define MAXS 4096
/* 子の番地: 16TB から 4GB ごとの枠 */
#define AT(i) ((char *)(uintptr_t)(0x100000000000ull + (uint64_t)(i) * 0x100000000ull))

typedef PVOID(WINAPI *VirtualAlloc2_t)(HANDLE, PVOID, SIZE_T, ULONG, ULONG, void *, ULONG);
typedef PVOID(WINAPI *MapViewOfFile3_t)(HANDLE, HANDLE, PVOID, ULONG64, SIZE_T, ULONG, ULONG, void *, ULONG);
typedef BOOL(WINAPI *UnmapViewOfFile2_t)(HANDLE, PVOID, ULONG);
static VirtualAlloc2_t pVA2;
static MapViewOfFile3_t pMV3;
static UnmapViewOfFile2_t pUV2;

static double tsc_per_us;
static HANDLE secRX, secR, pfsec;

/* ---- 時間と数え ---- */

static void calib(void)
{
	LARGE_INTEGER f, a, b;
	QueryPerformanceFrequency(&f);
	QueryPerformanceCounter(&a);
	uint64_t t0 = __rdtsc();
	do
		QueryPerformanceCounter(&b);
	while (b.QuadPart - a.QuadPart < f.QuadPart / 5);
	uint64_t t1 = __rdtsc();
	tsc_per_us = (double)(t1 - t0) / ((double)(b.QuadPart - a.QuadPart) * 1e6 / (double)f.QuadPart);
}
static double us(uint64_t t)
{
	return (double)t / tsc_per_us;
}
static int cmpu(const void *a, const void *b)
{
	uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
	return x < y ? -1 : x > y;
}
struct samp {
	uint64_t s[MAXS];
	int n;
};
static void sadd(struct samp *s, uint64_t t)
{
	if (s->n < MAXS)
		s->s[s->n++] = t;
}
/* 中央値と p90 (µs) を出す */
static void spr(const char *label, struct samp *s)
{
	if (!s->n) {
		printf("  %-58s (なし)\n", label);
		return;
	}
	qsort(s->s, s->n, sizeof s->s[0], cmpu);
	printf("  %-58s 中央 %10.2f µs  p90 %10.2f µs  n=%d\n", label, us(s->s[s->n / 2]), us(s->s[(s->n - 1) * 9 / 10]), s->n);
}
/* OP を、30 回以上、2000 回か 1 秒まで繰り返して測る */
#define BENCH(lbl, ...)                                                                                     \
	do {                                                                                                \
		static struct samp s_;                                                                      \
		s_.n = 0;                                                                                   \
		uint64_t st_ = __rdtsc(), lim_ = (uint64_t)(tsc_per_us * 1e6);                              \
		while (s_.n < 2000 && (s_.n < 30 || __rdtsc() - st_ < lim_)) {                              \
			uint64_t t0_ = __rdtsc();                                                           \
			__VA_ARGS__;                                                                        \
			sadd(&s_, __rdtsc() - t0_);                                                         \
		}                                                                                           \
		spr(lbl, &s_);                                                                              \
	} while (0)

/* ---- 子のプロセス ---- */

enum { OP_NONE, OP_TOUCH, OP_VQ, OP_EXIT };
struct ctl {
	volatile LONG op;
	LONG rc;
	uint64_t addr, stride, count;
	uint64_t ticks, sum, n;
	MEMORY_BASIC_INFORMATION mbi;
	uint64_t s[MAXS];
};
struct kid {
	HANDLE proc, req, done, map;
	struct ctl *c;
	DWORD pid;
};
static HANDLE job;
static int nkid;

static int child_main(const char *id)
{
	char n[64];
	snprintf(n, sizeof n, "Local\\e11-ctl-%s", id);
	HANDLE m = OpenFileMappingA(FILE_MAP_ALL_ACCESS, FALSE, n);
	snprintf(n, sizeof n, "Local\\e11-req-%s", id);
	HANDLE req = OpenEventA(EVENT_ALL_ACCESS, FALSE, n);
	snprintf(n, sizeof n, "Local\\e11-done-%s", id);
	HANDLE done = OpenEventA(EVENT_ALL_ACCESS, FALSE, n);
	if (!m || !req || !done)
		return 3;
	struct ctl *c = MapViewOfFile(m, FILE_MAP_ALL_ACCESS, 0, 0, sizeof *c);
	for (;;) {
		WaitForSingleObject(req, INFINITE);
		if (c->op == OP_EXIT) {
			SetEvent(done);
			return 0;
		}
		if (c->op == OP_TOUCH) {
			uint64_t sum = 0, t0 = __rdtsc();
			for (uint64_t i = 0; i < c->count; i++)
				sum += *(volatile uint8_t *)(uintptr_t)(c->addr + i * c->stride);
			c->ticks = __rdtsc() - t0;
			c->sum = sum;
		} else if (c->op == OP_VQ) {
			uint64_t st = __rdtsc(), lim = (uint64_t)(c->ticks), k = 0;
			MEMORY_BASIC_INFORMATION mb;
			while (k < 2000 && (k < 30 || __rdtsc() - st < lim)) {
				uint64_t t0 = __rdtsc();
				VirtualQuery((void *)(uintptr_t)c->addr, &mb, sizeof mb);
				c->s[k++] = __rdtsc() - t0;
			}
			c->n = k;
			c->mbi = mb;
		}
		c->op = OP_NONE;
		SetEvent(done);
	}
}
static struct kid spawn(void)
{
	struct kid k = {0};
	char n[64], id[32], self[MAX_PATH], cmd[MAX_PATH + 64];
	snprintf(id, sizeof id, "%lu-%d", GetCurrentProcessId(), nkid++);
	snprintf(n, sizeof n, "Local\\e11-ctl-%s", id);
	k.map = CreateFileMappingA(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0, sizeof(struct ctl), n);
	k.c = MapViewOfFile(k.map, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(struct ctl));
	snprintf(n, sizeof n, "Local\\e11-req-%s", id);
	k.req = CreateEventA(NULL, FALSE, FALSE, n);
	snprintf(n, sizeof n, "Local\\e11-done-%s", id);
	k.done = CreateEventA(NULL, FALSE, FALSE, n);
	GetModuleFileNameA(NULL, self, sizeof self);
	snprintf(cmd, sizeof cmd, "\"%s\" child %s", self, id);
	STARTUPINFOA si = {sizeof si};
	PROCESS_INFORMATION pi;
	if (!CreateProcessA(NULL, cmd, NULL, NULL, FALSE, CREATE_SUSPENDED, NULL, NULL, &si, &pi)) {
		printf("CreateProcess 失敗 err=%lu\n", GetLastError());
		exit(2);
	}
	AssignProcessToJobObject(job, pi.hProcess);
	ResumeThread(pi.hThread);
	CloseHandle(pi.hThread);
	k.proc = pi.hProcess;
	k.pid = pi.dwProcessId;
	return k;
}
static void kcall(struct kid *k, LONG op)
{
	k->c->op = op;
	SetEvent(k->req);
	if (WaitForSingleObject(k->done, 600000) != WAIT_OBJECT_0) {
		printf("子が答えない\n");
		exit(2);
	}
}
/* 子が自分で [at, at+n) の中の count ページ (等間隔) を読む。1 ページの µs を返す */
static double ktouch(struct kid *k, char *at, uint64_t n, uint64_t count)
{
	if (count > n / PG)
		count = n / PG;
	if (!count)
		count = 1;
	k->c->addr = (uintptr_t)at;
	k->c->stride = (n / PG / count) * PG;
	k->c->count = count;
	kcall(k, OP_TOUCH);
	return us(k->c->ticks) / (double)count;
}
/* 子の中で VirtualQuery(at) を測る */
static void kvq(struct kid *k, const char *label, char *at)
{
	k->c->addr = (uintptr_t)at;
	k->c->ticks = (uint64_t)(tsc_per_us * 1e6);
	kcall(k, OP_VQ);
	struct samp s;
	s.n = (int)k->c->n;
	memcpy(s.s, k->c->s, s.n * sizeof s.s[0]);
	char l[128];
	snprintf(l, sizeof l, "%s [子の中で VirtualQuery、region %llu ページ]", label, (unsigned long long)k->c->mbi.RegionSize / PG);
	spr(l, &s);
}

/* ---- placeholder とビュー ---- */

static void *ph_make(HANDLE p, void *at, uint64_t n)
{
	return pVA2(p, at, n, MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS, NULL, 0);
}
static int ph_split(HANDLE p, void *at, uint64_t n)
{
	return VirtualFreeEx(p, at, n, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER) != 0;
}
static int ph_coalesce(HANDLE p, void *at, uint64_t n)
{
	return VirtualFreeEx(p, at, n, MEM_RELEASE | MEM_COALESCE_PLACEHOLDERS) != 0;
}
static int ph_free(HANDLE p, void *at)
{
	return VirtualFreeEx(p, at, 0, MEM_RELEASE) != 0;
}
static void *mv(HANDLE sec, HANDLE p, void *at, uint64_t off, uint64_t n, ULONG prot)
{
	return pMV3(sec, p, at, off, n, MEM_REPLACE_PLACEHOLDER, prot, NULL, 0);
}
static int uv(HANDLE p, void *at)
{
	return pUV2(p, at, MEM_PRESERVE_PLACEHOLDER) != 0;
}

static int fails;
static void check(const char *what, int ok)
{
	DWORD e = GetLastError();
	if (ok)
		printf("  %-78s OK\n", what);
	else
		printf("  %-78s 失敗 (err=%lu)\n", what, e);
	if (!ok)
		fails++;
}
/* 結果が「失敗するはず」のもの: 失敗なら err を出す */
static void expect_fail(const char *what, int ok)
{
	DWORD e = GetLastError();
	if (ok)
		printf("  %-78s できた\n", what);
	else
		printf("  %-78s できない (err=%lu)\n", what, e);
}
/* 子の at の 8 バイトが、ファイルの off のページの番号か */
static int chk(HANDLE p, char *at, uint64_t off)
{
	uint64_t v = ~0ull;
	SIZE_T got = 0;
	if (!ReadProcessMemory(p, at, &v, 8, &got) || got != 8)
		return 0;
	return v == off / PG;
}
static DWORD exec_at(HANDLE p, void *a)
{
	HANDLE t = CreateRemoteThread(p, NULL, 0, (LPTHREAD_START_ROUTINE)a, NULL, 0, NULL);
	if (!t)
		return 0xffffffff;
	DWORD r = 0xfffffffe;
	if (WaitForSingleObject(t, 10000) == WAIT_OBJECT_0)
		GetExitCodeThread(t, &r);
	CloseHandle(t);
	return r;
}
static void vq_report(const char *label, HANDLE p, char *a)
{
	MEMORY_BASIC_INFORMATION m = {0};
	char l[160];
	VirtualQueryEx(p, a, &m, sizeof m);
	snprintf(l, sizeof l, "%s [region %llu ページ]", label, (unsigned long long)m.RegionSize / PG);
	BENCH(l, VirtualQueryEx(p, a, &m, sizeof m));
}
/* 作業セットに入っているページ (Valid) と、共有の数 */
static void ws_count(HANDLE p, char *at, uint64_t npg, uint64_t step, const char *label)
{
	uint64_t n = (npg + step - 1) / step;
	PSAPI_WORKING_SET_EX_INFORMATION *w = calloc(n, sizeof *w);
	for (uint64_t i = 0; i < n; i++)
		w[i].VirtualAddress = at + i * step * PG;
	if (!QueryWorkingSetEx(p, w, (DWORD)(n * sizeof *w))) {
		printf("  QueryWorkingSetEx 失敗 err=%lu\n", GetLastError());
		free(w);
		return;
	}
	uint64_t valid = 0, shared = 0, sc[8] = {0};
	for (uint64_t i = 0; i < n; i++) {
		ULONG_PTR f = w[i].VirtualAttributes.Flags;
		if (f & 1) {
			valid++;
			sc[(f >> 1) & 7]++;
			if (f & (1 << 15))
				shared++;
		}
	}
	printf("  %-40s 調べた %llu ページ: 作業セットに %llu、Shared %llu、ShareCount 1:%llu 2:%llu 3:%llu 4+:%llu\n", label,
	       (unsigned long long)n, (unsigned long long)valid, (unsigned long long)shared, (unsigned long long)sc[1],
	       (unsigned long long)sc[2], (unsigned long long)sc[3],
	       (unsigned long long)(sc[4] + sc[5] + sc[6] + sc[7]));
	free(w);
}
static void mem_report(const char *label, struct kid *k)
{
	PROCESS_MEMORY_COUNTERS_EX pm = {sizeof pm};
	PERFORMANCE_INFORMATION pi = {sizeof pi};
	GetProcessMemoryInfo(k->proc, (PROCESS_MEMORY_COUNTERS *)&pm, sizeof pm);
	GetPerformanceInfo(&pi, sizeof pi);
	printf("  %-40s 子の PrivateUsage %7.1f MB、WorkingSet %7.1f MB、系のコミット %8.1f MB\n", label,
	       pm.PrivateUsage / 1048576.0, pm.WorkingSetSize / 1048576.0, (double)pi.CommitTotal * pi.PageSize / 1048576.0);
}

/* ---- 穴: 塊のビュー (cb、大きさ cs、ファイルの位置 fo) の ho に 64KB の穴をあけ、4KB のページファイルのビューを置く ---- */

static int hole_punch(HANDLE p, char *cb, uint64_t cs, uint64_t fo, uint64_t ho)
{
	if (!uv(p, cb))
		return -1;
	if (ho && !ph_split(p, cb, ho))
		return -2;
	if (ho + K64 < cs && !ph_split(p, cb + ho, K64))
		return -3;
	if (ho && mv(secRX, p, cb, fo, ho, PAGE_EXECUTE_READ) != cb)
		return -4;
	if (ho + K64 < cs && mv(secRX, p, cb + ho + K64, fo + ho + K64, cs - ho - K64, PAGE_EXECUTE_READ) != cb + ho + K64)
		return -5;
	if (!ph_split(p, cb + ho, PG))
		return -6;
	if (mv(pfsec, p, cb + ho, 0, PG, PAGE_READWRITE) != cb + ho)
		return -7;
	return 0;
}
static int hole_fill(HANDLE p, char *cb, uint64_t cs, uint64_t fo, uint64_t ho)
{
	if (!uv(p, cb + ho))
		return -1;
	if (!ph_coalesce(p, cb + ho, K64))
		return -2;
	if (ho && !uv(p, cb))
		return -3;
	if (ho + K64 < cs && !uv(p, cb + ho + K64))
		return -4;
	if (!ph_coalesce(p, cb, cs))
		return -5;
	if (mv(secRX, p, cb, fo, cs, PAGE_EXECUTE_READ) != cb)
		return -6;
	return 0;
}

/* ---- 試験のファイル ---- */

static void make_file(const char *path)
{
	HANDLE f = CreateFileA(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_FLAG_NO_BUFFERING | FILE_FLAG_WRITE_THROUGH, NULL);
	if (f == INVALID_HANDLE_VALUE) {
		printf("%s を作れない err=%lu\n", path, GetLastError());
		exit(2);
	}
	uint8_t *b = VirtualAlloc(NULL, MB, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
	static const uint8_t code[] = {0xb8, 0x2a, 0, 0, 0, 0xc3}; /* mov eax, 42; ret */
	uint64_t t0 = __rdtsc();
	for (uint64_t off = 0; off < FILESZ; off += MB) {
		memset(b, 0x5a, MB);
		for (uint64_t p = 0; p < MB; p += PG) {
			uint64_t idx = (off + p) / PG;
			memcpy(b + p, &idx, 8);
			if (idx == EXEC_PAGE)
				memcpy(b + p + 0x100, code, sizeof code);
		}
		DWORD w;
		if (!WriteFile(f, b, MB, &w, NULL) || w != MB) {
			printf("書けない err=%lu\n", GetLastError());
			exit(2);
		}
	}
	CloseHandle(f);
	VirtualFree(b, 0, MEM_RELEASE);
	printf("  big.bin (860 MB) を書いた (キャッシュを通さず): %.0f ms\n", us(__rdtsc() - t0) / 1000);
}

/* ---- 1. 置けるか ---- */

static void part1(struct kid *A, struct kid *B)
{
	HANDLE a = A->proc;
	char l[160];
	uint64_t t0;
	printf("\n== 1. 置けるか ==\n");

	/* F1 ふつうのビュー (placeholder なし) を決めた番地に */
	t0 = __rdtsc();
	void *v = pMV3(secRX, a, AT(0), 0, FILESZ, 0, PAGE_EXECUTE_READ, NULL, 0);
	printf("  (ふつうのビュー 860 MB を子に置く: %.1f µs)\n", us(__rdtsc() - t0));
	check("F1 ふつうのビュー 860 MB を子の決めた番地に PAGE_EXECUTE_READ で置く", v == AT(0));
	check("F1 中身 (頭、真ん中、終わり)", chk(a, AT(0), 0) && chk(a, AT(0) + FILESZ / 2, FILESZ / 2) && chk(a, AT(0) + FILESZ - PG, FILESZ - PG));
	t0 = __rdtsc();
	DWORD r = exec_at(a, AT(0) + EXEC_OFF);
	printf("  (初めての実行 CreateRemoteThread〜終わり: %.1f µs)\n", us(__rdtsc() - t0));
	check("F1 ビューの中のコードを CreateRemoteThread で実行して 42", r == 42);
	check("F1 外す (UnmapViewOfFile2 0)", pUV2(a, AT(0), 0));

	/* F2 placeholder 1 つを丸ごと置き換える */
	check("F2 860 MB の placeholder を作る", ph_make(a, AT(1), FILESZ) == AT(1));
	check("F2 丸ごと 1 つのビューで置き換える (MEM_REPLACE_PLACEHOLDER)", mv(secRX, a, AT(1), 0, FILESZ, PAGE_EXECUTE_READ) == AT(1));
	check("F2 中身", chk(a, AT(1) + 12345 * PG, 12345 * PG) && chk(a, AT(1) + FILESZ - PG, FILESZ - PG));
	check("F2 実行して 42", exec_at(a, AT(1) + EXEC_OFF) == 42);
	check("F2 外して placeholder に戻す (MEM_PRESERVE_PLACEHOLDER)", uv(a, AT(1)));
	check("F2 placeholder を消す", ph_free(a, AT(1)));

	/* F3 64KB の倍数でない大きさ、F4 4KB の位置と番地 */
	check("F3 1 MB の placeholder を作り、頭の 68KB を切り出す", ph_make(a, AT(2), MB) == AT(2) && ph_split(a, AT(2), 68 * 1024));
	check("F3 68KB ちょうどの placeholder に 68KB のビュー (位置 0)", mv(secRX, a, AT(2), 0, 68 * 1024, PAGE_EXECUTE_READ) == AT(2));
	check("F3 中身 (17 ページ目)", chk(a, AT(2) + 16 * PG, 16 * PG));
	check("F4 64KB の境でない番地 (+68KB) で 4KB を切り出す", ph_split(a, AT(2) + 68 * 1024, PG));
	check("F4 そこにファイルの位置 0x3000 の 4KB を置く", mv(secRX, a, AT(2) + 68 * 1024, 3 * PG, PG, PAGE_EXECUTE_READ) == AT(2) + 68 * 1024);
	check("F4 中身 (3 ページ目)", chk(a, AT(2) + 68 * 1024, 3 * PG));
	check("F4 位置 0x3000 の 4KB を実行 (EXEC ページは 1000 なので、ここは 1000 ページ目を 4KB の位置で置き直す)",
	      ph_split(a, AT(2) + 72 * 1024, PG) && mv(secRX, a, AT(2) + 72 * 1024, EXEC_PAGE * PG, PG, PAGE_EXECUTE_READ) == AT(2) + 72 * 1024 &&
	      exec_at(a, AT(2) + 72 * 1024 + 0x100) == 42);
	uv(a, AT(2));
	uv(a, AT(2) + 68 * 1024);
	uv(a, AT(2) + 72 * 1024);
	check("F3 外した 3 つと残りを MEM_COALESCE_PLACEHOLDERS で 1 つにまとめる", ph_coalesce(a, AT(2), MB));
	{
		MEMORY_BASIC_INFORMATION m;
		VirtualQueryEx(a, AT(2), &m, sizeof m);
		snprintf(l, sizeof l, "F3 まとめた後の region が 1 MB (%#llx)", (unsigned long long)m.RegionSize);
		check(l, m.RegionSize == MB);
	}
	/* 別々に作った placeholder (隣り合う) をまとめる */
	check("F3' 隣り合う 2 つの placeholder を別々に作る (64KB + 64KB)",
	      ph_make(a, AT(2) + 2 * MB, K64) == AT(2) + 2 * MB && ph_make(a, AT(2) + 2 * MB + K64, K64) == AT(2) + 2 * MB + K64);
	expect_fail("F3' 別々に作った 2 つを MEM_COALESCE_PLACEHOLDERS でまとめる", ph_coalesce(a, AT(2) + 2 * MB, 2 * K64));
	ph_free(a, AT(2));
	ph_free(a, AT(2) + 2 * MB);
	ph_free(a, AT(2) + 2 * MB + K64);

	/* F5 64MB の塊 */
	int ok = ph_make(a, AT(3), FILESZ) == AT(3);
	int nch = 0;
	for (uint64_t o = 0; ok && o < FILESZ; o += 64 * MB, nch++) {
		uint64_t n = FILESZ - o < 64 * MB ? FILESZ - o : 64 * MB;
		if (n < FILESZ - o)
			ok = ph_split(a, AT(3) + o, n);
		ok = ok && mv(secRX, a, AT(3) + o, o, n, PAGE_EXECUTE_READ) == AT(3) + o && chk(a, AT(3) + o, o) && chk(a, AT(3) + o + n - PG, o + n - PG);
	}
	snprintf(l, sizeof l, "F5 860 MB を 64MB の塊 %d 個に切って、それぞれの位置で置く", nch);
	check(l, ok);
	check("F5 塊 0 の中のコードを実行して 42", exec_at(a, AT(3) + EXEC_OFF) == 42);

	/* F6 保護 */
	printf("  -- 保護\n");
	ok = ph_make(a, AT(4), 4 * K64) == AT(4);
	ph_split(a, AT(4), K64);
	ph_split(a, AT(4) + K64, K64);
	ph_split(a, AT(4) + 2 * K64, K64);
	expect_fail("F6 PAGE_READONLY の区画 (GENERIC_READ で開いた) を PAGE_EXECUTE_READ で置く",
		    mv(secR, a, AT(4), 0, K64, PAGE_EXECUTE_READ) == AT(4));
	check("F6 PAGE_READONLY の区画を PAGE_READONLY で置く", mv(secR, a, AT(4) + K64, 0, K64, PAGE_READONLY) == AT(4) + K64);
	{
		DWORD old;
		expect_fail("F6 そのビューを VirtualProtectEx で PAGE_EXECUTE_READ に上げる", VirtualProtectEx(a, AT(4) + K64, PG, PAGE_EXECUTE_READ, &old));
	}
	check("F6 PAGE_EXECUTE_READ の区画を PAGE_READONLY で置く", mv(secRX, a, AT(4) + 2 * K64, 0, K64, PAGE_READONLY) == AT(4) + 2 * K64);
	{
		DWORD old;
		expect_fail("F6 そのビューの 4KB を VirtualProtectEx で PAGE_EXECUTE_READ に上げる",
			    VirtualProtectEx(a, AT(4) + 2 * K64, PG, PAGE_EXECUTE_READ, &old));
	}
	{
		PERFORMANCE_INFORMATION p0 = {sizeof p0}, p1 = {sizeof p1};
		PROCESS_MEMORY_COUNTERS_EX m0 = {sizeof m0}, m1 = {sizeof m1};
		GetPerformanceInfo(&p0, sizeof p0);
		GetProcessMemoryInfo(a, (PROCESS_MEMORY_COUNTERS *)&m0, sizeof m0);
		void *w = mv(secRX, a, AT(4) + 3 * K64, 0, K64, PAGE_EXECUTE_WRITECOPY);
		GetPerformanceInfo(&p1, sizeof p1);
		GetProcessMemoryInfo(a, (PROCESS_MEMORY_COUNTERS *)&m1, sizeof m1);
		expect_fail("F6 PAGE_EXECUTE_READ の区画を PAGE_EXECUTE_WRITECOPY で置く (64KB)", w == AT(4) + 3 * K64);
		printf("      その時の子の PrivateUsage の差 %+lld KB、系のコミットの差 %+lld KB (ほかの動きも入る)\n",
		       ((long long)m1.PrivateUsage - (long long)m0.PrivateUsage) / 1024,
		       ((long long)p1.CommitTotal - (long long)p0.CommitTotal) * (long long)p0.PageSize / 1024);
		if (w) {
			uint64_t x = 0x1122334455667788ull;
			SIZE_T n;
			check("F6 WRITECOPY のビューに WriteProcessMemory (自分だけに見える写し)", WriteProcessMemory(a, AT(4) + 3 * K64 + 8, &x, 8, &n));
			uv(a, AT(4) + 3 * K64);
		}
	}
	for (int i = 0; i < 4; i++)
		uv(a, AT(4) + i * K64);
	for (int i = 0; i < 4; i++)
		ph_free(a, AT(4) + i * K64);
	(void)ok;

	/* F6' 大きなビューの中の 4KB の保護を変える (塊 0 の 5 ページ目) */
	{
		DWORD old;
		char *pg = AT(3) + 5 * PG;
		MEMORY_BASIC_INFORMATION m;
		uint64_t x;
		SIZE_T n;
		check("F6' 64MB のビューの中の 4KB を PAGE_NOACCESS にする", VirtualProtectEx(a, pg, PG, PAGE_NOACCESS, &old));
		VirtualQueryEx(a, pg, &m, sizeof m);
		snprintf(l, sizeof l, "F6' VirtualQueryEx が protect %#lx、region %llu ページを返す", m.Protect, (unsigned long long)m.RegionSize / PG);
		check(l, m.Protect == PAGE_NOACCESS && m.RegionSize == PG);
		expect_fail("F6' そのページを ReadProcessMemory で読む", ReadProcessMemory(a, pg, &x, 8, &n));
		check("F6' 隣のページは読める", chk(a, pg + PG, 6 * PG));
		check("F6' PAGE_EXECUTE_READ に戻す", VirtualProtectEx(a, pg, PG, PAGE_EXECUTE_READ, &old) && chk(a, pg, 5 * PG));
		check("F6' PAGE_READONLY にして戻す", VirtualProtectEx(a, pg, PG, PAGE_READONLY, &old) && VirtualProtectEx(a, pg, PG, PAGE_EXECUTE_READ, &old));
		expect_fail("F6' PAGE_EXECUTE_READWRITE にする", VirtualProtectEx(a, pg, PG, PAGE_EXECUTE_READWRITE, &old));
		int wc = VirtualProtectEx(a, pg, PG, PAGE_EXECUTE_WRITECOPY, &old);
		expect_fail("F6' PAGE_EXECUTE_WRITECOPY にする", wc);
		if (wc)
			VirtualProtectEx(a, pg, PG, PAGE_EXECUTE_READ, &old);
		x = 1;
		expect_fail("F6' PAGE_EXECUTE_READ のビューに WriteProcessMemory で書く", WriteProcessMemory(a, pg + 8, &x, 8, &n));
		check("F6' 書こうとした後も中身はファイルのまま", chk(a, pg, 5 * PG));
		VirtualQueryEx(a, pg, &m, sizeof m);
		printf("      その後のページ: protect %#lx region %llu ページ\n", m.Protect, (unsigned long long)m.RegionSize / PG);
	}

	/* F7 ビューの一部だけを外す */
	expect_fail("F7 64MB のビューの途中 (+64KB) を UnmapViewOfFile2(PRESERVE) で外す", uv(a, AT(3) + K64));
	expect_fail("F7 64MB のビューの頭の 64KB だけを VirtualFreeEx(PRESERVE) で切る", ph_split(a, AT(3), K64));

	/* F8 穴: 塊 2 の +1MB に 64KB の穴、そこに 4KB のページファイルのビュー */
	{
		char *cb = AT(3) + 2 * 64 * MB;
		uint64_t fo = 2 * 64 * MB, ho = MB;
		t0 = __rdtsc();
		int e = hole_punch(a, cb, 64 * MB, fo, ho);
		double tp = us(__rdtsc() - t0);
		snprintf(l, sizeof l, "F8 塊を外し、切り、前後を置き直し、穴に 4KB のページファイルのビュー (%.1f µs、戻り %d)", tp, e);
		check(l, e == 0);
		uint64_t x = 0xabcdef, y = 0;
		SIZE_T n;
		check("F8 穴の 4KB に書いて読める", WriteProcessMemory(a, cb + ho, &x, 8, &n) && ReadProcessMemory(a, cb + ho, &y, 8, &n) && y == x);
		check("F8 穴の前と後ろのページの中身", chk(a, cb + ho - PG, fo + ho - PG) && chk(a, cb + ho + K64, fo + ho + K64) && chk(a, cb, fo));
		MEMORY_BASIC_INFORMATION m;
		VirtualQueryEx(a, cb + ho + PG, &m, sizeof m);
		printf("      穴の残り 60KB: state %#lx type %#lx region %llu KB\n", m.State, m.Type, (unsigned long long)m.RegionSize / 1024);
		t0 = __rdtsc();
		e = hole_fill(a, cb, 64 * MB, fo, ho);
		snprintf(l, sizeof l, "F8 穴をふさぐ (外し、MEM_COALESCE_PLACEHOLDERS、塊を置き直す。%.1f µs、戻り %d)", us(__rdtsc() - t0), e);
		check(l, e == 0);
		check("F8 ふさいだ後の中身", chk(a, cb + ho, fo + ho));
	}

	/* F9 2 つの子で同じ区画を共有するか */
	printf("  -- 2 つの子で共有\n");
	check("F9 子 B にも 860 MB を 1 つのビューで置く", ph_make(B->proc, AT(1), FILESZ) == AT(1) && mv(secRX, B->proc, AT(1), 0, FILESZ, PAGE_EXECUTE_READ) == AT(1));
	mem_report("子 A (触れる前)", A);
	ktouch(A, AT(3), 4000 * PG, 4000);
	ws_count(A->proc, AT(3), 4000, 1, "子 A が 4000 ページ読んだ後");
	ktouch(B, AT(1), 4000 * PG, 4000);
	ws_count(A->proc, AT(3), 4000, 1, "子 B も同じ 4000 ページを読んだ後 (A)");
	ws_count(B->proc, AT(1), 4000, 1, "同 (B)");
	mem_report("子 A (4000 ページ読んだ後)", A);
	uv(B->proc, AT(1));
	ph_free(B->proc, AT(1));
	for (uint64_t o = 0; o < FILESZ; o += 64 * MB)
		uv(a, AT(3) + o);
	check("F 塊 14 個を外した後、まとめて消す", ph_coalesce(a, AT(3), FILESZ) && ph_free(a, AT(3)));
}

/* ---- 2. VirtualQueryEx の重さ ---- */

static void vq_set(struct kid *A, char *at, uint64_t n, const char *state)
{
	char l[160];
	snprintf(l, sizeof l, "%s 頭", state);
	vq_report(l, A->proc, at);
	if (n > PG) {
		snprintf(l, sizeof l, "%s 真ん中", state);
		vq_report(l, A->proc, at + (n / 2 & ~(PG - 1)));
		snprintf(l, sizeof l, "%s 終わりの 4KB", state);
		vq_report(l, A->proc, at + n - PG);
	}
	snprintf(l, sizeof l, "%s 頭", state);
	kvq(A, l, at);
}

static void part2(struct kid *A, struct kid *B)
{
	HANDLE a = A->proc;
	char l[160];
	static const uint64_t sizes[] = {FILESZ, 64 * MB, 16 * MB, 4 * MB, K64, PG};
	static const char *names[] = {"860MB", "64MB", "16MB", "4MB", "64KB", "4KB"};
	printf("\n== 2. VirtualQueryEx の重さ (子 A の番地を親から問う。最後の行は子の中で VirtualQuery) ==\n");
	for (int i = 0; i < 6; i++) {
		uint64_t n = sizes[i], np = n / PG;
		char *at = AT(10 + i);
		printf(" -- %s のビュー (placeholder を置き換え、PAGE_EXECUTE_READ)\n", names[i]);
		if (n >= K64) {
			ph_make(a, at, n);
		} else {
			ph_make(a, at, K64);
			ph_split(a, at, n);
		}
		if (mv(secRX, a, at, 0, n, PAGE_EXECUTE_READ) != at) {
			printf("  置けない err=%lu\n", GetLastError());
			continue;
		}
		vq_set(A, at, n, "触れ 0%");
		if (i == 0) {
			/* B が自分のビューで全部に触れる (区画のページは RAM にあり、A には PTE が無い) */
			ph_make(B->proc, AT(1), FILESZ);
			mv(secRX, B->proc, AT(1), 0, FILESZ, PAGE_EXECUTE_READ);
			double c1 = ktouch(B, AT(1) + 37 * PG, FILESZ - 64 * PG, NPAGES / 100);
			double c2 = ktouch(B, AT(1), FILESZ, NPAGES);
			printf("  子 B の初めての読み: 1%% を散らして 1 ページ %.2f µs (ファイルが冷たければディスク)、残りを順に 1 ページ %.2f µs\n", c1, c2);
			vq_set(A, at, n, "触れ 0% (B は全部に触れた)");
		}
		static const int pct[] = {1, 50, 100};
		for (int j = 0; j < 3; j++) {
			if (np < 100 && pct[j] < 100)
				continue;
			double c = ktouch(A, at, n, np * pct[j] / 100);
			snprintf(l, sizeof l, "A が %d%% に触れた後", pct[j]);
			ws_count(a, at, np, np > 20000 ? 7 : 1, l);
			printf("      (A の読み 1 ページ %.2f µs)\n", c);
			snprintf(l, sizeof l, "触れ %d%%", pct[j]);
			vq_set(A, at, n, l);
		}
		if (n >= 64 * MB) {
			DWORD old;
			VirtualProtectEx(a, at + 64 * PG, PG, PAGE_READONLY, &old);
			vq_report("触れ 100%、64 ページ目を PAGE_READONLY にした後 頭", a, at);
			vq_report("同 真ん中", a, at + (n / 2 & ~(PG - 1)));
			VirtualProtectEx(a, at + 64 * PG, PG, PAGE_EXECUTE_READ, &old);
		}
		uint64_t t0 = __rdtsc();
		uv(a, at);
		printf("  外す (触れ 100%%): %.1f µs\n", us(__rdtsc() - t0));
		ph_free(a, at);
		if (n < K64)
			ph_free(a, at + n);
	}
	uv(B->proc, AT(1));
	ph_free(B->proc, AT(1));

	printf(" -- ふつうのビュー 860 MB (placeholder なし)\n");
	pMV3(secRX, a, AT(14), 0, FILESZ, 0, PAGE_EXECUTE_READ, NULL, 0);
	vq_set(A, AT(14), FILESZ, "触れ 0%");
	ktouch(A, AT(14), FILESZ, NPAGES);
	vq_set(A, AT(14), FILESZ, "触れ 100%");
	pUV2(a, AT(14), 0);

	printf(" -- placeholder 860 MB (置き換えていない)\n");
	ph_make(a, AT(15), FILESZ);
	vq_set(A, AT(15), FILESZ, "placeholder");
	ph_free(a, AT(15));

	printf(" -- ページファイルの区画の 64MB のビュー (比べ)\n");
	ph_make(a, AT(16), 64 * MB);
	mv(pfsec, a, AT(16), 0, 64 * MB, PAGE_READWRITE);
	vq_set(A, AT(16), 64 * MB, "触れ 0%");
	ktouch(A, AT(16), 64 * MB, 64 * MB / PG);
	vq_set(A, AT(16), 64 * MB, "触れ 100%");
	uv(a, AT(16));
	ph_free(a, AT(16));

	printf(" -- 別の形: MEM_IMAGE の範囲の表 (32 項目) を二分探索\n");
	{
		uint64_t tab[64];
		for (int i = 0; i < 64; i++)
			tab[i] = 0x7ff000000000ull + (uint64_t)i * 0x1000000;
		volatile uint64_t q = 0x7ff000000000ull + 17 * 0x1000000 + 5;
		uint64_t t0 = __rdtsc(), hits = 0;
		for (int k = 0; k < 1000000; k++) {
			int lo = 0, hi = 32;
			uint64_t x = q;
			while (lo < hi) {
				int mid = (lo + hi) / 2;
				if (tab[2 * mid + 1] <= x)
					lo = mid + 1;
				else
					hi = mid;
			}
			hits += lo < 32 && tab[2 * lo] <= x;
		}
		printf("  1 回 %.1f ns (当たり %llu)\n", us(__rdtsc() - t0) * 1000 / 1e6, (unsigned long long)hits);
	}
}

/* ---- 2b. 触れ方 (密度、まとまり) と VirtualQueryEx。__TEXT と同じ 13.3 万ページのビューの頭を問う ---- */

static void part2b(struct kid *A)
{
	HANDLE a = A->proc;
	const uint64_t n = 520 * MB, np = n / PG;
	char l[160], *at = AT(40);
	printf("\n== 2b. 触れ方と VirtualQueryEx (520 MB = %llu ページのビュー、頭を問う) ==\n", (unsigned long long)np);
	printf(" -- 等間隔に触れる (入れ子。前の段の触れたページを含む)\n");
	ph_make(a, at, n);
	mv(secRX, a, at, 0, n, PAGE_EXECUTE_READ);
	vq_report("触れ 0%", a, at);
	static const int strides[] = {1024, 512, 256, 128, 64, 32, 16, 8, 4, 2, 1};
	for (int i = 0; i < 11; i++) {
		ktouch(A, at, n, np / strides[i]);
		snprintf(l, sizeof l, "%d ページに 1 つ (%.2f%%)", strides[i], 100.0 / strides[i]);
		vq_report(l, a, at);
	}
	uv(a, at);
	printf(" -- 10%% の触れ方 (それぞれ新しいビュー)\n");
	for (int kind = 0; kind < 4; kind++) {
		mv(secRX, a, at, 0, n, PAGE_EXECUTE_READ);
		const char *what;
		if (kind == 0) {
			ktouch(A, at, n / 10, n / 10 / PG);
			what = "頭の 10% を続けて";
		} else if (kind == 1) {
			ktouch(A, at + (n - n / 10) / PG * PG, n / 10, n / 10 / PG);
			what = "終わりの 10% を続けて";
		} else if (kind == 2) {
			ktouch(A, at + n / 2 / PG * PG, n / 10, n / 10 / PG);
			what = "真ん中の 10% を続けて";
		} else {
			ktouch(A, at, n, np / 10);
			what = "10 ページに 1 つ";
		}
		ws_count(a, at, np, 1, what);
		snprintf(l, sizeof l, "%s、頭を問う", what);
		vq_report(l, a, at);
		if (kind == 0) {
			snprintf(l, sizeof l, "%s、11%% の所を問う", what);
			vq_report(l, a, at + (n / 100 * 11) / PG * PG);
		}
		uv(a, at);
	}
	ph_free(a, at);
}

/* ---- 3. 置く・外すの重さ、コミット ---- */

static void part3(struct kid *A)
{
	HANDLE a = A->proc;
	static struct samp s1, s2, s3;
	uint64_t t0;
	printf("\n== 3. 置く・外すの重さ ==\n");

	s1.n = s2.n = 0;
	for (int k = 0; k < 30; k++) {
		t0 = __rdtsc();
		ph_make(a, AT(20), FILESZ);
		sadd(&s1, __rdtsc() - t0);
		t0 = __rdtsc();
		ph_free(a, AT(20));
		sadd(&s2, __rdtsc() - t0);
	}
	spr("placeholder 860 MB を作る", &s1);
	spr("placeholder 860 MB を消す", &s2);

	ph_make(a, AT(20), FILESZ);
	s1.n = s2.n = 0;
	for (int k = 0; k < 30; k++) {
		t0 = __rdtsc();
		mv(secRX, a, AT(20), 0, FILESZ, PAGE_EXECUTE_READ);
		sadd(&s1, __rdtsc() - t0);
		t0 = __rdtsc();
		uv(a, AT(20));
		sadd(&s2, __rdtsc() - t0);
	}
	spr("860 MB 1 つを placeholder に置く (触れ 0%)", &s1);
	spr("860 MB 1 つを外す (触れ 0%)", &s2);

	s1.n = s2.n = 0;
	for (int k = 0; k < 30; k++) {
		t0 = __rdtsc();
		pMV3(secRX, a, AT(21), 0, FILESZ, 0, PAGE_EXECUTE_READ, NULL, 0);
		sadd(&s1, __rdtsc() - t0);
		t0 = __rdtsc();
		pUV2(a, AT(21), 0);
		sadd(&s2, __rdtsc() - t0);
	}
	spr("860 MB 1 つをふつうに置く (placeholder なし)", &s1);
	spr("同 外す", &s2);

	/* 64MB の塊 14 個 */
	s1.n = s2.n = s3.n = 0;
	for (int k = 0; k < 30; k++) {
		t0 = __rdtsc();
		for (uint64_t o = 0; o + 64 * MB < FILESZ; o += 64 * MB)
			ph_split(a, AT(20) + o, 64 * MB);
		sadd(&s3, __rdtsc() - t0);
		t0 = __rdtsc();
		for (uint64_t o = 0; o < FILESZ; o += 64 * MB) {
			uint64_t n = FILESZ - o < 64 * MB ? FILESZ - o : 64 * MB;
			mv(secRX, a, AT(20) + o, o, n, PAGE_EXECUTE_READ);
		}
		sadd(&s1, __rdtsc() - t0);
		t0 = __rdtsc();
		for (uint64_t o = 0; o < FILESZ; o += 64 * MB)
			uv(a, AT(20) + o);
		sadd(&s2, __rdtsc() - t0);
		ph_coalesce(a, AT(20), FILESZ);
	}
	spr("placeholder を 64MB の塊 14 個に切る (14 個の合計)", &s3);
	spr("64MB の塊 14 個を置く (合計、触れ 0%)", &s1);
	spr("64MB の塊 14 個を外す (合計、触れ 0%)", &s2);
	BENCH("860MB の placeholder: 2 個を 1 つにまとめ、64MB を切る (1 回ずつ)", ph_coalesce(a, AT(20), FILESZ); ph_split(a, AT(20), 64 * MB));
	ph_coalesce(a, AT(20), FILESZ);
	ph_free(a, AT(20));

	/* 4KB のビュー 1024 個 */
	{
		char *at = AT(22);
		ph_make(a, at, 4 * MB);
		s1.n = s2.n = s3.n = 0;
		for (int i = 0; i < 1023; i++) {
			t0 = __rdtsc();
			ph_split(a, at + i * PG, PG);
			sadd(&s3, __rdtsc() - t0);
		}
		for (int i = 0; i < 1024; i++) {
			t0 = __rdtsc();
			mv(secRX, a, at + i * PG, i * PG, PG, PAGE_EXECUTE_READ);
			sadd(&s1, __rdtsc() - t0);
		}
		check("4KB のビュー 1024 個の中身", chk(a, at + 777 * PG, 777 * PG));
		vq_report("4KB のビュー 1024 個の真ん中を VirtualQueryEx", a, at + 512 * PG);
		for (int i = 0; i < 1024; i++) {
			t0 = __rdtsc();
			uv(a, at + i * PG);
			sadd(&s2, __rdtsc() - t0);
		}
		spr("4MB の placeholder から 4KB を切る (1 回)", &s3);
		spr("ファイルの 4KB のビューを置く (1 回)", &s1);
		spr("ファイルの 4KB のビューを外す (1 回)", &s2);
		t0 = __rdtsc();
		int ok = ph_coalesce(a, at, 4 * MB);
		printf("  4KB の placeholder 1024 個を 1 つにまとめる: %.1f µs (%s)\n", us(__rdtsc() - t0), ok ? "OK" : "失敗");
		ph_free(a, at);
	}

	/* 触れた後に外す */
	printf(" -- 触れた後に外す\n");
	ph_make(a, AT(23), FILESZ);
	s1.n = s2.n = s3.n = 0;
	for (int k = 0; k < 5; k++) {
		mv(secRX, a, AT(23), 0, FILESZ, PAGE_EXECUTE_READ);
		double c = ktouch(A, AT(23), FILESZ, NPAGES);
		sadd(&s3, (uint64_t)(c * tsc_per_us));
		if (k == 0)
			mem_report("860 MB に全部触れた後", A);
		t0 = __rdtsc();
		uv(a, AT(23));
		sadd(&s2, __rdtsc() - t0);
	}
	spr("A の読み 1 ページ (区画のページは RAM にある)", &s3);
	spr("860 MB 1 つを外す (触れ 100%)", &s2);
	mem_report("外した後", A);
	s2.n = 0;
	for (int k = 0; k < 5; k++) {
		for (uint64_t o = 0; o + 64 * MB < FILESZ; o += 64 * MB)
			ph_split(a, AT(23) + o, 64 * MB);
		for (uint64_t o = 0; o < FILESZ; o += 64 * MB) {
			uint64_t n = FILESZ - o < 64 * MB ? FILESZ - o : 64 * MB;
			mv(secRX, a, AT(23) + o, o, n, PAGE_EXECUTE_READ);
		}
		ktouch(A, AT(23), FILESZ, NPAGES);
		t0 = __rdtsc();
		for (uint64_t o = 0; o < FILESZ; o += 64 * MB)
			uv(a, AT(23) + o);
		sadd(&s2, __rdtsc() - t0);
		ph_coalesce(a, AT(23), FILESZ);
	}
	spr("64MB の塊 14 個を外す (触れ 100%、合計)", &s2);
	ph_free(a, AT(23));

	/* 塊の大きさごとに、860 MB を置く (切る + 置く) と外す (触れ 0%) の合計 */
	printf(" -- 塊の大きさごとに 860 MB を置く・外す (触れ 0%%、合計)\n");
	{
		static const uint64_t cz[] = {4 * MB, 16 * MB, 64 * MB};
		static const char *czn[] = {"4MB", "16MB", "64MB"};
		for (int i = 0; i < 3; i++) {
			char *at = AT(26);
			ph_make(a, at, FILESZ);
			s1.n = s2.n = 0;
			for (int k = 0; k < 10; k++) {
				t0 = __rdtsc();
				for (uint64_t o = 0; o < FILESZ; o += cz[i]) {
					uint64_t n = FILESZ - o < cz[i] ? FILESZ - o : cz[i];
					if (n < FILESZ - o)
						ph_split(a, at + o, n);
					mv(secRX, a, at + o, o, n, PAGE_EXECUTE_READ);
				}
				sadd(&s1, __rdtsc() - t0);
				t0 = __rdtsc();
				for (uint64_t o = 0; o < FILESZ; o += cz[i])
					uv(a, at + o);
				sadd(&s2, __rdtsc() - t0);
				ph_coalesce(a, at, FILESZ);
			}
			char l[128];
			snprintf(l, sizeof l, "塊 %s (%llu 個): 切って置く", czn[i], (unsigned long long)((FILESZ + cz[i] - 1) / cz[i]));
			spr(l, &s1);
			snprintf(l, sizeof l, "塊 %s: 外す", czn[i]);
			spr(l, &s2);
			ph_free(a, at);
		}
	}

	/* 穴をあける・ふさぐ (塊の大きさごと) */
	printf(" -- 穴 (塊を外し、切り、前後を置き直し、4KB のページファイルのビュー) と、ふさぐ\n");
	static const uint64_t cs[] = {4 * MB, 16 * MB, 64 * MB, FILESZ};
	static const char *cn[] = {"4MB", "16MB", "64MB", "860MB"};
	for (int i = 0; i < 4; i++) {
		for (int touched = 0; touched < 2; touched++) {
			char *cb = AT(24);
			ph_make(a, cb, cs[i]);
			mv(secRX, a, cb, 0, cs[i], PAGE_EXECUTE_READ);
			s1.n = s2.n = 0;
			int bad = 0;
			for (int k = 0; k < (touched ? 8 : 30); k++) {
				if (touched)
					ktouch(A, cb, cs[i], cs[i] / PG);
				t0 = __rdtsc();
				bad |= hole_punch(a, cb, cs[i], 0, cs[i] / 2) != 0;
				sadd(&s1, __rdtsc() - t0);
				t0 = __rdtsc();
				bad |= hole_fill(a, cb, cs[i], 0, cs[i] / 2) != 0;
				sadd(&s2, __rdtsc() - t0);
			}
			char l[128];
			snprintf(l, sizeof l, "塊 %s、触れ %s: 穴をあける%s", cn[i], touched ? "100%" : "0%", bad ? " (失敗あり)" : "");
			spr(l, &s1);
			snprintf(l, sizeof l, "塊 %s、触れ %s: ふさぐ", cn[i], touched ? "100%" : "0%");
			spr(l, &s2);
			uv(a, cb);
			ph_free(a, cb);
		}
	}

	/* コミット */
	printf(" -- コミット (系のコミットはほかの動きも入る)\n");
	mem_report("置く前", A);
	ph_make(a, AT(25), FILESZ);
	mv(secRX, a, AT(25), 0, FILESZ, PAGE_EXECUTE_READ);
	mem_report("860 MB を PAGE_EXECUTE_READ で置いた後", A);
	ktouch(A, AT(25), FILESZ, NPAGES);
	mem_report("全部に触れた後", A);
	uv(a, AT(25));
	mem_report("外した後", A);
	mv(secRX, a, AT(25), 0, FILESZ, PAGE_EXECUTE_WRITECOPY);
	mem_report("860 MB を PAGE_EXECUTE_WRITECOPY で置いた後", A);
	uv(a, AT(25));
	ph_free(a, AT(25));
}

/* ---- 4. ReadProcessMemory / WriteProcessMemory ---- */

static void part4(struct kid *A)
{
	HANDLE a = A->proc;
	uint8_t buf[PG];
	SIZE_T n;
	printf("\n== 4. ReadProcessMemory / WriteProcessMemory ==\n");
	char *s4 = AT(30), *big = AT(31), *pf = AT(32);
	ph_make(a, s4, K64);
	ph_split(a, s4, PG);
	mv(secRX, a, s4, 0, PG, PAGE_EXECUTE_READ);
	ph_make(a, big, FILESZ);
	mv(secRX, a, big, 0, FILESZ, PAGE_EXECUTE_READ);
	ph_make(a, pf, 64 * MB);
	mv(pfsec, a, pf, 0, 64 * MB, PAGE_READWRITE);
	char *mid = big + (FILESZ / 2 & ~(PG - 1));
	BENCH("RPM 3 バイト 4KB のビュー", ReadProcessMemory(a, s4, buf, 3, &n));
	BENCH("RPM 3 バイト 860MB のビューの頭 (触れ 0%)", ReadProcessMemory(a, big + 100 * PG, buf, 3, &n));
	BENCH("RPM 4KB 860MB のビューの頭 (同じページ)", ReadProcessMemory(a, big + 100 * PG, buf, PG, &n));
	ktouch(A, big, FILESZ, NPAGES);
	BENCH("RPM 3 バイト 860MB のビューの真ん中 (触れ 100%)", ReadProcessMemory(a, mid, buf, 3, &n));
	BENCH("RPM 4KB 860MB のビューの真ん中 (触れ 100%)", ReadProcessMemory(a, mid, buf, PG, &n));
	{
		/* 子が触れていないページ (A は全部触れたので、別の新しいビューで) */
		char *b2 = AT(33);
		ph_make(a, b2, FILESZ);
		mv(secRX, a, b2, 0, FILESZ, PAGE_EXECUTE_READ);
		static struct samp s;
		s.n = 0;
		for (int k = 0; k < 2000; k++) {
			uint64_t t0 = __rdtsc();
			ReadProcessMemory(a, b2 + (uint64_t)(k * 97 % NPAGES) * PG, buf, 3, &n);
			sadd(&s, __rdtsc() - t0);
		}
		spr("RPM 3 バイト 860MB のビューの、子が触れていないページ (毎回別)", &s);
		uv(a, b2);
		ph_free(a, b2);
	}
	BENCH("WPM 8 バイト 860MB の RX のビューの真ん中 (触れ 100%、失敗する)", WriteProcessMemory(a, mid, buf, 8, &n));
	BENCH("WPM 8 バイト 860MB の RX のビューの終わりの 4KB (失敗する)", WriteProcessMemory(a, big + FILESZ - PG, buf, 8, &n));
	BENCH("WPM 8 バイト 4KB の RX のビュー (失敗する)", WriteProcessMemory(a, s4, buf, 8, &n));
	BENCH("WPM 8 バイト ページファイルの 64MB の RW のビュー", WriteProcessMemory(a, pf + 100 * PG, buf, 8, &n));
	BENCH("RPM 3 バイト ページファイルの 64MB の RW のビュー", ReadProcessMemory(a, pf + 100 * PG, buf, 3, &n));
	BENCH("比べ: VirtualQueryEx 4KB のビュー", MEMORY_BASIC_INFORMATION m; VirtualQueryEx(a, s4, &m, sizeof m));
	uv(a, s4);
	ph_free(a, s4);
	uv(a, big);
	ph_free(a, big);
	uv(a, pf);
	ph_free(a, pf);
}

int main(int argc, char **argv)
{
	if (argc > 2 && !strcmp(argv[1], "child"))
		return child_main(argv[2]);
	int fresh = 0, density = 0;
	const char *dir = "tmp";
	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "--fresh"))
			fresh = 1;
		else if (!strcmp(argv[i], "--density"))
			density = 1; /* 2b だけ */
		else
			dir = argv[i];
	}
	HMODULE k = GetModuleHandleA("kernelbase.dll");
	pVA2 = (VirtualAlloc2_t)(void *)GetProcAddress(k, "VirtualAlloc2");
	pMV3 = (MapViewOfFile3_t)(void *)GetProcAddress(k, "MapViewOfFile3");
	pUV2 = (UnmapViewOfFile2_t)(void *)GetProcAddress(k, "UnmapViewOfFile2");
	if (!pVA2 || !pMV3 || !pUV2) {
		printf("VirtualAlloc2 / MapViewOfFile3 / UnmapViewOfFile2 がない\n");
		return 2;
	}
	calib();
	printf("E11: TSC %.1f MHz\n", tsc_per_us);
	job = CreateJobObjectA(NULL, NULL);
	JOBOBJECT_EXTENDED_LIMIT_INFORMATION jl = {0};
	jl.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
	SetInformationJobObject(job, JobObjectExtendedLimitInformation, &jl, sizeof jl);

	char path[MAX_PATH];
	CreateDirectoryA(dir, NULL);
	snprintf(path, sizeof path, "%s\\big.bin", dir);
	WIN32_FILE_ATTRIBUTE_DATA fa;
	if (fresh || !GetFileAttributesExA(path, GetFileExInfoStandard, &fa) || ((uint64_t)fa.nFileSizeHigh << 32 | fa.nFileSizeLow) != FILESZ)
		make_file(path);
	else
		printf("  big.bin はある (作り直さない)\n");

	uint64_t t0 = __rdtsc();
	HANDLE hRX = CreateFileA(path, GENERIC_READ | GENERIC_EXECUTE, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
	double t_open = us(__rdtsc() - t0);
	HANDLE hR = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
	t0 = __rdtsc();
	secRX = CreateFileMappingA(hRX, NULL, PAGE_EXECUTE_READ, 0, 0, NULL);
	double t_sec = us(__rdtsc() - t0);
	printf("  開く (GENERIC_READ|GENERIC_EXECUTE) %.1f µs、CreateFileMapping(PAGE_EXECUTE_READ) %.1f µs\n", t_open, t_sec);
	check("GENERIC_EXECUTE で開いたファイルに PAGE_EXECUTE_READ の区画", secRX != NULL);
	secR = CreateFileMappingA(hR, NULL, PAGE_READONLY, 0, 0, NULL);
	check("GENERIC_READ だけで開いたファイルに PAGE_READONLY の区画", secR != NULL);
	HANDLE neg = CreateFileMappingA(hR, NULL, PAGE_EXECUTE_READ, 0, 0, NULL);
	expect_fail("GENERIC_READ だけで開いたファイルに PAGE_EXECUTE_READ の区画", neg != NULL);
	if (neg)
		CloseHandle(neg);
	pfsec = CreateFileMappingA(INVALID_HANDLE_VALUE, NULL, PAGE_EXECUTE_READWRITE, 0, (DWORD)(64 * MB), NULL);
	check("ページファイルの区画 64MB", pfsec != NULL);
	if (!secRX || !secR || !pfsec)
		return 1;

	struct kid A = spawn(), B = spawn();
	Sleep(200);
	if (density) {
		part2b(&A);
	} else {
		part1(&A, &B);
		part2(&A, &B);
		part2b(&A);
		part3(&A);
		part4(&A);
	}

	kcall(&A, OP_EXIT);
	kcall(&B, OP_EXIT);
	CloseHandle(job);
	CloseHandle(secRX);
	CloseHandle(secR);
	CloseHandle(pfsec);
	CloseHandle(hRX);
	CloseHandle(hR);
	printf("\n失敗 %d\n", fails);
	return fails ? 1 : 0;
}
