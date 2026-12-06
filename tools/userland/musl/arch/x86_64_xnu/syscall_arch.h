/*
 * SPDX-License-Identifier: MIT
 * yadokari-xnu: musl の arch x86_64_xnu (Darwin の x86_64 の syscall の取り決め)。
 *
 * Darwin の BSD の syscall: 番号は rax (0x2000000 + 番号。bits/syscall.h)、引数は rdi rsi rdx r10 r8 r9。
 * 成功なら CF を落として rax に値、失敗なら CF を立てて rax に errno (正、Darwin の値)。musl は失敗を負の errno で
 * 受け取るので、ここで Darwin の errno を musl (Linux) の値に直して負にする (__ydk_errno_from_darwin)。
 * syscall 命令は、置く前にホストが int3; nop に書き換える (Windows で実行すると NT の別のサービスが動くため)。
 */
#define __SYSCALL_LL_E(x) (x)
#define __SYSCALL_LL_O(x) (x)

hidden long __ydk_errno_from_darwin(long e);

#define __YDK_SYSCALL_RET(ret, cf) ((cf) ? -__ydk_errno_from_darwin((long)(ret)) : (long)(ret))

static __inline long __syscall0(long n)
{
	unsigned long ret;
	unsigned char cf;
	__asm__ __volatile__ ("syscall; setc %1" : "=a"(ret), "=r"(cf) : "a"(n) : "rcx", "r11", "rdx", "memory", "cc");
	return __YDK_SYSCALL_RET(ret, cf);
}

static __inline long __syscall1(long n, long a1)
{
	unsigned long ret;
	unsigned char cf;
	__asm__ __volatile__ ("syscall; setc %1" : "=a"(ret), "=r"(cf) : "a"(n), "D"(a1)
			      : "rcx", "r11", "rdx", "memory", "cc");
	return __YDK_SYSCALL_RET(ret, cf);
}

static __inline long __syscall2(long n, long a1, long a2)
{
	unsigned long ret;
	unsigned char cf;
	__asm__ __volatile__ ("syscall; setc %1" : "=a"(ret), "=r"(cf) : "a"(n), "D"(a1), "S"(a2)
			      : "rcx", "r11", "rdx", "memory", "cc");
	return __YDK_SYSCALL_RET(ret, cf);
}

static __inline long __syscall3(long n, long a1, long a2, long a3)
{
	unsigned long ret;
	unsigned char cf;
	register long d __asm__("rdx") = a3;
	__asm__ __volatile__ ("syscall; setc %1" : "=a"(ret), "=r"(cf), "+r"(d) : "a"(n), "D"(a1), "S"(a2)
			      : "rcx", "r11", "memory", "cc");
	return __YDK_SYSCALL_RET(ret, cf);
}

static __inline long __syscall4(long n, long a1, long a2, long a3, long a4)
{
	unsigned long ret;
	unsigned char cf;
	register long d __asm__("rdx") = a3;
	register long r10 __asm__("r10") = a4;
	__asm__ __volatile__ ("syscall; setc %1" : "=a"(ret), "=r"(cf), "+r"(d), "+r"(r10) : "a"(n), "D"(a1), "S"(a2)
			      : "rcx", "r11", "memory", "cc");
	return __YDK_SYSCALL_RET(ret, cf);
}

static __inline long __syscall5(long n, long a1, long a2, long a3, long a4, long a5)
{
	unsigned long ret;
	unsigned char cf;
	register long d __asm__("rdx") = a3;
	register long r10 __asm__("r10") = a4;
	register long r8 __asm__("r8") = a5;
	__asm__ __volatile__ ("syscall; setc %1" : "=a"(ret), "=r"(cf), "+r"(d), "+r"(r10), "+r"(r8)
			      : "a"(n), "D"(a1), "S"(a2) : "rcx", "r11", "memory", "cc");
	return __YDK_SYSCALL_RET(ret, cf);
}

static __inline long __syscall6(long n, long a1, long a2, long a3, long a4, long a5, long a6)
{
	unsigned long ret;
	unsigned char cf;
	register long d __asm__("rdx") = a3;
	register long r10 __asm__("r10") = a4;
	register long r8 __asm__("r8") = a5;
	register long r9 __asm__("r9") = a6;
	__asm__ __volatile__ ("syscall; setc %1" : "=a"(ret), "=r"(cf), "+r"(d), "+r"(r10), "+r"(r8), "+r"(r9)
			      : "a"(n), "D"(a1), "S"(a2) : "rcx", "r11", "memory", "cc");
	return __YDK_SYSCALL_RET(ret, cf);
}

/*
 * 2 つ目の戻り値 (rdx) も要る syscall (fork: 子なら rdx が 1、pipe: rax と rdx に 2 つの fd)。失敗なら負の errno
 */
static __inline long __ydk_syscall_rdx(long n, long a1, long *rdx_out)
{
	unsigned long ret;
	unsigned char cf;
	register long d __asm__("rdx") = 0;
	__asm__ __volatile__ ("syscall; setc %1" : "=a"(ret), "=r"(cf), "+r"(d) : "a"(n), "D"(a1)
			      : "rcx", "r11", "memory", "cc");
	*rdx_out = d;
	return __YDK_SYSCALL_RET(ret, cf);
}

#define VDSO_USEFUL 0
#define IPC_64 0
