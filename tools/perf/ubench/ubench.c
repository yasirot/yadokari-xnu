/*
 * SPDX-License-Identifier: MIT
 *
 * 基本の操作 (syscall、スレッドとプロセスを作る、ページフォルト、Mach のメッセージなど) の 1 回の時間を測る。
 * 本物の Mac (Mac mini 2018、macOS 15) と、yadokari-xnu のゲスト (同じ macOS 15 の共有キャッシュ) で同じバイナリを
 * 走らせて比べる (internal/design/perf-2.md、tools/perf/ubench/README.txt)。
 *   ubench [名前の前方一致...]     結果は「ubench: 名前 回数 1 回の µs」
 *   ubench --child                 何もせずに終わる (spawn と exec の相手)
 */
#include <dlfcn.h>
#include <fcntl.h>
#include <mach-o/dyld.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <pthread.h>
#include <sched.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;
static char self_path[1024];
static double ns_per_tick;

static uint64_t now(void)
{
	return mach_absolute_time();
}

static double us(uint64_t ticks, long n)
{
	return (double)ticks * ns_per_tick / 1000.0 / (double)n;
}

static void report(const char *name, long n, uint64_t ticks)
{
	printf("ubench: %-22s %8ld %12.3f\n", name, n, us(ticks, n));
	fflush(stdout);
}

static void die(const char *what)
{
	perror(what);
	exit(2);
}

/* --- 測るもの --- */

static void b_getppid(long n)
{
	uint64_t t = now();
	for (long i = 0; i < n; i++)
		(void)getppid();
	report("getppid", n, now() - t);
}

static void b_gettimeofday(long n)
{
	struct timeval tv;
	uint64_t t = now();
	for (long i = 0; i < n; i++)
		gettimeofday(&tv, NULL);
	report("gettimeofday", n, now() - t);
}

static void b_sched_yield(long n)
{
	uint64_t t = now();
	for (long i = 0; i < n; i++)
		sched_yield();
	report("sched_yield", n, now() - t);
}

static void b_mach_port(long n)
{
	uint64_t t = now();
	for (long i = 0; i < n; i++) {
		mach_port_t p;
		if (mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &p) != KERN_SUCCESS)
			die("mach_port_allocate");
		mach_port_mod_refs(mach_task_self(), p, MACH_PORT_RIGHT_RECEIVE, -1);
	}
	report("mach_port_alloc_free", n, now() - t);
}

static void *thr_nop(void *a)
{
	return a;
}

static void b_pthread(long n)
{
	uint64_t t = now();
	for (long i = 0; i < n; i++) {
		pthread_t th;
		if (pthread_create(&th, NULL, thr_nop, NULL) != 0)
			die("pthread_create");
		pthread_join(th, NULL);
	}
	report("pthread_create_join", n, now() - t);
}

static void b_fork(long n)
{
	uint64_t t = now();
	for (long i = 0; i < n; i++) {
		pid_t p = fork();
		if (p < 0)
			die("fork");
		if (p == 0)
			_exit(0);
		int st;
		waitpid(p, &st, 0);
	}
	report("fork_exit_wait", n, now() - t);
}

static void b_fork_exec(long n)
{
	char *argv[] = {self_path, "--child", NULL};
	uint64_t t = now();
	for (long i = 0; i < n; i++) {
		pid_t p = fork();
		if (p < 0)
			die("fork");
		if (p == 0) {
			execve(self_path, argv, environ);
			_exit(127);
		}
		int st;
		waitpid(p, &st, 0);
		if (!WIFEXITED(st) || WEXITSTATUS(st) != 0)
			die("child");
	}
	report("fork_exec_wait", n, now() - t);
}

static void b_spawn(long n)
{
	char *argv[] = {self_path, "--child", NULL};
	uint64_t t = now();
	for (long i = 0; i < n; i++) {
		pid_t p;
		if (posix_spawn(&p, self_path, NULL, NULL, argv, environ) != 0)
			die("posix_spawn");
		int st;
		waitpid(p, &st, 0);
		if (!WIFEXITED(st) || WEXITSTATUS(st) != 0)
			die("child");
	}
	report("posix_spawn_wait", n, now() - t);
}

#define MAP_PAGES 1024

static void b_mmap_anon(long n)
{
	size_t len = (size_t)MAP_PAGES * 4096;
	uint64_t tm = 0, tt = 0, tu = 0;
	for (long i = 0; i < n; i++) {
		uint64_t t0 = now();
		volatile char *p = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
		if (p == MAP_FAILED)
			die("mmap");
		uint64_t t1 = now();
		for (size_t o = 0; o < len; o += 4096)
			p[o] = 1;
		uint64_t t2 = now();
		munmap((void *)p, len);
		uint64_t t3 = now();
		tm += t1 - t0;
		tt += t2 - t1;
		tu += t3 - t2;
	}
	report("mmap_anon_4MB", n, tm);
	report("fault_anon_write/page", n * MAP_PAGES, tt);
	report("munmap_4MB_touched", n, tu);
}

static void b_mmap_file(long n)
{
	int fd = open(self_path, O_RDONLY);
	struct stat st;
	if (fd < 0 || fstat(fd, &st) < 0)
		die("open self");
	size_t len = (size_t)st.st_size & ~(size_t)4095;
	if (len == 0)
		die("small file");
	uint64_t tt = 0;
	long pages = 0;
	volatile char sink = 0;
	for (long i = 0; i < n; i++) {
		volatile char *p = mmap(NULL, len, PROT_READ, MAP_PRIVATE, fd, 0);
		if (p == MAP_FAILED)
			die("mmap file");
		uint64_t t0 = now();
		for (size_t o = 0; o < len; o += 4096)
			sink += p[o];
		tt += now() - t0;
		pages += (long)(len / 4096);
		munmap((void *)p, len);
	}
	close(fd);
	(void)sink;
	report("fault_file_read/page", pages, tt);
}

static void b_open_read_close(long n)
{
	char buf[4096];
	uint64_t t = now();
	for (long i = 0; i < n; i++) {
		int fd = open(self_path, O_RDONLY);
		if (fd < 0)
			die("open");
		if (read(fd, buf, sizeof buf) <= 0)
			die("read");
		close(fd);
	}
	report("open_read4k_close", n, now() - t);
}

static void b_stat(long n)
{
	struct stat st;
	uint64_t t = now();
	for (long i = 0; i < n; i++)
		if (stat(self_path, &st) < 0)
			die("stat");
	report("stat", n, now() - t);
}

/* 2 つのスレッドの間の往復 (pipe と Mach のメッセージ) */
static int pfd_a[2], pfd_b[2];
static long pp_n;

static void *pipe_echo(void *a)
{
	char c;
	for (long i = 0; i < pp_n; i++) {
		if (read(pfd_a[0], &c, 1) != 1 || write(pfd_b[1], &c, 1) != 1)
			break;
	}
	return a;
}

static void b_pipe_pingpong(long n)
{
	if (pipe(pfd_a) || pipe(pfd_b))
		die("pipe");
	pp_n = n;
	pthread_t th;
	pthread_create(&th, NULL, pipe_echo, NULL);
	char c = 'x';
	uint64_t t = now();
	for (long i = 0; i < n; i++) {
		if (write(pfd_a[1], &c, 1) != 1 || read(pfd_b[0], &c, 1) != 1)
			die("pingpong");
	}
	uint64_t d = now() - t;
	pthread_join(th, NULL);
	close(pfd_a[0]);
	close(pfd_a[1]);
	close(pfd_b[0]);
	close(pfd_b[1]);
	report("pipe_pingpong_thread", n, d);
}

static mach_port_t mp_server;

struct msg {
	mach_msg_header_t h;
	int body;
};
struct rmsg {
	mach_msg_header_t h;
	int body;
	mach_msg_trailer_t tr;
};

static void *mach_server(void *a)
{
	struct rmsg in;
	for (;;) {
		memset(&in, 0, sizeof in);
		if (mach_msg(&in.h, MACH_RCV_MSG, 0, sizeof in, mp_server, MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL) !=
		    MACH_MSG_SUCCESS)
			break;
		if (in.body < 0)
			break;
		struct msg out;
		memset(&out, 0, sizeof out);
		out.h.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_MOVE_SEND_ONCE, 0);
		out.h.msgh_size = sizeof out;
		out.h.msgh_remote_port = in.h.msgh_remote_port;
		out.body = in.body;
		mach_msg(&out.h, MACH_SEND_MSG, sizeof out, 0, MACH_PORT_NULL, MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);
	}
	return a;
}

static void b_mach_msg(long n)
{
	mach_port_t reply;
	if (mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &mp_server) ||
	    mach_port_insert_right(mach_task_self(), mp_server, mp_server, MACH_MSG_TYPE_MAKE_SEND) ||
	    mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &reply))
		die("mach ports");
	pthread_t th;
	pthread_create(&th, NULL, mach_server, NULL);
	uint64_t t = now();
	for (long i = 0; i <= n; i++) {
		struct rmsg m;
		memset(&m, 0, sizeof m);
		m.h.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, MACH_MSG_TYPE_MAKE_SEND_ONCE);
		m.h.msgh_size = sizeof(struct msg);
		m.h.msgh_remote_port = mp_server;
		m.h.msgh_local_port = reply;
		m.body = i == n ? -1 : (int)i;
		mach_msg_option_t opt = i == n ? MACH_SEND_MSG : (MACH_SEND_MSG | MACH_RCV_MSG);
		if (mach_msg(&m.h, opt, sizeof(struct msg), sizeof m, reply, MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL) !=
		    MACH_MSG_SUCCESS)
			die("mach_msg");
	}
	uint64_t d = now() - t;
	pthread_join(th, NULL);
	report("mach_msg_rpc_thread", n, d);
}

static void b_dlopen(long n)
{
	/* 共有キャッシュの中で、ubench がまだ読み込んでいない dylib (2 回目からは数を増やすだけ) */
	uint64_t t0 = now();
	void *h = dlopen("/usr/lib/libz.1.dylib", RTLD_NOW);
	uint64_t t1 = now();
	if (!h)
		die("dlopen");
	report("dlopen_first_libz", 1, t1 - t0);
	uint64_t t = now();
	for (long i = 0; i < n; i++) {
		void *g = dlopen("/usr/lib/libz.1.dylib", RTLD_NOW);
		dlclose(g);
	}
	report("dlopen_dlclose_again", n, now() - t);
	dlclose(h);
}

static const struct {
	const char *name;
	void (*fn)(long);
	long n;
} benches[] = {
	{"getppid", b_getppid, 200000},
	{"gettimeofday", b_gettimeofday, 200000},
	{"sched_yield", b_sched_yield, 50000},
	{"mach_port", b_mach_port, 50000},
	{"stat", b_stat, 20000},
	{"open_read_close", b_open_read_close, 20000},
	{"pipe_pingpong", b_pipe_pingpong, 20000},
	{"mach_msg", b_mach_msg, 20000},
	{"mmap_anon", b_mmap_anon, 50},
	{"mmap_file", b_mmap_file, 200},
	{"pthread", b_pthread, 2000},
	{"fork", b_fork, 200},
	{"fork_exec", b_fork_exec, 100},
	{"spawn", b_spawn, 100},
	{"dlopen", b_dlopen, 2000},
};

int main(int argc, char **argv)
{
	if (argc > 1 && !strcmp(argv[1], "--child"))
		return 0;
	uint32_t sz = sizeof self_path;
	if (_NSGetExecutablePath(self_path, &sz) != 0)
		die("_NSGetExecutablePath");
	mach_timebase_info_data_t tb;
	mach_timebase_info(&tb);
	ns_per_tick = (double)tb.numer / (double)tb.denom;
	printf("ubench: start %s pid %d\n", self_path, getpid());
	for (size_t i = 0; i < sizeof benches / sizeof benches[0]; i++) {
		int want = argc <= 1;
		for (int k = 1; k < argc; k++)
			want |= !strncmp(benches[i].name, argv[k], strlen(argv[k]));
		if (want)
			benches[i].fn(benches[i].n);
	}
	printf("ubench: done\n");
	return 0;
}
