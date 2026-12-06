# どのクラスでもない syscall (クラス 5)。XNU は例外にする。偽のカーネルでは SIGSYS (12) で終わる (終了コード 140)
.text
.globl _start
_start:
    mov  $0x5000001, %eax
    syscall
    mov  $0x2000001, %eax
    xor  %edi, %edi
    syscall
