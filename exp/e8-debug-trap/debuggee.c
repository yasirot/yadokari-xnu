/* E8 のデバッグ対象。 debuggee.exe redzone|veh-redzone|bench N|veh-bench N|suspend */
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int rz_test(void *fault_addr);
int depth_test(void *fault_addr, int nq);
void dirty_ymm(void);
void trap_once(void);

static void *fault_page;

static LONG CALLBACK veh(EXCEPTION_POINTERS *ep)
{
	CONTEXT *c = ep->ContextRecord;
	if (ep->ExceptionRecord->ExceptionCode == EXCEPTION_BREAKPOINT) {
		c->Rip += 1;
		return EXCEPTION_CONTINUE_EXECUTION;
	}
	if (ep->ExceptionRecord->ExceptionCode == EXCEPTION_ACCESS_VIOLATION) {
		DWORD old;
		VirtualProtect(fault_page, 4096, PAGE_READWRITE, &old);
		return EXCEPTION_CONTINUE_EXECUTION;
	}
	return EXCEPTION_CONTINUE_SEARCH;
}

static double now_ns(void)
{
	LARGE_INTEGER f, t;
	QueryPerformanceFrequency(&f);
	QueryPerformanceCounter(&t);
	return (double)t.QuadPart * 1e9 / (double)f.QuadPart;
}

int main(int argc, char **argv)
{
	const char *mode = argc > 1 ? argv[1] : "redzone";
	int n = argc > 2 ? atoi(argv[2]) : 100000;
	fault_page = VirtualAlloc(NULL, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_NOACCESS);
	if (!strncmp(mode, "veh-", 4)) {
		AddVectoredExceptionHandler(1, veh);
		mode += 4;
	}
	if (!strcmp(mode, "redzone")) {
		int bad = rz_test(fault_page);
		printf("redzone: 壊れた qword %d / 16\n", bad);
	} else if (!strcmp(mode, "depth") || !strcmp(mode, "depth-ymm")) {
		if (mode[5])
			dirty_ymm();
		int d = depth_test(fault_page, 512);
		printf("depth: rsp の下 %d qword (%d バイト) まで壊れていない (512 qword 中)\n", d, d * 8);
	} else if (!strcmp(mode, "bench")) {
		trap_once();
		double t0 = now_ns();
		for (int i = 0; i < n; i++)
			trap_once();
		double t1 = now_ns();
		printf("bench: %d 回、1 回 %.0f ns\n", n, (t1 - t0) / n);
	} else if (!strcmp(mode, "suspend")) {
		for (int i = 0; i < 5; i++)
			trap_once();
		printf("suspend: 5 回の int3 を通った\n");
	}
	fflush(stdout);
	return 0;
}
