/*
 * SPDX-License-Identifier: MIT
 *
 * arm64 のデバッガーの試験 (2026-12-25)。debugserver と同じ呼び出しで、自分の写しを止めた形で起動し、走る前に BRK を書き、例外で受け、1 命令進め、
 * 走っている (変換済みの) 所にも BRK を書く。先に変換した物 (dyld、共有キャッシュ) の中の BRK も踏むか
 *   A64_DYN=tdbg A64_DYN_CFLAGS='-isysroot <MacOSX.sdk>' bash tests/a64/build-dyn.sh、dyn.ps1 -Ok '*' -Cmds '/apple/tdbg; echo rc-tdbg-$?'
 */
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <mach/exception_types.h>
#include <mach/thread_status.h>
#include <spawn.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;
extern const struct mach_header_64 _mh_execute_header;
#define NI __attribute__((noinline))
volatile uint64_t g_n, g_sum;
NI uint64_t work(uint64_t x) /* 走る前に BRK を置く */
{
	__asm__ volatile("" ::: "memory");
	return x * 3 + 1;
}
NI uint64_t warm(uint64_t x) /* 何度も走って変換された後に BRK を置く */
{
	__asm__ volatile("" ::: "memory");
	return x ^ 0x55;
}
static int child(void)
{
	for (;;) {
		g_sum += work(g_n);
		for (int i = 0; i < 2000; i++)
			g_sum += warm((uint64_t)i);
		g_sum += (uint64_t)atoi("42");
		g_n++;
		usleep(500);
	}
}

#pragma pack(push, 4) /* MIG の並び */
struct exc_req {
	mach_msg_header_t h;
	mach_msg_body_t b;
	mach_msg_port_descriptor_t thread, task;
	NDR_record_t ndr;
	exception_type_t exc;
	mach_msg_type_number_t n;
	int64_t code[2];
	char pad[512];
};
struct exc_rep {
	mach_msg_header_t h;
	NDR_record_t ndr;
	kern_return_t rc;
};
#pragma pack(pop)
static mach_port_t task, eport;
static struct exc_req rq;
static int bad;
#define CHECK(c, ...) do { if (!(c)) { bad++; printf("NG "); } else printf("ok "); printf(__VA_ARGS__); printf("\n"); fflush(stdout); } while (0)

static int wait_exc(int ms)
{
	memset(&rq, 0, sizeof rq);
	kern_return_t k = mach_msg(&rq.h, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof rq, eport, (mach_msg_timeout_t)ms, MACH_PORT_NULL);
	return k == KERN_SUCCESS && rq.h.msgh_id == 2405;
}
static void reply(void)
{
	struct exc_rep r = {0};
	r.h.msgh_bits = MACH_MSGH_BITS(MACH_MSGH_BITS_REMOTE(rq.h.msgh_bits), 0);
	r.h.msgh_size = sizeof r;
	r.h.msgh_remote_port = rq.h.msgh_remote_port;
	r.h.msgh_id = rq.h.msgh_id + 100;
	r.ndr = rq.ndr;
	r.rc = KERN_SUCCESS;
	mach_msg(&r.h, MACH_SEND_MSG, sizeof r, 0, MACH_PORT_NULL, 0, MACH_PORT_NULL);
}
static uint32_t rd(uint64_t at)
{
	uint32_t w = 0;
	mach_vm_size_t n = 0;
	mach_vm_read_overwrite(task, at, 4, (mach_vm_address_t)&w, &n);
	return w;
}
/* debugserver の読み方 (mach_vm_read。答えはこちらに新しく置かれる) */
static uint32_t rd_ool(uint64_t at, uint32_t *n)
{
	vm_offset_t d = 0;
	mach_msg_type_number_t c = 0;
	kern_return_t k = mach_vm_read(task, at, 4, &d, &c);
	uint32_t w = 0;
	*n = k ? 0 : c;
	if (!k) {
		memcpy(&w, (const void *)d, 4);
		mach_vm_deallocate(mach_task_self(), d, c);
	}
	return w;
}
static uint64_t rd8(uint64_t at)
{
	uint64_t w = 0;
	mach_vm_size_t n = 0;
	mach_vm_read_overwrite(task, at, 8, (mach_vm_address_t)&w, &n);
	return w;
}
static int wr(uint64_t at, uint32_t w)
{
	kern_return_t a = mach_vm_protect(task, at & ~0xfffull, 0x1000, FALSE, VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY);
	kern_return_t b = mach_vm_write(task, at, (vm_offset_t)&w, 4);
	/* debugserver は、これが失敗すると書けなかったと見なす (x86_64 の XNU ではいつも失敗する。パッチ 0069) */
	vm_machine_attribute_val_t v = MATTR_VAL_CACHE_FLUSH;
	kern_return_t f = vm_machine_attribute(task, (vm_address_t)at, 4, MATTR_CACHE, &v);
	kern_return_t c = mach_vm_protect(task, at & ~0xfffull, 0x1000, FALSE, VM_PROT_READ | VM_PROT_EXECUTE);
	if (a || b || c || f)
		printf("  書けない %#llx: %d %d %d、キャッシュの掃除 %d\n", at, a, b, c, f);
	return !(a || b || c || f) && rd(at) == w;
}
static arm_thread_state64_t regs(thread_t t)
{
	arm_thread_state64_t s = {0};
	mach_msg_type_number_t n = ARM_THREAD_STATE64_COUNT;
	kern_return_t k = thread_get_state(t, ARM_THREAD_STATE64, (thread_state_t)&s, &n);
	if (k)
		printf("  thread_get_state %d\n", k);
	return s;
}
static int step(thread_t t, int on)
{
	arm_debug_state64_t d;
	mach_msg_type_number_t n = ARM_DEBUG_STATE64_COUNT;
	kern_return_t k = thread_get_state(t, ARM_DEBUG_STATE64, (thread_state_t)&d, &n);
	if (k)
		return printf("  ARM_DEBUG_STATE64 を読めない %d\n", k), 0;
	d.__mdscr_el1 = on ? d.__mdscr_el1 | 1 : d.__mdscr_el1 & ~1ull;
	k = thread_set_state(t, ARM_DEBUG_STATE64, (thread_state_t)&d, ARM_DEBUG_STATE64_COUNT);
	if (k)
		printf("  ARM_DEBUG_STATE64 を書けない %d\n", k);
	return !k;
}
#define BRK 0xd4200000u
/* BRK で止まっている所から: 元に戻し、1 命令進め、BRK を置き直して続ける (debugserver と同じ順)。続けた後の pc を返す */
static uint64_t step_over(uint64_t at, uint32_t orig, int keep)
{
	const thread_t t = rq.thread.name;
	wr(at, orig);
	step(t, 1);
	reply();
	if (!wait_exc(3000))
		return 0;
	const uint64_t pc = regs(rq.thread.name).__pc;
	if (rq.code[0] != 1 || rq.code[1] != 0)
		printf("  1 命令の後の番号 %lld %#llx\n", rq.code[0], rq.code[1]);
	step(rq.thread.name, 0);
	if (keep)
		wr(at, BRK);
	return pc;
}
static int hit(uint64_t at, const char *what)
{
	const int got = wait_exc(3000);
	const uint64_t pc = got ? regs(rq.thread.name).__pc : 0;
	CHECK(got && pc == at && rq.exc == EXC_BREAKPOINT && rq.code[0] == 1 && (uint64_t)rq.code[1] == at, "%s: 例外 %d 種類 %d 番号 %lld %#llx pc %#llx (望み %#llx)", what, got, rq.exc, rq.code[0], rq.code[1], pc, at);
	return got;
}
int main(int argc, char **argv)
{
	if (argc > 1)
		return child();
	posix_spawnattr_t at;
	posix_spawnattr_init(&at);
	posix_spawnattr_setflags(&at, POSIX_SPAWN_START_SUSPENDED);
	pid_t pid = 0;
	char *av[] = {argv[0], "child", NULL};
	int e = posix_spawn(&pid, argv[0], NULL, &at, av, environ);
	kern_return_t k = task_for_pid(mach_task_self(), pid, &task);
	CHECK(!e && !k, "止めた形で起動 %d、task_for_pid %d", e, k);
	if (e || k)
		return 1;
	mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &eport);
	mach_port_insert_right(mach_task_self(), eport, eport, MACH_MSG_TYPE_MAKE_SEND);
	k = task_set_exception_ports(task, EXC_MASK_BREAKPOINT, eport, EXCEPTION_DEFAULT | MACH_EXCEPTION_CODES, THREAD_STATE_NONE);
	CHECK(!k, "例外のポート %d", k);
	thread_act_array_t th;
	mach_msg_type_number_t nth = 0;
	task_threads(task, &th, &nth);
	arm_thread_state64_t s = regs(th[0]);
	const uint64_t mh = rd8(s.__sp), slide = mh - (uint64_t)&_mh_execute_header;
	const uint64_t entry = s.__pc, pwork = (uint64_t)&work + slide, pwarm = (uint64_t)&warm + slide, plib = (uint64_t)&atoi;
	const uint32_t oentry = rd(entry), owork = rd(pwork), owarm = rd(pwarm);
	printf("dyld の入口 %#llx、プログラム %#llx、atoi %#llx\n", entry, mh, plib);
	for (int i = 0; i < 3; i++) { /* 共有キャッシュは、まだ置かれていない */
		const uint64_t a = i == 0 ? entry : i == 1 ? pwork : entry + 0x20000;
		uint32_t c = 0;
		const uint32_t w = rd_ool(a, &c);
		CHECK(c == 4 && w == rd(a) && w, "mach_vm_read %#llx: %u バイト %08x (望み %08x)", a, c, w, rd(a));
	}
	{
		struct task_vm_info vi;
		mach_msg_type_number_t c = TASK_VM_INFO_COUNT;
		k = task_info(task, TASK_VM_INFO, (task_info_t)&vi, &c);
		printf("task_info のページの大きさ %d (%d)、自分の vm_page_size %lu\n", vi.page_size, k, (unsigned long)vm_page_size);
	}
	/* 1 命令も走る前に */
	CHECK(wr(entry, BRK) && wr(pwork, BRK), "走る前に BRK を書く");
	kill(pid, SIGCONT);
	if (hit(entry, "dyld の入口 (先に変換した物)")) {
		uint64_t pc = step_over(entry, oentry, 0);
		CHECK(pc == entry + 4, "1 命令進む %#llx → %#llx", entry, pc);
		/* 続けて何千命令か */
		int n = 0, moved = 0, svc = 0;
		step(rq.thread.name, 1);
		for (; n < 3000; n++) {
			const uint64_t was = regs(rq.thread.name).__pc;
			svc += (rd(was) & 0xffe0001f) == 0xd4000001;
			reply();
			if (!wait_exc(3000))
				break;
			moved += regs(rq.thread.name).__pc != was;
		}
		CHECK(n == 3000 && moved > 2990, "続けて %d 命令 (動いた %d、うちシステムコール %d)", n, moved, svc);
		step(rq.thread.name, 0);
		reply();
	}
	for (int i = 0; i < 3; i++) {
		if (!hit(pwork, "まだ走っていない関数"))
			break;
		const uint64_t x0 = regs(rq.thread.name).__x[0];
		CHECK(x0 == (uint64_t)i, "引数 x0 = %llu (望み %d)", x0, i);
		uint64_t pc = step_over(pwork, owork, i < 2);
		CHECK(pc == pwork + 4, "越えて進む %#llx", pc);
		reply();
	}
	usleep(200000);
	uint64_t n0 = rd8((uint64_t)&g_n + slide);
	usleep(200000);
	uint64_t n1 = rd8((uint64_t)&g_n + slide);
	CHECK(n1 > n0 + 5, "外した後は止まらずに走る (%llu → %llu)", n0, n1);
	/* 走っている最中に、変換済みの所へ */
	const uint32_t olib = rd(plib);
	for (int i = 0; i < 2; i++) {
		const uint64_t a = i ? plib : pwarm;
		const uint32_t o = i ? olib : owarm;
		task_suspend(task);
		CHECK(wr(a, BRK), "走っている所に BRK を書く");
		task_resume(task);
		for (int j = 0; j < 2; j++) {
			if (!hit(a, i ? "共有キャッシュの関数 (変換済み)" : "走っていた関数 (変換済み)"))
				break;
			uint64_t pc = step_over(a, o, j < 1);
			CHECK(pc == a + 4, "越えて進む %#llx", pc);
			reply();
		}
	}
	usleep(100000);
	n0 = rd8((uint64_t)&g_n + slide);
	usleep(200000);
	n1 = rd8((uint64_t)&g_n + slide);
	CHECK(n1 > n0 + 5, "終わりも走っている (%llu → %llu)", n0, n1);
	kill(pid, SIGKILL);
	int st = 0;
	waitpid(pid, &st, 0);
	printf("tdbg: 外れ %d\n", bad);
	return bad != 0;
}
