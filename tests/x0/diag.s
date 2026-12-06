# 診断の syscall (無効)。XNU は EXC_SYSCALL にし、BSD の側で SIGSYS (12) になる。終了コード 140
.text
.globl _start
_start:
    mov  $0x4000000, %eax
    syscall
    mov  $0x2000001, %eax
    xor  %edi, %edi
    syscall
