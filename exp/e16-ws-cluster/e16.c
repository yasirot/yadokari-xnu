/*
 * 実験 E16: ファイルのビューで 1 ページだけ触った時、近くのページも作業セットに入る (Valid になる) か。
 * 共有キャッシュの影の「触った量」(QueryWorkingSetEx で数える。internal/todo/handoff-2026-12-04.md の次の手 1) が
 * 4KB / 64KB の粒で多く出ないかを確かめる。
 *
 *   gcc -O2 -Wall -o e16.exe e16.c -lpsapi && e16.exe R:\some\dir
 *
 * 置き場所のフォルダに 64MB の試しのファイルを作る (温かい: ふつうに書いて全部読む。冷えた: FILE_FLAG_NO_BUFFERING で
 * 書いてキャッシュに載せない)。PAGE_EXECUTE_READ の区画にし、(a) 自分のプロセスのビュー、(b) 子のプロセスの番地に
 * MapViewOfFile3 で置いたビュー (ydkproc と同じ形) で、64KB の塊の途中の 1 ページを読み、前後 72 ページの Valid を出す。
 */
#include <windows.h>
#include <psapi.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PG 4096ull
#define FSIZE (64ull << 20)
#define TOUCH 1031ull /* 64KB の塊 64 (ページ 1024〜1039) の 8 枚目 */
#define SPAN 72ull
#define CHILD_VA 0x7e0000000000ull

typedef PVOID(WINAPI *MapViewOfFile3_t)(HANDLE, HANDLE, PVOID, ULONG64, SIZE_T, ULONG, ULONG, void *, ULONG);

static int make_file(const char *path, int cold)
{
	DWORD fl = cold ? FILE_FLAG_NO_BUFFERING | FILE_FLAG_WRITE_THROUGH : FILE_ATTRIBUTE_NORMAL;
	HANDLE f = CreateFileA(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, fl, NULL);
	if (f == INVALID_HANDLE_VALUE) {
		printf("ファイルを作れない %s err=%lu\n", path, GetLastError());
		return -1;
	}
	const DWORD blk = 1u << 20;
	uint8_t *b = VirtualAlloc(NULL, blk, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
	for (uint64_t o = 0; o < FSIZE; o += blk) {
		for (DWORD i = 0; i < blk; i += 8)
			*(uint64_t *)(b + i) = (o + i) * 0x9e3779b97f4a7c15ull;
		DWORD n;
		if (!WriteFile(f, b, blk, &n, NULL) || n != blk) {
			printf("書けない err=%lu\n", GetLastError());
			CloseHandle(f);
			return -1;
		}
	}
	CloseHandle(f);
	if (!cold) {
		/* 全部を読んでキャッシュに載せる */
		f = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
		DWORD n;
		for (uint64_t o = 0; o < FSIZE; o += blk)
			ReadFile(f, b, blk, &n, NULL);
		CloseHandle(f);
	}
	VirtualFree(b, 0, MEM_RELEASE);
	return 0;
}

static void show(HANDLE p, uint64_t base, const char *label)
{
	uint64_t lo = TOUCH - SPAN, n = 2 * SPAN + 1;
	PSAPI_WORKING_SET_EX_INFORMATION w[2 * SPAN + 1];
	for (uint64_t i = 0; i < n; i++)
		w[i].VirtualAddress = (void *)(uintptr_t)(base + (lo + i) * PG);
	if (!QueryWorkingSetEx(p, w, (DWORD)sizeof w)) {
		printf("%s: QueryWorkingSetEx err=%lu\n", label, GetLastError());
		return;
	}
	printf("%-28s Valid のページ (触ったのは %llu):", label, (unsigned long long)TOUCH);
	uint64_t cnt = 0;
	for (uint64_t i = 0; i < n;) {
		if (!(w[i].VirtualAttributes.Flags & 1)) {
			i++;
			continue;
		}
		uint64_t j = i;
		while (j < n && (w[j].VirtualAttributes.Flags & 1))
			j++;
		if (j - i == 1)
			printf(" %llu", (unsigned long long)(lo + i));
		else
			printf(" %llu〜%llu", (unsigned long long)(lo + i), (unsigned long long)(lo + j - 1));
		cnt += j - i;
		i = j;
	}
	printf("  (計 %llu)\n", (unsigned long long)cnt);
}

static HANDLE open_section(const char *path, HANDLE *fh)
{
	*fh = CreateFileA(path, GENERIC_READ | GENERIC_EXECUTE, FILE_SHARE_READ | FILE_SHARE_DELETE, NULL, OPEN_EXISTING,
			  FILE_ATTRIBUTE_NORMAL, NULL);
	if (*fh == INVALID_HANDLE_VALUE)
		return NULL;
	return CreateFileMappingA(*fh, NULL, PAGE_EXECUTE_READ, 0, 0, NULL);
}

static void run_local(const char *path, const char *label)
{
	HANDLE fh, sec = open_section(path, &fh);
	const volatile uint8_t *v = sec ? MapViewOfFile(sec, FILE_MAP_READ | FILE_MAP_EXECUTE, 0, 0, 0) : NULL;
	if (!v) {
		printf("%s: ビューを置けない err=%lu\n", label, GetLastError());
		return;
	}
	(void)v[TOUCH * PG + 100];
	show(GetCurrentProcess(), (uint64_t)(uintptr_t)v, label);
	/* 続けて同じ塊のもう 1 ページ (隣) を触ると */
	(void)v[(TOUCH + 1) * PG];
	char l2[64];
	snprintf(l2, sizeof l2, "%s +隣", label);
	show(GetCurrentProcess(), (uint64_t)(uintptr_t)v, l2);
	UnmapViewOfFile((void *)v);
	CloseHandle(sec);
	CloseHandle(fh);
}

static void run_child(const char *self, const char *path, const char *label)
{
	MapViewOfFile3_t mv3 = (MapViewOfFile3_t)(void *)GetProcAddress(GetModuleHandleA("kernelbase.dll"), "MapViewOfFile3");
	HANDLE fh, sec = open_section(path, &fh);
	SECURITY_ATTRIBUTES sa = {sizeof sa, NULL, TRUE};
	HANDLE ev = CreateEventA(&sa, TRUE, FALSE, NULL);
	char cmd[MAX_PATH * 2];
	snprintf(cmd, sizeof cmd, "\"%s\" --child %llu", self, (unsigned long long)(uintptr_t)ev);
	STARTUPINFOA si = {sizeof si};
	PROCESS_INFORMATION pi;
	if (!sec || !mv3 || !CreateProcessA(NULL, cmd, NULL, NULL, TRUE, CREATE_SUSPENDED, NULL, NULL, &si, &pi)) {
		printf("%s: 子を作れない err=%lu\n", label, GetLastError());
		return;
	}
	void *v = mv3(sec, pi.hProcess, (void *)(uintptr_t)CHILD_VA, 0, FSIZE, 0, PAGE_EXECUTE_READ, NULL, 0);
	if (v != (void *)(uintptr_t)CHILD_VA) {
		printf("%s: 子にビューを置けない err=%lu\n", label, GetLastError());
		TerminateProcess(pi.hProcess, 1);
		return;
	}
	ResumeThread(pi.hThread);
	if (WaitForSingleObject(ev, 10000) != WAIT_OBJECT_0)
		printf("%s: 子が触らない\n", label);
	show(pi.hProcess, CHILD_VA, label);
	TerminateProcess(pi.hProcess, 0);
	WaitForSingleObject(pi.hProcess, 5000);
	CloseHandle(pi.hProcess);
	CloseHandle(pi.hThread);
	CloseHandle(ev);
	CloseHandle(sec);
	CloseHandle(fh);
}

int main(int argc, char **argv)
{
	SetConsoleOutputCP(CP_UTF8);
	if (argc >= 3 && !strcmp(argv[1], "--child")) {
		HANDLE ev = (HANDLE)(uintptr_t)_strtoui64(argv[2], NULL, 10);
		(void)((const volatile uint8_t *)(uintptr_t)CHILD_VA)[TOUCH * PG + 100];
		SetEvent(ev);
		Sleep(INFINITE);
		return 0;
	}
	if (argc < 2) {
		printf("使い方: e16.exe <試しのファイルを置くフォルダ>\n");
		return 1;
	}
	char self[MAX_PATH];
	GetModuleFileNameA(NULL, self, sizeof self);
	char path[MAX_PATH * 2];
	snprintf(path, sizeof path, "%s\\e16-test.dat", argv[1]);
	for (int cold = 1; cold >= 0; cold--) {
		const char *t = cold ? "冷えた" : "温かい";
		char l[64];
		/* 自分のプロセス */
		if (make_file(path, cold) < 0)
			return 1;
		snprintf(l, sizeof l, "%s 自分", t);
		run_local(path, l);
		/* 子のプロセス (ydkproc の形) */
		if (make_file(path, cold) < 0)
			return 1;
		snprintf(l, sizeof l, "%s 子", t);
		run_child(self, path, l);
	}
	DeleteFileA(path);
	return 0;
}
