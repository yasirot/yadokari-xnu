/* 共有キャッシュのビュー (影) の穴の道を試す: mprotect で保護を下げる、VM_PROT_COPY で書き換えて fork する */
#include <stdio.h>
#include <stdint.h>
#include <signal.h>
#include <setjmp.h>
#include <dlfcn.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>

static sigjmp_buf jb;
static void onsig(int s) { (void)s; siglongjmp(jb, 1); }

int main(void)
{
	void *h = dlopen("/usr/lib/libz.1.dylib", RTLD_NOW);
	void *f = h ? dlsym(h, "zlibVersion") : NULL;
	if (!f) { printf("shtest: no zlibVersion\n"); return 1; }
	uintptr_t pg = (uintptr_t)f & ~(uintptr_t)0xfff;
	volatile unsigned char *p = (volatile unsigned char *)pg;
	unsigned char orig = p[0x10];
	printf("shtest: page %#lx byte %#x\n", (unsigned long)pg, orig);
	struct sigaction sa = {0};
	sa.sa_handler = onsig;
	sigaction(SIGSEGV, &sa, 0);
	sigaction(SIGBUS, &sa, 0);
	int r = mprotect((void *)pg, 4096, PROT_NONE);
	int faulted = 0;
	if (sigsetjmp(jb, 1) == 0) {
		volatile unsigned char x = p[0x10];
		(void)x;
	} else {
		faulted = 1;
	}
	printf("shtest: prot-none rc %d fault %d\n", r, faulted);
	r = mprotect((void *)pg, 4096, PROT_READ);
	int same = 0;
	if (sigsetjmp(jb, 1) == 0)
		same = p[0x10] == orig;
	printf("shtest: restored rc %d same %d\n", r, same);
	const char *v = ((const char *(*)(void))f)();
	printf("shtest: call-after %s\n", v ? v : "(null)");
	kern_return_t kr = mach_vm_protect(mach_task_self(), pg, 4096, FALSE, VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY);
	printf("shtest: copy kr %d\n", kr);
	if (kr == KERN_SUCCESS) {
		unsigned char nv = (unsigned char)(orig ^ 0x5a);
		p[0x10] = nv;
		printf("shtest: parent-sees %d\n", p[0x10] == nv);
		pid_t c = fork();
		if (c == 0)
			_exit(p[0x10] == nv ? 42 : 43);
		int st = 0;
		waitpid(c, &st, 0);
		printf("shtest: child-sees-copy %d\n", WIFEXITED(st) && WEXITSTATUS(st) == 42);
	}
	printf("shtest: done\n");
	return 0;
}
