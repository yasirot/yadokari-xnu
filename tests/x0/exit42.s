.text
.globl _start
_start:
    mov  $0x2000001, %eax
    mov  $42, %edi
    syscall
