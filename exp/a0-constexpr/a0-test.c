/* A0: a0.dylib を窓の番地 (0x0F8000000000) に kload で置き、大域の初期値が本物の形になっているかを見る */
#include <stdint.h>
#include <stdio.h>
#include "../../src/ydkd-xnu/kload.h"

static void *resolve(const char *name, void *ctx) { (void)name; (void)ctx; return NULL; }

int main(int argc, char **argv)
{
	struct kload_image img;
	char err[512];
	if (kload_open_at(argv[1], (void *)0x0F8000000000ull, resolve, NULL, &img, err, sizeof err) < 0) {
		printf("読み込めない: %s\n", err);
		return 1;
	}
	typedef uint64_t(__attribute__((sysv_abi)) * fn)(void);
	uint64_t t = ((fn)kload_sym(&img, "_a0_target"))();
	uint64_t gi = ((fn)kload_sym(&img, "_a0_get_int"))();
	uint64_t gp = ((fn)kload_sym(&img, "_a0_get_pair"))();
	uint64_t pt = ((fn)kload_sym(&img, "_a0_get_ptr"))();
	uint64_t real = 0xFFFFF00000000000ull;
	printf("target %#llx g_int %#llx g_pair.a %#llx g_ptr %#llx\n", (unsigned long long)t, (unsigned long long)gi,
	       (unsigned long long)gp, (unsigned long long)pt);
	int ok = gi == t + 4 + real && gp == t + real && pt == t + 4;
	printf("%s\n", ok ? "OK: 整数は本物の形、ポインタは窓の形" : "NG");
	return ok ? 0 : 1;
}
