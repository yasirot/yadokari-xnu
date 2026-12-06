# X2 の試験: init が fork し、子は /dev/console に書いて exit(3)、親は wait4 で待ち、子の終了の値 + 10 で終わる
# Darwin の fork は rax に pid、rdx に「子なら 1、親なら 0」を返す
.text
.globl _start
_start:
    mov  $0x2000005, %eax      # open("/dev/console", O_RDWR)
    lea  path(%rip), %rdi
    mov  $2, %esi
    xor  %edx, %edx
    syscall
    jc   fail
    mov  %rax, %r12
    mov  $0x2000002, %eax      # fork
    syscall
    jc   fail
    test %rdx, %rdx
    jnz  child
    # 親: wait4(-1, &status, 0, NULL)
    sub  $16, %rsp
    mov  $0x2000007, %eax
    mov  $-1, %rdi
    mov  %rsp, %rsi
    xor  %edx, %edx
    xor  %r10, %r10
    syscall
    jc   fail
    mov  $0x2000004, %eax      # write(fd, "parent\n")
    mov  %r12, %rdi
    lea  pmsg(%rip), %rsi
    mov  $plen, %edx
    syscall
    mov  (%rsp), %edi          # status: 終了の値は (status >> 8) & 0xff
    shr  $8, %edi
    and  $0xff, %edi
    add  $10, %edi
    mov  $0x2000001, %eax
    syscall
child:
    mov  $0x2000004, %eax      # write(fd, "child\n")
    mov  %r12, %rdi
    lea  cmsg(%rip), %rsi
    mov  $clen, %edx
    syscall
    mov  $0x2000001, %eax      # exit(3)
    mov  $3, %edi
    syscall
fail:
    mov  %eax, %edi
    mov  $0x2000001, %eax
    syscall
path: .asciz "/dev/console"
pmsg: .ascii "parent: child done\n"
plen = . - pmsg
cmsg: .ascii "child: hello\n"
clen = . - cmsg
