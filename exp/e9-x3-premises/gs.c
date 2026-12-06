/* E9-2: ユーザーモードで FS / GS の基点を変えられるか (wrfsbase / wrgsbase。CR4.FSGSBASE が無ければ #UD) */
#include <windows.h>
#include <stdio.h>
#include <stdint.h>
static volatile int ud;
static LONG CALLBACK veh(EXCEPTION_POINTERS *ep)
{
	if (ep->ExceptionRecord->ExceptionCode == EXCEPTION_ILLEGAL_INSTRUCTION) {
		ud = 1;
		ep->ContextRecord->Rip += 5; /* f3 48 0f ae d? (wrfsbase/wrgsbase %rax は 5 バイト) */
		return EXCEPTION_CONTINUE_EXECUTION;
	}
	return EXCEPTION_CONTINUE_SEARCH;
}
int main(void)
{
	AddVectoredExceptionHandler(1, veh);
	uint64_t v = 0;
	ud = 0;
	__asm__ volatile("rdfsbase %0" : "=r"(v));
	printf("rdfsbase: %s (%#llx)\n", ud ? "#UD (使えない)" : "使える", (unsigned long long)v);
	ud = 0;
	uint64_t newfs = 0x123456789000ull;
	__asm__ volatile("wrfsbase %0" : : "r"(newfs));
	uint64_t back = 0;
	if (!ud) {
		__asm__ volatile("rdfsbase %0" : "=r"(back));
		Sleep(50); /* スレッドの切り替えをまたぐ */
		uint64_t after = 0;
		__asm__ volatile("rdfsbase %0" : "=r"(after));
		printf("wrfsbase: 使える (書いた %#llx、読んだ %#llx、Sleep の後 %#llx)\n", (unsigned long long)newfs,
		       (unsigned long long)back, (unsigned long long)after);
	} else {
		printf("wrfsbase: #UD (使えない)\n");
	}
	return 0;
}
