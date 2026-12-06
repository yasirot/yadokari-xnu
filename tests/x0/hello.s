# 依頼書 §5 の hello。BSD の write と exit だけを使う
.text
.globl _start
_start:
    mov  $0x2000004, %eax      # BSD のシステムコール 4（write）
    mov  $1, %edi
    lea  msg(%rip), %rsi
    mov  $len, %edx
    syscall
    mov  $0x2000001, %eax      # BSD のシステムコール 1（exit）
    xor  %edi, %edi
    syscall
msg: .ascii "hello from darwin\n"
len = . - msg
