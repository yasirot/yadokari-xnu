// SPDX-License-Identifier: MIT
// 動いている process のコード署名の状態 (csops の CS_OPS_STATUS) を出す。FairPlay の調べ (todo の fairplay) で、
// ゲストと本物の Mac の appstoreagent、fairplayd などを比べるため。
//   csflags <pid>...
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <libproc.h>
#include <sys/types.h>

int csops(pid_t pid, unsigned int ops, void *useraddr, size_t usersize);
#define CS_OPS_STATUS 0

static const struct {
	uint32_t bit;
	const char *name;
} names[] = {
	{0x00000001, "VALID"}, {0x00000002, "ADHOC"}, {0x00000004, "GET_TASK_ALLOW"}, {0x00000008, "INSTALLER"},
	{0x00000010, "FORCED_LV"}, {0x00000020, "INVALID_ALLOWED"}, {0x00000100, "HARD"}, {0x00000200, "KILL"},
	{0x00000400, "CHECK_EXPIRATION"}, {0x00000800, "RESTRICT"}, {0x00001000, "ENFORCEMENT"}, {0x00002000, "REQUIRE_LV"},
	{0x00004000, "ENTITLEMENTS_VALIDATED"}, {0x00008000, "NVRAM_UNRESTRICTED"}, {0x00010000, "RUNTIME"},
	{0x00020000, "LINKER_SIGNED"}, {0x00100000, "EXEC_SET_HARD"}, {0x00200000, "EXEC_SET_KILL"},
	{0x00400000, "EXEC_SET_ENFORCEMENT"}, {0x00800000, "EXEC_INHERIT_SIP"}, {0x01000000, "KILLED"},
	{0x02000000, "NO_UNTRUSTED_HELPERS"}, {0x04000000, "PLATFORM_BINARY"}, {0x08000000, "PLATFORM_PATH"},
	{0x10000000, "DEBUGGED"}, {0x20000000, "SIGNED"}, {0x40000000, "DEV_CODE"}, {0x80000000, "DATAVAULT_CONTROLLER"},
};

int main(int argc, char **argv)
{
	for (int i = 1; i < argc; i++) {
		pid_t pid = (pid_t)atoi(argv[i]);
		char path[PROC_PIDPATHINFO_MAXSIZE] = "";
		proc_pidpath(pid, path, sizeof path);
		uint32_t f = 0;
		if (csops(pid, CS_OPS_STATUS, &f, sizeof f) != 0) {
			printf("%d %s: csops の誤り %s\n", pid, path, strerror(errno));
			continue;
		}
		printf("%d %s: %#010x", pid, path, f);
		for (size_t k = 0; k < sizeof names / sizeof names[0]; k++)
			if (f & names[k].bit)
				printf(" %s", names[k].name);
		printf("\n");
	}
	return 0;
}
