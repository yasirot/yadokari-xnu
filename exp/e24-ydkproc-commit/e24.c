/*
 * 実験 E24: 動いている ydkproc の私的なコミット (PrivateUsage) の内訳を、外から数える。止めない、書かない。
 *
 *   gcc -O2 -Wall -o e24.exe e24.c -lpsapi && e24.exe [ydkproc.exe のパスの一部] [出力.tsv]
 *
 * VirtualQueryEx で番地を端から見て、コミットを食うもの (私的なコミット、書くと写しになるビューと image) を分ける:
 * - JIT の予約 (0x7e0000000000 から。src/a64/jit.c の a64_jit_init): コード 1 GB、帳簿 1 GB、消えない帳簿 64 MB、ブロックの一覧と入口の表
 * - スタック (PAGE_GUARD を含む割り当て)、ヒープ (PEB の一覧)、そのほかの割り当ては大きさごとに集める
 * 残り = PrivateUsage - 数えた分。Windows はページの表も私的なコミットに数えるので、置いたものの覆う 2 MB の数 (= 末端のページの表の数) も出す
 */
#include <windows.h>
#include <psapi.h>
#include <tlhelp32.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define KB 1024.0
#define JIT_AT 0x7e0000000000ull
#define GB (1ull << 30)
#define MB (1ull << 20)
#define JIT_META (JIT_AT + GB)
#define JIT_PERM (JIT_AT + 2 * GB)
#define JIT_BLKS (JIT_PERM + 64 * MB)
#define JIT_ENTS (JIT_BLKS + 32 * MB) /* BLK_MAX (4M) * 8 */
#define JIT_END (JIT_ENTS + 32 * MB)

enum { C_CODE, C_META, C_PERM, C_BLKS, C_ENTS, C_STACK, C_HEAP, C_OTHER, C_WCVIEW, C_IMAGE, C_N };
static const char *const cname[C_N] = {"JIT コード", "JIT 帳簿", "JIT 消えない帳簿", "JIT ブロックの一覧", "JIT 入口の表", "スタック", "ヒープ",
				       "そのほかの私的な割り当て", "写しになるビュー", "image の書ける所"};

struct row {
	DWORD pid;
	int threads, regions, views;
	uint64_t priv, c[C_N], pt, pd, ws;
	uint32_t npt_view, npt_priv;
};

/* そのほかの割り当て: 大きさごと */
static struct bucket {
	uint64_t size;
	uint32_t prot, n, procs;
	DWORD last;
	uint64_t at;
} bk[4096];
static int nbk;
static void bucket_add(uint64_t size, uint32_t prot, DWORD pid, uint64_t at)
{
	int i = 0;
	for (; i < nbk && !(bk[i].size == size && bk[i].prot == prot); i++)
		;
	if (i == nbk) {
		if (nbk == 4096)
			return;
		bk[nbk++] = (struct bucket){.size = size, .prot = prot, .at = at};
	}
	bk[i].n++;
	if (bk[i].last != pid) {
		bk[i].last = pid;
		bk[i].procs++;
	}
}

/* スタック 1 本ごとのコミットの分布 (16 KB 刻み) */
static uint32_t stk_h[20], stk_n;

/* 末端のページの表を、番地の帯 (64 GB ごと) と、その 2 MB を初めに覆ったものの種類で数える */
static struct zone {
	uint64_t z;
	uint32_t n, full;
	int view;
} zn[512];
static int nzn;
static void zone_add(uint64_t at, int view, int full)
{
	int i = 0;
	for (; i < nzn && !(zn[i].z == at >> 36 && zn[i].view == view); i++)
		;
	if (i == nzn) {
		if (nzn == 512)
			return;
		zn[nzn++] = (struct zone){.z = at >> 36, .view = view};
	}
	zn[i].n++;
	zn[i].full += full;
}
static int cmp_zn(const void *a, const void *b)
{
	return (int)((const struct zone *)b)->n - (int)((const struct zone *)a)->n;
}

typedef LONG(WINAPI *NtQIP_t)(HANDLE, int, void *, ULONG, ULONG *);
static int heaps_of(HANDLE h, uint64_t *out, int max)
{
	static NtQIP_t q;
	if (!q)
		q = (NtQIP_t)(void *)GetProcAddress(GetModuleHandleA("ntdll.dll"), "NtQueryInformationProcess");
	struct {
		void *a;
		uint64_t peb;
		void *r[4];
	} b;
	ULONG l;
	uint32_t n = 0;
	uint64_t list = 0;
	SIZE_T g;
	if (q(h, 0, &b, sizeof b, &l) < 0 || !ReadProcessMemory(h, (void *)(uintptr_t)(b.peb + 0xe8), &n, 4, &g) ||
	    !ReadProcessMemory(h, (void *)(uintptr_t)(b.peb + 0xf0), &list, 8, &g))
		return 0;
	if (n > (uint32_t)max)
		n = (uint32_t)max;
	return ReadProcessMemory(h, (void *)(uintptr_t)list, out, n * 8, &g) ? (int)n : 0;
}

static int chargeable(const MEMORY_BASIC_INFORMATION *m)
{
	const DWORD p = m->Protect & 0xff;
	if (m->State != MEM_COMMIT)
		return 0;
	if (m->Type == MEM_PRIVATE)
		return 1;
	/* 書くと写しになる所は、触る前からコミットに数えられる */
	return p == PAGE_WRITECOPY || p == PAGE_EXECUTE_WRITECOPY || (m->Type == MEM_IMAGE && (p == PAGE_READWRITE || p == PAGE_EXECUTE_READWRITE));
}

static int scan(DWORD pid, struct row *r)
{
	HANDLE h = OpenProcess(PROCESS_QUERY_INFORMATION | PROCESS_VM_READ, FALSE, pid);
	if (!h)
		return -1;
	memset(r, 0, sizeof *r);
	r->pid = pid;
	PROCESS_MEMORY_COUNTERS_EX pm = {.cb = sizeof pm};
	GetProcessMemoryInfo(h, (PROCESS_MEMORY_COUNTERS *)&pm, sizeof pm);
	r->priv = pm.PrivateUsage;
	r->ws = pm.WorkingSetSize;
	uint64_t heap[64];
	int nh = heaps_of(h, heap, 64);
	uint64_t a = 0, base = ~0ull, sum = 0, last2m = ~0ull, last1g = ~0ull;
	int guard = 0;
	uint32_t prot = 0;
	MEMORY_BASIC_INFORMATION m;
	for (;; a = (uint64_t)(uintptr_t)m.BaseAddress + m.RegionSize) {
		int ok = VirtualQueryEx(h, (void *)(uintptr_t)a, &m, sizeof m) == sizeof m;
		uint64_t ab = ok && m.State != MEM_FREE ? (uint64_t)(uintptr_t)m.AllocationBase : ~1ull;
		if (ab != base) { /* 前の割り当ての締め */
			if (sum) {
				int k = C_OTHER;
				if (guard) {
					k = C_STACK;
					stk_h[sum >> 14 > 19 ? 19 : sum >> 14]++;
					stk_n++;
				}
				for (int i = 0; i < nh; i++)
					if (heap[i] == base)
						k = C_HEAP;
				r->c[k] += sum;
				if (k == C_OTHER)
					bucket_add(sum, prot, pid, base);
			}
			base = ab;
			sum = 0;
			guard = 0;
			prot = 0;
		}
		if (!ok)
			break;
		if (m.State == MEM_FREE)
			continue;
		r->regions++;
		const uint64_t lo = (uint64_t)(uintptr_t)m.BaseAddress, hi = lo + m.RegionSize;
		if (m.State == MEM_COMMIT) {
			r->views += m.Type == MEM_MAPPED;
			/* 末端のページの表 (2 MB ごと) と、その上 (1 GB ごと) */
			for (uint64_t u = lo >> 21; u <= (hi - 1) >> 21; u++)
				if (u != last2m) {
					last2m = u;
					r->pt++;
					zone_add(u << 21, m.Type != MEM_PRIVATE, hi - lo >= 2 * MB);
					if (m.Type == MEM_PRIVATE)
						r->npt_priv++;
					else
						r->npt_view++;
					if (u >> 9 != last1g) {
						last1g = u >> 9;
						r->pd++;
					}
				}
		}
		if (m.Protect & PAGE_GUARD)
			guard = 1;
		if (!chargeable(&m))
			continue;
		if (m.Type == MEM_IMAGE)
			r->c[C_IMAGE] += m.RegionSize;
		else if (m.Type == MEM_MAPPED)
			r->c[C_WCVIEW] += m.RegionSize;
		else if (lo >= JIT_AT && lo < JIT_END)
			r->c[lo < JIT_META ? C_CODE : lo < JIT_PERM ? C_META : lo < JIT_BLKS ? C_PERM : lo < JIT_ENTS ? C_BLKS : C_ENTS] += m.RegionSize;
		else {
			sum += m.RegionSize;
			prot = m.Protect & 0xff;
		}
	}
	CloseHandle(h);
	return 0;
}

static int cmp_row(const void *a, const void *b)
{
	const struct row *x = a, *y = b;
	return x->priv < y->priv ? 1 : x->priv > y->priv ? -1 : 0;
}
static int cmp_bk(const void *a, const void *b)
{
	const struct bucket *x = a, *y = b;
	const uint64_t p = x->size * x->n, q = y->size * y->n;
	return p < q ? 1 : p > q ? -1 : 0;
}

int main(int argc, char **argv)
{
	SetConsoleOutputCP(CP_UTF8);
	const char *want = argc > 1 ? argv[1] : "ydkproc.exe";
	static struct row rows[4096];
	int n = 0;
	HANDLE s = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
	PROCESSENTRY32 e = {.dwSize = sizeof e};
	DWORD t0 = GetTickCount();
	for (BOOL ok = Process32First(s, &e); ok && n < 4096; ok = Process32Next(s, &e)) {
		if (_stricmp(e.szExeFile, "ydkproc.exe"))
			continue;
		char path[MAX_PATH] = "";
		DWORD l = sizeof path;
		HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, e.th32ProcessID);
		if (h) {
			QueryFullProcessImageNameA(h, 0, path, &l);
			CloseHandle(h);
		}
		if (!strstr(path, want) || scan(e.th32ProcessID, &rows[n]))
			continue;
		rows[n++].threads = (int)e.cntThreads;
	}
	CloseHandle(s);
	if (!n) {
		printf("ydkproc が無い (%s)\n", want);
		return 1;
	}
	struct row t = {0};
	for (int i = 0; i < n; i++) {
		t.priv += rows[i].priv, t.threads += rows[i].threads, t.pt += rows[i].pt, t.pd += rows[i].pd, t.views += rows[i].views;
		t.regions += rows[i].regions, t.npt_view += rows[i].npt_view, t.npt_priv += rows[i].npt_priv;
		for (int k = 0; k < C_N; k++)
			t.c[k] += rows[i].c[k];
	}
	const double N = n;
	uint64_t seen = 0;
	for (int k = 0; k < C_N; k++)
		seen += t.c[k];
	printf("ydkproc %d 個、スレッド 平均 %.1f、置いた区画 平均 %.0f (ビュー %.0f)、調べた時間 %lu ms\n", n, t.threads / N, t.regions / N, t.views / N,
	       GetTickCount() - t0);
	printf("私的なコミット 合計 %.0f MB、1 つ 平均 %.0f KB\n", t.priv / 1048576.0, t.priv / KB / N);
	for (int k = 0; k < C_N; k++)
		printf("  %8.0f KB  %5.1f %%  %s\n", t.c[k] / KB / N, 100.0 * t.c[k] / t.priv, cname[k]);
	printf("  %8.0f KB  %5.1f %%  番地の無い分 (ページの表など)\n", ((double)t.priv - seen) / KB / N, 100.0 * ((double)t.priv - seen) / t.priv);
	printf("    置いたものの覆う 2 MB: 平均 %.0f 個 = ページの表 %.0f KB (ビュー %.0f、私的 %.0f 個)、1 GB: %.0f 個\n", t.pt / N, 4 * t.pt / N, t.npt_view / N,
	       t.npt_priv / N, t.pd / N);
	qsort(bk, (size_t)nbk, sizeof *bk, cmp_bk);
	printf("そのほかの私的な割り当て (合計の多い順。大きさ、1 プロセスあたりの KB、個数、あるプロセスの数、保護、例の番地)\n");
	for (int i = 0; i < nbk && i < 16; i++)
		printf("  %8.0f KB  %7.0f KB  %6u  %5u  %#x  %#llx\n", bk[i].size / KB, bk[i].size * (double)bk[i].n / KB / N, bk[i].n, bk[i].procs, bk[i].prot,
		       (unsigned long long)bk[i].at);
	qsort(zn, (size_t)nzn, sizeof *zn, cmp_zn);
	printf("ページの表 (1 プロセスあたりの数、帯の頭、そのうち 2 MB 以上続いたもの):\n");
	for (int i = 0; i < nzn && i < 10; i++)
		printf("  %6.1f  %#14llx  %s  %5.1f\n", zn[i].n / N, (unsigned long long)zn[i].z << 36, zn[i].view ? "ビュー" : "私的  ", zn[i].full / N);
	printf("スタック %u 本 (1 プロセス %.1f 本)。1 本のコミットの分布 (KB 以上: 本数):", stk_n, stk_n / N);
	for (int i = 0; i < 20; i++)
		if (stk_h[i])
			printf("  %d: %u", i * 16, stk_h[i]);
	printf("\n");
	qsort(rows, (size_t)n, sizeof *rows, cmp_row);
	printf("1 つの大きさ: 最大 %.0f、上から 10 %% %.0f、中央 %.0f、下から 10 %% %.0f KB\n", rows[0].priv / KB, rows[n / 10].priv / KB, rows[n / 2].priv / KB,
	       rows[n * 9 / 10].priv / KB);
	FILE *f = argc > 2 ? fopen(argv[2], "w") : NULL;
	if (f) {
		fprintf(f, "pid\tthreads\tpriv\tws\tcode\tmeta\tperm\tblks\tents\tstack\theap\tother\twcview\timage\tpt2m\tviews\n");
		for (int i = 0; i < n; i++) {
			fprintf(f, "%lu\t%d\t%.0f\t%.0f", rows[i].pid, rows[i].threads, rows[i].priv / KB, rows[i].ws / KB);
			for (int k = 0; k < C_N; k++)
				fprintf(f, "\t%.0f", rows[i].c[k] / KB);
			fprintf(f, "\t%llu\t%d\n", (unsigned long long)rows[i].pt, rows[i].views);
		}
		fclose(f);
	}
	return 0;
}
