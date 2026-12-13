// SPDX-License-Identifier: MIT
/*
 * wanontest: 無名のメモリの Windows への委譲 (起動の引数 ydk_win_anon=1。src/xnu-arch/user_ydk.c) の中身が壊れないかの確かめ。
 * 本物の Mac でも同じ結果になる (全部 OK) ことを先に見てから、ゲストの小さな環境 (run-guest.ps1 -Bin に ubench の名前で置く) で走らせる。
 *
 *   clang -O2 -Wall -Wextra -arch x86_64 -mmacosx-version-min=11.0 -o wanontest wanontest.c
 *   ./wanontest            全部
 *   ./wanontest ool fork   名前の前方一致で選ぶ
 *
 * 見る道: 書いているスレッドがいる間の fork (吸い上げの間に書いたものが消えないか)、OOL の送り (ポートの記述子の後ろの OOL)、
 * mach_vm_read / copy / write、パイプ、mprotect と一部の munmap、MADV_ZERO、F_NOCACHE の pread、mach_make_memory_entry の共有
 */
#include <errno.h>
#include <fcntl.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

static int fails;

#define FAIL(...)                                                                                                      \
	do {                                                                                                           \
		printf("wanontest: FAIL " __VA_ARGS__);                                                                 \
		printf("\n");                                                                                          \
		fails++;                                                                                               \
	} while (0)

static uint8_t *anon(size_t n)
{
	void *p = mmap(NULL, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
	if (p == MAP_FAILED) {
		perror("mmap");
		exit(2);
	}
	return p;
}

static void fill(uint8_t *p, size_t n, uint32_t seed)
{
	for (size_t i = 0; i < n; i += 8) {
		uint64_t v = ((uint64_t)seed << 32) ^ (i * 0x9e3779b97f4a7c15ull);
		memcpy(p + i, &v, 8);
	}
}

/* 0 なら同じ。違えば最初の違う所 + 1 */
static size_t check(const uint8_t *p, size_t n, uint32_t seed)
{
	for (size_t i = 0; i < n; i += 8) {
		uint64_t v = ((uint64_t)seed << 32) ^ (i * 0x9e3779b97f4a7c15ull), w;
		memcpy(&w, p + i, 8);
		if (v != w)
			return i + 1;
	}
	return 0;
}

/* ---- fork: 書いているスレッドがいる間に fork を繰り返す ---- */
#define FK_THREADS 4
#define FK_SLICE (2u << 20)
static uint8_t *fk_mem;
static volatile int fk_stop;
static uint32_t fk_last[FK_THREADS];

static void *fk_writer(void *arg)
{
	int t = (int)(intptr_t)arg;
	uint8_t *s = fk_mem + (size_t)t * FK_SLICE;
	uint32_t k = 0;
	while (!fk_stop) {
		k++;
		for (size_t o = 0; o < FK_SLICE; o += 4096)
			memcpy(s + o, &k, sizeof k);
	}
	fk_last[t] = k;
	return NULL;
}

static void t_fork(void)
{
	fk_mem = anon((size_t)FK_THREADS * FK_SLICE);
	uint8_t *fixed = anon(1u << 20);
	fill(fixed, 1u << 20, 77);
	pthread_t th[FK_THREADS];
	for (int t = 0; t < FK_THREADS; t++)
		pthread_create(&th[t], NULL, fk_writer, (void *)(intptr_t)t);
	usleep(20000);
	for (int i = 0; i < 20; i++) {
		pid_t c = fork();
		if (c == 0)
			_exit(check(fixed, 1u << 20, 77) ? 1 : 0);
		int st = 0;
		waitpid(c, &st, 0);
		if (!WIFEXITED(st) || WEXITSTATUS(st) != 0)
			FAIL("fork: 子が見た中身が違う (%d 回目、状態 %#x)", i, st);
		usleep(2000);
	}
	fk_stop = 1;
	for (int t = 0; t < FK_THREADS; t++)
		pthread_join(th[t], NULL);
	for (int t = 0; t < FK_THREADS; t++) {
		uint8_t *s = fk_mem + (size_t)t * FK_SLICE;
		for (size_t o = 0; o < FK_SLICE; o += 4096) {
			uint32_t v;
			memcpy(&v, s + o, sizeof v);
			if (v != fk_last[t]) {
				FAIL("fork: スレッド %d のページ %zu が %u (最後に書いたのは %u。書いたものが消えた)", t, o / 4096, v,
				     fk_last[t]);
				break;
			}
		}
	}
	if (check(fixed, 1u << 20, 77))
		FAIL("fork: 親の中身が違う");
	munmap(fk_mem, (size_t)FK_THREADS * FK_SLICE);
	munmap(fixed, 1u << 20);
}

/* ---- ool: ポートの記述子の後ろに OOL を 2 つ (受け手は自分) ---- */
typedef struct {
	mach_msg_header_t h;
	mach_msg_body_t b;
	mach_msg_port_descriptor_t port;
	mach_msg_ool_descriptor_t ool1;
	mach_msg_ool_descriptor_t ool2;
} ool_msg;

typedef struct {
	ool_msg m;
	mach_msg_trailer_t tr;
	uint8_t pad[256];
} ool_rcv;

static void t_ool(void)
{
	size_t n1 = 1u << 20, n2 = 256u << 10;
	uint8_t *a = malloc(n1), *b = anon(n2);
	fill(a, n1, 11);
	fill(b, n2, 12);
	mach_port_t rp = MACH_PORT_NULL, extra = MACH_PORT_NULL;
	mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &rp);
	mach_port_insert_right(mach_task_self(), rp, rp, MACH_MSG_TYPE_MAKE_SEND);
	mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &extra);
	for (int round = 0; round < 3; round++) {
		ool_msg m;
		memset(&m, 0, sizeof m);
		m.h.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0) | MACH_MSGH_BITS_COMPLEX;
		m.h.msgh_size = sizeof m;
		m.h.msgh_remote_port = rp;
		m.h.msgh_id = 1234;
		m.b.msgh_descriptor_count = 3;
		m.port.name = extra;
		m.port.disposition = MACH_MSG_TYPE_MAKE_SEND;
		m.port.type = MACH_MSG_PORT_DESCRIPTOR;
		m.ool1.address = a;
		m.ool1.size = (mach_msg_size_t)n1;
		m.ool1.copy = MACH_MSG_VIRTUAL_COPY;
		m.ool1.type = MACH_MSG_OOL_DESCRIPTOR;
		m.ool2.address = b;
		m.ool2.size = (mach_msg_size_t)n2;
		m.ool2.copy = round == 1 ? MACH_MSG_PHYSICAL_COPY : MACH_MSG_VIRTUAL_COPY;
		m.ool2.type = MACH_MSG_OOL_DESCRIPTOR;
		kern_return_t kr = mach_msg(&m.h, MACH_SEND_MSG, sizeof m, 0, MACH_PORT_NULL, 0, MACH_PORT_NULL);
		if (kr != KERN_SUCCESS) {
			FAIL("ool: 送れない %#x", kr);
			break;
		}
		ool_rcv r;
		memset(&r, 0, sizeof r);
		kr = mach_msg(&r.m.h, MACH_RCV_MSG, 0, sizeof r, rp, 0, MACH_PORT_NULL);
		if (kr != KERN_SUCCESS) {
			FAIL("ool: 受けられない %#x", kr);
			break;
		}
		size_t e1 = check(r.m.ool1.address, n1, 11), e2 = check(r.m.ool2.address, n2, 12);
		if (e1)
			FAIL("ool: 1 つ目 (1MB、malloc) の中身が %zu バイト目から違う (%d 回目)", e1 - 1, round);
		if (e2)
			FAIL("ool: 2 つ目 (256KB、mmap) の中身が %zu バイト目から違う (%d 回目)", e2 - 1, round);
		mach_vm_deallocate(mach_task_self(), (mach_vm_address_t)(uintptr_t)r.m.ool1.address, n1);
		mach_vm_deallocate(mach_task_self(), (mach_vm_address_t)(uintptr_t)r.m.ool2.address, n2);
		mach_port_deallocate(mach_task_self(), r.m.port.name);
		fill(a, n1, 11); /* 送った後にもう一度書く (吸い上げた後にまた委譲される所) */
	}
	free(a);
	munmap(b, n2);
}

/* ---- vm: mach_vm_read / copy / write (自分) ---- */
static void t_vm(void)
{
	size_t n = 512u << 10;
	uint8_t *a = anon(n), *b = anon(n);
	fill(a, n, 21);
	fill(b, n, 99);
	vm_offset_t data = 0;
	mach_msg_type_number_t cnt = 0;
	kern_return_t kr = mach_vm_read(mach_task_self(), (mach_vm_address_t)(uintptr_t)a, n, &data, &cnt);
	if (kr != KERN_SUCCESS || cnt != n || check((uint8_t *)data, n, 21))
		FAIL("vm: mach_vm_read の中身が違う (kr %#x)", kr);
	if (data)
		mach_vm_deallocate(mach_task_self(), data, cnt);
	kr = mach_vm_copy(mach_task_self(), (mach_vm_address_t)(uintptr_t)a, n, (mach_vm_address_t)(uintptr_t)b);
	if (kr != KERN_SUCCESS || check(b, n, 21))
		FAIL("vm: mach_vm_copy の後の中身が違う (kr %#x)", kr);
	uint8_t *src = anon(n);
	fill(src, n, 23);
	kr = mach_vm_write(mach_task_self(), (mach_vm_address_t)(uintptr_t)a, (vm_offset_t)src, (mach_msg_type_number_t)n);
	if (kr != KERN_SUCCESS || check(a, n, 23))
		FAIL("vm: mach_vm_write の後の中身が違う (kr %#x)", kr);
	mach_vm_size_t got = 0;
	uint8_t *dst = anon(n);
	kr = mach_vm_read_overwrite(mach_task_self(), (mach_vm_address_t)(uintptr_t)b, n, (mach_vm_address_t)(uintptr_t)dst, &got);
	if (kr != KERN_SUCCESS || check(dst, n, 21))
		FAIL("vm: mach_vm_read_overwrite の中身が違う (kr %#x)", kr);
	munmap(a, n);
	munmap(b, n);
	munmap(src, n);
	munmap(dst, n);
}

/* ---- pipe: 1MB を別のスレッドで受ける ---- */
static int pp_fd[2];
static uint8_t *pp_dst;
static void *pp_reader(void *arg)
{
	size_t n = (size_t)(uintptr_t)arg, got = 0;
	while (got < n) {
		ssize_t r = read(pp_fd[0], pp_dst + got, n - got);
		if (r <= 0)
			break;
		got += (size_t)r;
	}
	return NULL;
}

static void t_pipe(void)
{
	size_t n = 1u << 20;
	uint8_t *src = anon(n);
	pp_dst = anon(n);
	fill(src, n, 31);
	pipe(pp_fd);
	pthread_t th;
	pthread_create(&th, NULL, pp_reader, (void *)(uintptr_t)n);
	size_t put = 0;
	while (put < n) {
		ssize_t w = write(pp_fd[1], src + put, n - put);
		if (w <= 0)
			break;
		put += (size_t)w;
	}
	pthread_join(th, NULL);
	if (check(pp_dst, n, 31))
		FAIL("pipe: 受けた中身が違う");
	close(pp_fd[0]);
	close(pp_fd[1]);
	munmap(src, n);
	munmap(pp_dst, n);
}

/* ---- prot: mprotect と一部の munmap ---- */
static void t_prot(void)
{
	size_t n = 1u << 20;
	uint8_t *a = anon(n);
	fill(a, n, 41);
	mprotect(a, n, PROT_READ);
	if (check(a, n, 41))
		FAIL("prot: PROT_READ の後の中身が違う");
	mprotect(a, n, PROT_READ | PROT_WRITE);
	fill(a + 4096, 8192, 42);
	if (check(a, 4096, 41) || check(a + 4096, 8192, 42) || check(a + 12288, n - 12288, 41) != 0) {
		/* check は先頭からの模様なので、続きは自分の位置で比べる */
		size_t bad = 0;
		for (size_t i = 12288; i < n && !bad; i += 8) {
			uint64_t v = ((uint64_t)41 << 32) ^ (i * 0x9e3779b97f4a7c15ull), w;
			memcpy(&w, a + i, 8);
			if (v != w)
				bad = i + 1;
		}
		if (check(a, 4096, 41) || check(a + 4096, 8192, 42) || bad)
			FAIL("prot: 書き直した後の中身が違う");
	}
	/* 真ん中の 68KB を外す (64KB の境にそろわない一部の munmap) */
	munmap(a + 0x30000, 0x11000);
	size_t bad = 0;
	for (size_t i = 0; i < n && !bad; i += 8) {
		if (i >= 0x30000 && i < 0x41000)
			continue;
		if (i >= 4096 && i < 12288)
			continue;
		uint64_t v = ((uint64_t)41 << 32) ^ (i * 0x9e3779b97f4a7c15ull), w;
		memcpy(&w, a + i, 8);
		if (v != w)
			bad = i + 1;
	}
	if (bad)
		FAIL("prot: 一部の munmap の後、残りの中身が %zu バイト目から違う", bad - 1);
	munmap(a, 0x30000);
	munmap(a + 0x41000, n - 0x41000);
}

/* ---- zero: MADV_ZERO ---- */
static void t_zero(void)
{
#ifdef MADV_ZERO
	size_t n = 256u << 10;
	uint8_t *a = anon(n);
	fill(a, n, 51);
	if (madvise(a, n, MADV_ZERO) != 0) {
		printf("wanontest: zero: madvise(MADV_ZERO) が %d (飛ばす)\n", errno);
	} else {
		for (size_t i = 0; i < n; i++)
			if (a[i]) {
				FAIL("zero: MADV_ZERO の後に 0 でない (%zu バイト目)", i);
				break;
			}
	}
	munmap(a, n);
#else
	printf("wanontest: zero: MADV_ZERO が無い (飛ばす)\n");
#endif
}

/* ---- nocache: F_NOCACHE の pread ---- */
static void t_nocache(void)
{
	size_t n = 256u << 10;
	char path[] = "/tmp/wanontest.XXXXXX";
	int fd = mkstemp(path);
	if (fd < 0) {
		printf("wanontest: nocache: /tmp に書けない (飛ばす)\n");
		return;
	}
	uint8_t *src = anon(n), *dst = anon(n);
	fill(src, n, 61);
	if (write(fd, src, n) != (ssize_t)n) {
		printf("wanontest: nocache: 書けない (飛ばす)\n");
	} else {
		fsync(fd);
		fcntl(fd, F_NOCACHE, 1);
		memset(dst, 0xee, n);
		if (pread(fd, dst, n, 0) != (ssize_t)n || check(dst, n, 61))
			FAIL("nocache: F_NOCACHE の pread の中身が違う");
	}
	close(fd);
	unlink(path);
	munmap(src, n);
	munmap(dst, n);
}

/* ---- share: mach_make_memory_entry で同じページをもう 1 か所に ---- */
static void t_share(void)
{
	size_t n = 256u << 10;
	uint8_t *a = anon(n);
	fill(a, n, 71);
	memory_object_size_t sz = n;
	mach_port_t ent = MACH_PORT_NULL;
	kern_return_t kr = mach_make_memory_entry_64(mach_task_self(), &sz, (memory_object_offset_t)(uintptr_t)a,
						     VM_PROT_READ | VM_PROT_WRITE, &ent, MACH_PORT_NULL);
	if (kr != KERN_SUCCESS) {
		FAIL("share: mach_make_memory_entry_64 %#x", kr);
		munmap(a, n);
		return;
	}
	mach_vm_address_t b = 0;
	kr = mach_vm_map(mach_task_self(), &b, n, 0, VM_FLAGS_ANYWHERE, ent, 0, FALSE, VM_PROT_READ | VM_PROT_WRITE,
			 VM_PROT_READ | VM_PROT_WRITE, VM_INHERIT_NONE);
	if (kr != KERN_SUCCESS) {
		FAIL("share: mach_vm_map %#x", kr);
	} else {
		if (check((uint8_t *)(uintptr_t)b, n, 71))
			FAIL("share: もう 1 か所から見た中身が違う");
		/* 元の所に書いたら、もう 1 か所に見える (触っていなかった後ろ半分にも) */
		fill(a, n, 72);
		if (check((uint8_t *)(uintptr_t)b, n, 72))
			FAIL("share: 元に書いたものが、もう 1 か所に見えない");
		fill((uint8_t *)(uintptr_t)b, n, 73);
		if (check(a, n, 73))
			FAIL("share: もう 1 か所に書いたものが、元に見えない");
		mach_vm_deallocate(mach_task_self(), b, n);
	}
	mach_port_deallocate(mach_task_self(), ent);
	munmap(a, n);
}

/* ---- reuse: munmap した後の mmap は 0 (前の中身が残らない) ---- */
static int all_zero(const uint8_t *p, size_t n)
{
	for (size_t i = 0; i < n; i += 8) {
		uint64_t w;
		memcpy(&w, p + i, 8);
		if (w)
			return 0;
	}
	return 1;
}

static void t_reuse(void)
{
	size_t sizes[] = {256u << 10, 1u << 20, 4u << 20};
	for (size_t k = 0; k < sizeof sizes / sizeof sizes[0]; k++) {
		size_t n = sizes[k];
		uint8_t *a = anon(n);
		fill(a, n, 81);
		munmap(a, n);
		uint8_t *b = anon(n);
		if (!all_zero(b, n))
			FAIL("reuse: munmap の後の mmap (%zu KB、%s番地) に前の中身が残っている", n >> 10, a == b ? "同じ" : "違う");
		munmap(b, n);
	}
	/* malloc の大きい割り当てと calloc */
	for (int i = 0; i < 8; i++) {
		size_t n = (size_t)(512u << 10) * (size_t)(1 + i % 3);
		uint8_t *m = malloc(n);
		fill(m, n, 82);
		free(m);
		uint8_t *c = calloc(1, n);
		if (!all_zero(c, n))
			FAIL("reuse: free の後の calloc (%zu KB) が 0 でない", n >> 10);
		free(c);
	}
}

/*
 * ---- hidden: XNU のページに中身がある所 (カーネルが read で書いた) を PROT_NONE → RW にした後も中身が残る。PTE が無くなった
 * だけの所を委譲して 0 で隠さない ----
 */
static void t_hidden(void)
{
	size_t n = 1u << 20;
	char path[] = "/tmp/wanonhid.XXXXXX";
	int fd = mkstemp(path);
	if (fd < 0) {
		printf("wanontest: hidden: /tmp に書けない (飛ばす)\n");
		return;
	}
	uint8_t *src = malloc(n);
	fill(src, n, 91);
	if (write(fd, src, n) != (ssize_t)n) {
		printf("wanontest: hidden: 書けない (飛ばす)\n");
	} else {
		uint8_t *a = anon(n);
		if (pread(fd, a, n, 0) != (ssize_t)n) /* 触る前にカーネルが書く (copyout) */
			FAIL("hidden: pread");
		mprotect(a, n, PROT_NONE);
		mprotect(a, n, PROT_READ | PROT_WRITE);
		size_t e = check(a, n, 91);
		if (e)
			FAIL("hidden: PROT_NONE → RW の後の中身が %zu バイト目から違う", e - 1);
		a[0] ^= 1; /* 書いても周りが消えない */
		a[0] ^= 1;
		if (check(a, n, 91))
			FAIL("hidden: 書いた後の中身が違う");
		munmap(a, n);
	}
	free(src);
	close(fd);
	unlink(path);
}

/* ---- willneed: 書いた後の MADV_WILLNEED で中身が消えない ---- */
static void t_willneed(void)
{
	size_t n = 2u << 20;
	uint8_t *a = anon(n);
	fill(a, n, 101);
	madvise(a, n, MADV_WILLNEED);
	madvise(a + 0x10000, 0x30000, MADV_WILLNEED);
	size_t e = check(a, n, 101);
	if (e)
		FAIL("willneed: MADV_WILLNEED の後の中身が %zu バイト目から違う", e - 1);
	munmap(a, n);
}

/* ---- race: 8 本のスレッドが同じ新しい領域に同時に初めて触る ---- */
#define RC_THREADS 8
static uint8_t *rc_mem;
static volatile int rc_go;
static void *rc_writer(void *arg)
{
	int t = (int)(intptr_t)arg;
	while (!rc_go)
		;
	/* 64KB の塊ごとに、スレッドごとの 8 バイトを書く (同じ塊に 8 本が同時に来る) */
	for (size_t b = 0; b < (4u << 20); b += 0x10000) {
		uint64_t v = ((uint64_t)t << 48) | b;
		memcpy(rc_mem + b + (size_t)t * 512, &v, 8);
	}
	return NULL;
}

static void t_race(void)
{
	for (int round = 0; round < 4; round++) {
		rc_mem = anon(4u << 20);
		rc_go = 0;
		pthread_t th[RC_THREADS];
		for (int t = 0; t < RC_THREADS; t++)
			pthread_create(&th[t], NULL, rc_writer, (void *)(intptr_t)t);
		rc_go = 1;
		for (int t = 0; t < RC_THREADS; t++)
			pthread_join(th[t], NULL);
		int bad = 0;
		for (size_t b = 0; b < (4u << 20) && !bad; b += 0x10000)
			for (int t = 0; t < RC_THREADS; t++) {
				uint64_t v = ((uint64_t)t << 48) | b, w;
				memcpy(&w, rc_mem + b + (size_t)t * 512, 8);
				if (v != w) {
					FAIL("race: %d 回目、塊 %#zx のスレッド %d の書きが消えた", round, b, t);
					bad = 1;
					break;
				}
			}
		munmap(rc_mem, 4u << 20);
	}
}

/* ---- split: 真ん中を munmap した後、残りをカーネルが読み書きする (copyin / copyout / OOL) ---- */
static void t_split(void)
{
	size_t n = 2u << 20;
	uint8_t *a = anon(n);
	fill(a, n, 111);
	munmap(a + 0x40000, 0x40000);
	int fd[2];
	pipe(fd);
	uint8_t *dst = anon(0x40000);
	pthread_t th;
	pp_fd[0] = fd[0];
	pp_dst = dst;
	pthread_create(&th, NULL, pp_reader, (void *)(uintptr_t)0x40000);
	size_t put = 0;
	while (put < 0x40000) {
		ssize_t w = write(fd[1], a + 0x100000 + put, 0x40000 - put);
		if (w <= 0)
			break;
		put += (size_t)w;
	}
	pthread_join(th, NULL);
	for (size_t i = 0; i < 0x40000; i += 8) {
		uint64_t v = ((uint64_t)111 << 32) ^ ((0x100000 + i) * 0x9e3779b97f4a7c15ull), w;
		memcpy(&w, dst + i, 8);
		if (v != w) {
			FAIL("split: 一部の munmap の後に残りから書いた中身が %zu バイト目から違う", i);
			break;
		}
	}
	/* 残りの前の方へ read で書き込み (copyout)、読み返す */
	uint8_t *src = anon(0x10000);
	fill(src, 0x10000, 112);
	write(fd[1], src, 0x10000);
	size_t got = 0;
	while (got < 0x10000) {
		ssize_t r = read(fd[0], a + 0x10000 + got, 0x10000 - got);
		if (r <= 0)
			break;
		got += (size_t)r;
	}
	if (check(a + 0x10000, 0x10000, 112))
		FAIL("split: 残りへ read で書いた中身が違う");
	for (size_t i = 0x80000; i < n; i += 8) {
		if (i >= 0x100000 && i < 0x140000)
			continue;
		uint64_t v = ((uint64_t)111 << 32) ^ (i * 0x9e3779b97f4a7c15ull), w;
		memcpy(&w, a + i, 8);
		if (v != w) {
			FAIL("split: 残りの中身が %#zx から違う", i);
			break;
		}
	}
	close(fd[0]);
	close(fd[1]);
	munmap(a, 0x40000);
	munmap(a + 0x80000, n - 0x80000);
	munmap(dst, 0x40000);
	munmap(src, 0x10000);
}

static const struct {
	const char *name;
	void (*fn)(void);
} tests[] = {
	{"reuse", t_reuse}, {"hidden", t_hidden}, {"willneed", t_willneed}, {"race", t_race}, {"split", t_split}, {"fork", t_fork}, {"ool", t_ool}, {"vm", t_vm}, {"pipe", t_pipe}, {"prot", t_prot},
	{"zero", t_zero}, {"nocache", t_nocache}, {"share", t_share},
};

int main(int argc, char **argv)
{
	setvbuf(stdout, NULL, _IONBF, 0);
	for (size_t i = 0; i < sizeof tests / sizeof tests[0]; i++) {
		int want = argc < 2;
		for (int a = 1; a < argc; a++)
			if (strncmp(tests[i].name, argv[a], strlen(argv[a])) == 0)
				want = 1;
		if (!want)
			continue;
		int f0 = fails;
		tests[i].fn();
		printf("wanontest: %s %s\n", tests[i].name, fails == f0 ? "OK" : "NG");
	}
	printf("wanontest: %s (%d)\n", fails ? "FAIL" : "ALL OK", fails);
	return fails ? 1 : 0;
}
