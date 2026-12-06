/*
 * 実験 E1: ほかのプロセスの placeholder に、共有セクションの一部を 16KB / 4KB 単位で置けるか。
 *
 * yadokari-xnu の pmap は「物理メモリ」を 1 つのページファイル裏付けのセクションとして持ち、pmap_enter を
 * MapViewOfFile3(セクション, ydkproc, 番地, ページの位置, …, MEM_REPLACE_PLACEHOLDER) で行う案になっている。
 * これが成り立つには、offset が 64KB 境界でなくても置けなければならない。ここではそれと、置く・外すの速さ、
 * VirtualProtectEx で読み取り専用にできるか (COW の書き込みの検出) を確かめる。
 *
 * 子のプロセスは自分自身を "child" で起動したもの (起動したら眠るだけ)。中身は ReadProcessMemory で読んで確かめる。
 * ビルド: x86_64-w64-mingw32-gcc -O2 -o e1.exe e1.c
 */
#include <windows.h>
#include <stdio.h>
#include <string.h>

#define SEC_SIZE (4u << 20)
#define RES_SIZE (1u << 20)

typedef PVOID(WINAPI *VirtualAlloc2_t)(HANDLE, PVOID, SIZE_T, ULONG, ULONG, void *, ULONG);
typedef PVOID(WINAPI *MapViewOfFile3_t)(HANDLE, HANDLE, PVOID, ULONG64, SIZE_T, ULONG, ULONG, void *, ULONG);
typedef BOOL(WINAPI *UnmapViewOfFile2_t)(HANDLE, PVOID, ULONG);
static VirtualAlloc2_t pVA2;
static MapViewOfFile3_t pMV3;
static UnmapViewOfFile2_t pUV2;

static HANDLE sec, child;
static unsigned char *phys; /* 自分のプロセスに置いた「物理メモリ」全体 */
static int fails;

static void check(const char *what, int ok)
{
	printf("%-62s %s\n", what, ok ? "OK" : "NG");
	if (!ok)
		fails++;
}

/* 子の番地 at から n バイトを読み、物理メモリの off からの中身と比べる */
static int same(void *at, size_t off, size_t n)
{
	static unsigned char buf[1 << 16];
	SIZE_T got = 0;
	if (!ReadProcessMemory(child, at, buf, n, &got) || got != n)
		return 0;
	return memcmp(buf, phys + off, n) == 0;
}

/* placeholder の先頭の n バイトを切り分ける */
static int split(char *at, size_t n)
{
	return VirtualFreeEx(child, at, n, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER) != 0;
}

/* 子の番地 at に、物理メモリの off から n バイトを置く。失敗したら GetLastError を出す */
static void *map_at(char *at, ULONG64 off, size_t n, ULONG prot)
{
	void *p = pMV3(sec, child, at, off, n, MEM_REPLACE_PLACEHOLDER, prot, NULL, 0);
	if (!p)
		printf("    MapViewOfFile3(at=%p off=%#llx n=%#zx) 失敗 err=%lu\n", (void *)at, (unsigned long long)off, n,
		       GetLastError());
	return p;
}

int main(int argc, char **argv)
{
	if (argc > 1 && !strcmp(argv[1], "child")) {
		Sleep(60000);
		return 0;
	}
	HMODULE k = GetModuleHandleA("kernelbase.dll");
	pVA2 = (VirtualAlloc2_t)(void *)GetProcAddress(k, "VirtualAlloc2");
	pMV3 = (MapViewOfFile3_t)(void *)GetProcAddress(k, "MapViewOfFile3");
	pUV2 = (UnmapViewOfFile2_t)(void *)GetProcAddress(k, "UnmapViewOfFile2");
	if (!pVA2 || !pMV3 || !pUV2) {
		printf("VirtualAlloc2 / MapViewOfFile3 / UnmapViewOfFile2 がない\n");
		return 2;
	}

	char self[MAX_PATH], cmd[MAX_PATH + 16];
	GetModuleFileNameA(NULL, self, sizeof self);
	snprintf(cmd, sizeof cmd, "\"%s\" child", self);
	STARTUPINFOA si = {sizeof si};
	PROCESS_INFORMATION pi;
	if (!CreateProcessA(NULL, cmd, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi)) {
		printf("子を起動できない err=%lu\n", GetLastError());
		return 2;
	}
	child = pi.hProcess;
	Sleep(200); /* 子が起動し終わるのを待つ (DLL の読み込みと競らないように) */

	sec = CreateFileMappingA(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE | SEC_COMMIT, 0, SEC_SIZE, NULL);
	phys = MapViewOfFile(sec, FILE_MAP_ALL_ACCESS, 0, 0, SEC_SIZE);
	check("セクションを作り、自分のプロセスに全体を置く", sec && phys);
	for (size_t i = 0; i < SEC_SIZE; i += 4096)
		memset(phys + i, (int)(i / 4096) & 0xff, 4096); /* 4KB ごとに違う値 */

	char *base = pVA2(child, NULL, RES_SIZE, MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS, NULL, 0);
	check("子に 1MB の placeholder を予約する (VirtualAlloc2)", base != NULL);
	if (!base)
		goto out;
	printf("    予約 %p\n", (void *)base);

	/* 1. 16KB の placeholder に、offset 16KB (64KB 境界でない) の 16KB を置く */
	check("先頭 16KB を切り分ける", split(base, 0x4000));
	void *v = map_at(base, 0x4000, 0x4000, PAGE_READWRITE);
	check("offset 0x4000 の 16KB を置く (64KB 境界でない offset)", v == base);
	if (v)
		check("  中身が物理メモリの 0x4000〜と同じ", same(base, 0x4000, 0x4000));

	/* 2. 4KB の placeholder に、offset 0x3000 の 4KB を置く */
	char *b2 = base + 0x4000;
	check("次の 4KB を切り分ける", split(b2, 0x1000));
	v = map_at(b2, 0x3000, 0x1000, PAGE_READWRITE);
	check("offset 0x3000 の 4KB を置く", v == b2);
	if (v)
		check("  中身が物理メモリの 0x3000〜と同じ", same(b2, 0x3000, 0x1000));

	/* 3. 64KB 境界の offset (比べるため) */
	char *b3 = base + 0x10000;
	check("0x10000 から 16KB を切り分ける (前の残りも切る)", split(base + 0x5000, 0xb000) && split(b3, 0x4000));
	v = map_at(b3, 0x20000, 0x4000, PAGE_READWRITE);
	check("offset 0x20000 (64KB 境界) の 16KB を置く", v == b3);

	/* 4. 同じ物理ページを 2 か所に置き、片方への書き込みがもう片方から見える (共有) */
	char *b4 = base + 0x14000;
	check("0x14000 から 16KB を切り分ける", split(b4, 0x4000));
	v = map_at(b4, 0x4000, 0x4000, PAGE_READWRITE);
	check("物理 0x4000 をもう 1 か所に置く", v == b4);
	if (v) {
		unsigned char x = 0x5a;
		WriteProcessMemory(child, base + 0x10, &x, 1, NULL);
		check("  片方への書き込みが、もう片方と物理メモリから見える", phys[0x4010] == 0x5a && same(b4, 0x4000, 0x4000));
	}

	/* 5. 読み取り専用にする (COW の書き込みを例外で知るため) */
	DWORD old;
	check("VirtualProtectEx で 16KB のビューを PAGE_READONLY にする", VirtualProtectEx(child, base, 0x4000, PAGE_READONLY, &old));
	MEMORY_BASIC_INFORMATION mbi;
	check("  VirtualQueryEx で PAGE_READONLY と見える",
	      VirtualQueryEx(child, base, &mbi, sizeof mbi) && mbi.Protect == PAGE_READONLY && mbi.Type == MEM_MAPPED);
	check("VirtualProtectEx で 4KB の範囲だけを PAGE_NOACCESS にする (16KB のビューの一部)",
	      VirtualProtectEx(child, base + 0x1000, 0x1000, PAGE_NOACCESS, &old));
	check("  ビューの残りは PAGE_READONLY のまま",
	      VirtualQueryEx(child, base, &mbi, sizeof mbi) && mbi.Protect == PAGE_READONLY && mbi.RegionSize == 0x1000);

	/* 6. 外して placeholder に戻し、別のページを置き直す */
	check("UnmapViewOfFile2(MEM_PRESERVE_PLACEHOLDER) で外す", pUV2(child, base, MEM_PRESERVE_PLACEHOLDER));
	v = map_at(base, 0x8000, 0x4000, PAGE_READWRITE);
	check("同じ番地に offset 0x8000 を置き直す", v == base);
	if (v)
		check("  中身が物理メモリの 0x8000〜と同じ", same(base, 0x8000, 0x4000));

	/* 7. 速さ: 16KB を置いて外すのを繰り返す */
	{
		char *b7 = base + 0x40000;
		split(base + 0x18000, 0x28000);
		split(b7, 0x4000);
		const int N = 20000;
		LARGE_INTEGER f, t0, t1;
		QueryPerformanceFrequency(&f);
		QueryPerformanceCounter(&t0);
		int ok = 1;
		for (int i = 0; i < N && ok; i++) {
			ULONG64 off = (ULONG64)(i % 256) * 0x4000;
			ok = map_at(b7, off, 0x4000, PAGE_READWRITE) == b7 && pUV2(child, b7, MEM_PRESERVE_PLACEHOLDER);
		}
		QueryPerformanceCounter(&t1);
		double us = (double)(t1.QuadPart - t0.QuadPart) * 1e6 / f.QuadPart / N;
		check("ほかのプロセスへ 16KB を置いて外す x20000", ok);
		printf("    1 回 (置く + 外す) %.2f us\n", us);

		/* 比べるため: 自分のプロセスの中で同じこと */
		char *lb = pVA2(GetCurrentProcess(), NULL, 0x10000, MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS, NULL, 0);
		VirtualFree(lb, 0x4000, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER);
		QueryPerformanceCounter(&t0);
		ok = 1;
		for (int i = 0; i < N && ok; i++) {
			ULONG64 off = (ULONG64)(i % 256) * 0x4000;
			ok = pMV3(sec, GetCurrentProcess(), lb, off, 0x4000, MEM_REPLACE_PLACEHOLDER, PAGE_READWRITE, NULL, 0) == lb &&
			     pUV2(GetCurrentProcess(), lb, MEM_PRESERVE_PLACEHOLDER);
		}
		QueryPerformanceCounter(&t1);
		us = (double)(t1.QuadPart - t0.QuadPart) * 1e6 / f.QuadPart / N;
		check("自分のプロセスで 16KB を置いて外す x20000", ok);
		printf("    1 回 (置く + 外す) %.2f us\n", us);
	}

	/* 8. 16KB のビューを 1000 個並べる (VAD の数が増えても置けるか) */
	{
		char *big = pVA2(child, NULL, 1000 * 0x4000, MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS, NULL, 0);
		int ok = big != NULL;
		LARGE_INTEGER f, t0, t1;
		QueryPerformanceFrequency(&f);
		QueryPerformanceCounter(&t0);
		for (int i = 0; i < 1000 && ok; i++) {
			char *at = big + (size_t)i * 0x4000;
			if (i < 999)
				ok = split(at, 0x4000);
			ok = ok && map_at(at, (ULONG64)(i % 256) * 0x4000, 0x4000, PAGE_READWRITE) == at;
		}
		QueryPerformanceCounter(&t1);
		check("16KB のビューを 1000 個並べる", ok);
		printf("    1 個あたり (切り分け + 置く) %.2f us\n",
		       (double)(t1.QuadPart - t0.QuadPart) * 1e6 / f.QuadPart / 1000);
	}

	/* 9. 実行できるビュー: PAGE_EXECUTE_READWRITE のセクションの一部を、子に PAGE_EXECUTE_READ で置いて実行する。
	 *    書き換えは ydkd 側の physmap に書き、子の命令キャッシュは FlushInstructionCache で揃える */
	{
		HANDLE xs = CreateFileMappingA(INVALID_HANDLE_VALUE, NULL, PAGE_EXECUTE_READWRITE | SEC_COMMIT, 0, 0x10000, NULL);
		unsigned char *xp = xs ? MapViewOfFile(xs, FILE_MAP_WRITE, 0, 0, 0x10000) : NULL;
		check("PAGE_EXECUTE_READWRITE のセクションを作り、自分には読み書きで置く", xs && xp);
		char *xb = pVA2(child, NULL, 0x10000, MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS, NULL, 0);
		VirtualFreeEx(child, xb, 0x4000, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER);
		static const unsigned char code[] = {0xb8, 0x2a, 0, 0, 0, 0xc3}; /* mov $42,%eax; ret */
		if (xp)
			memcpy(xp + 0x4000, code, sizeof code);
		void *xv = xs ? pMV3(xs, child, xb, 0x4000, 0x4000, MEM_REPLACE_PLACEHOLDER, PAGE_EXECUTE_READ, NULL, 0) : NULL;
		check("子に offset 0x4000 の 16KB を PAGE_EXECUTE_READ で置く", xv == xb);
		DWORD code_out = 0;
		if (xv) {
			HANDLE t = CreateRemoteThread(child, NULL, 0, (LPTHREAD_START_ROUTINE)(void *)xb, NULL, 0, NULL);
			WaitForSingleObject(t, 5000);
			GetExitCodeThread(t, &code_out);
			CloseHandle(t);
			check("  子のスレッドがそこを実行して 42 を返す", code_out == 42);
			/* ydkd 側で書き換える (mov の即値を 7 に) と、子の次の実行に表れる */
			xp[0x4001] = 7;
			FlushInstructionCache(child, xb, 16);
			t = CreateRemoteThread(child, NULL, 0, (LPTHREAD_START_ROUTINE)(void *)xb, NULL, 0, NULL);
			WaitForSingleObject(t, 5000);
			GetExitCodeThread(t, &code_out);
			CloseHandle(t);
			check("  ydkd 側の physmap の書き換えが、子の実行に表れる (7 を返す)", code_out == 7);
		}
	}

out:
	TerminateProcess(child, 0);
	printf("%s (NG %d)\n", fails ? "失敗あり" : "すべて OK", fails);
	return fails ? 1 : 0;
}
