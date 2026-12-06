# 初期のスタック: rsp → argc, argv..., NULL, envp..., NULL, apple..., NULL。argv[1] を書く
.text
.globl _start
_start:
    mov  (%rsp), %rax
    cmp  $2, %rax
    jne  f1
    test $15, %rsp
    jnz  f2
    cmpq $0, 24(%rsp)          # argv の終わり
    jne  f3
    cmpq $0, 32(%rsp)          # envp の終わり (環境変数は渡さない)
    jne  f4
    cmpq $0, 48(%rsp)          # apple の終わり
    jne  f5
    mov  40(%rsp), %r8         # apple[0] は "executable_path=" で始まる
    lea  pfx(%rip), %r9
    mov  $16, %ecx
cmp1:
    mov  (%r8), %al
    cmp  (%r9), %al
    jne  f6
    inc  %r8
    inc  %r9
    dec  %ecx
    jnz  cmp1
    mov  16(%rsp), %rsi        # argv[1]
    mov  %rsi, %rdx
len1:
    cmpb $0, (%rdx)
    je   len2
    inc  %rdx
    jmp  len1
len2:
    sub  %rsi, %rdx
    mov  $0x2000004, %eax
    mov  $1, %edi
    syscall
    mov  $0x2000001, %eax
    xor  %edi, %edi
    syscall
f1: mov $1, %edi
    jmp die
f2: mov $2, %edi
    jmp die
f3: mov $3, %edi
    jmp die
f4: mov $4, %edi
    jmp die
f5: mov $5, %edi
    jmp die
f6: mov $6, %edi
die:
    mov  $0x2000001, %eax
    syscall
pfx: .ascii "executable_path="
