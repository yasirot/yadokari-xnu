# 0 番地を読む。偽のカーネルでは SIGSEGV (11) で終わる (終了コード 139)
.text
.globl _start
_start:
    xor  %eax, %eax
    mov  (%rax), %rax
    mov  $0x2000001, %eax
    xor  %edi, %edi
    syscall
