/* 案 A の前提の確かめ (A0): 大域の初期値の ptrtoint を「足す定数」付きの定数式に直したものが、ld64.lld と kload の
 * rebase を通って本物の形 (上位 20 ビットが 1) で読めるか */
typedef unsigned long uintptr_t;
char target[16];
uintptr_t g_int = (uintptr_t)&target[4];
void *g_ptr = &target[4];
struct pair {
	uintptr_t a;
	void *b;
} g_pair = {(uintptr_t)target, target};
uintptr_t a0_get_int(void) { return g_int; }
uintptr_t a0_get_pair(void) { return g_pair.a; }
void *a0_get_ptr(void) { return g_ptr; }
void *a0_target(void) { return target; }
