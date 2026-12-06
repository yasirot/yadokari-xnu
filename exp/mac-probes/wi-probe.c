// 本物の Mac で動かす: cc -o t wi-probe.c && ./t (macmini の /Volumes/ext_hdd/yadokari-xnu/wi-probe で 12-05 に動かした。
// 結果は internal/todo/decisions-2026-12-04.md の「hostFS の段 3 と work interval」)
// 権限 (com.apple.private.kernel.work-interval) の無いコマンドから work interval を作り、型と旗ごとに特権で断られるかを見る
// (パッチ 0033 の見立ての確かめ)。syscall を直に呼ぶ (libsystem の包みの決めを挟まない)
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

extern int __work_interval_ctl(uint32_t operation, uint64_t work_interval_id, void *arg, size_t len);

struct create_params {
	uint64_t wicp_id;
	uint32_t wicp_port;
	uint32_t wicp_create_flags;
};

static void try(const char *what, uint32_t flags)
{
	struct create_params p = {0, 0, flags};
	errno = 0;
	int r = __work_interval_ctl(4 /* CREATE2 */, 0, &p, sizeof(p));
	int e = errno;
	printf("%-28s flags 0x%08x: r=%d errno=%d (%s) id=0x%llx flags-out=0x%x\n", what, flags, r, e, r ? strerror(e) : "ok",
	    (unsigned long long)p.wicp_id, p.wicp_create_flags);
	if (r == 0 && p.wicp_id) {
		__work_interval_ctl(2 /* DESTROY */, p.wicp_id, NULL, 0);
	}
}

int main(void)
{
	try("DEFAULT", 0x00000000);
	try("CA_CLIENT (AppKit)", 0x30000000);
	try("CA_CLIENT|JOINABLE", 0x30000001);
	try("COREAUDIO", 0x10000000);
	try("DEFAULT|UNRESTRICTED", 0x00000004);
	try("COREAUDIO|UNRESTRICTED", 0x10000004);
	try("COREMEDIA|UNRESTRICTED", 0x50000004);
	try("CA_RENDER_SERVER", 0x20000000);
	try("CA_CLIENT|UNRESTRICTED", 0x30000004);
	try("DEFAULT|UNRESTRICTED|JOINABLE", 0x00000005);
	try("DEFAULT|UNRESTRICTED|JOIN|GROUP", 0x00000007);
	try("COREAUDIO|UNRESTRICTED|JOIN|GROUP", 0x10000007);
	try("DEFAULT|JOINABLE|GROUP", 0x00000003);
	try("COREAUDIO|JOINABLE|GROUP", 0x10000003);
	return 0;
}