# X2 の試験: init として /dev/console を開き、1 行書いて終わる (BSD の open、write、exit だけ)
.text
.globl _start
_start:
    mov  $0x2000005, %eax      # open
    lea  path(%rip), %rdi
    mov  $2, %esi              # O_RDWR
    xor  %edx, %edx
    syscall
    jc   fail
    mov  %rax, %r12
    mov  $0x2000004, %eax      # write
    mov  %r12, %rdi
    lea  msg(%rip), %rsi
    mov  $len, %edx
    syscall
    jc   fail
    mov  $0x2000001, %eax      # exit(7)
    mov  $7, %edi
    syscall
fail:
    mov  %eax, %edi            # exit(errno)
    mov  $0x2000001, %eax
    syscall
path: .asciz "/dev/console"
msg:  .ascii "hello from darwin on xnu\n"
len = . - msg
