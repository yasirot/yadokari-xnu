# x86_64 の Darwin の syscall の戻り方 (XNU の bsd/dev/i386/systemcalls.c と osfmk/i386/bsd_i386.c)。
# 失敗したら、どこで失敗したかを終了コードで返す。
.text
.globl _start
_start:
    # 1. 成功すると CF が落ちる (前に立てておく)。rax は書いた数、rdx は 0 (ssize_t)
    mov  $0x2000004, %eax
    mov  $1, %edi
    lea  ok(%rip), %rsi
    mov  $3, %edx
    stc
    syscall
    jc   f10
    cmp  $3, %rax
    jne  f11
    test %rdx, %rdx
    jnz  f12
    # 2. rcx は syscall 命令の次の番地
    mov  $0x2000004, %eax
    mov  $1, %edi
    lea  ok(%rip), %rsi
    xor  %edx, %edx
    syscall
r2: lea  r2(%rip), %r12
    cmp  %r12, %rcx
    jne  f20
    # 3. 不正なポインタは EFAULT。CF が立ち、rdx は変わらない
    mov  $0x2000004, %eax
    mov  $1, %edi
    mov  $0x10, %esi
    mov  $5, %edx
    clc
    syscall
    jnc  f30
    cmp  $14, %rax
    jne  f31
    cmp  $5, %rdx
    jne  f32
    # 4. 開いていない fd は EBADF
    mov  $0x2000004, %eax
    mov  $99, %edi
    lea  ok(%rip), %rsi
    mov  $1, %edx
    clc
    syscall
    jnc  f40
    cmp  $9, %rax
    jne  f41
    # 5. 存在しない BSD の番号は ENOSYS (本物の XNU は SIGSYS も送る)
    mov  $0x20003ff, %eax
    clc
    syscall
    jnc  f50
    cmp  $78, %rax
    jne  f51
    # 6. Mach のトラップ (task_self_trap、28) は rax だけで返し、CF は変えない
    mov  $0x100001c, %eax
    stc
    syscall
    jnc  f60
    test %rax, %rax
    jz   f61
    mov  $0x100001c, %eax
    clc
    syscall
    jc   f62
    # 6b. 機種依存の表の外 (99) と kern_invalid (2) は rax = KERN_INVALID_ARGUMENT (4) だけで、CF は変えない
    mov  $0x3000063, %eax
    stc
    syscall
    jnc  f63
    cmp  $4, %rax
    jne  f64
    mov  $0x3000002, %eax
    clc
    syscall
    jc   f65
    cmp  $4, %rax
    jne  f66
    # 7. 0 バイトの write は、ポインタが不正でも 0
    mov  $0x2000004, %eax
    mov  $1, %edi
    xor  %esi, %esi
    xor  %edx, %edx
    syscall
    jc   f70
    test %rax, %rax
    jnz  f71
    # 8. callee-saved のレジスタは syscall をまたいで変わらない
    mov  $0x1111, %rbx
    mov  $0x2222, %rbp
    mov  $0x3333, %r12
    mov  $0x4444, %r13
    mov  $0x5555, %r14
    mov  $0x6666, %r15
    mov  %rsp, %r8
    mov  $0x20003ff, %eax
    syscall
    cmp  $0x1111, %rbx
    jne  f80
    cmp  $0x2222, %rbp
    jne  f80
    cmp  $0x3333, %r12
    jne  f80
    cmp  $0x4444, %r13
    jne  f80
    cmp  $0x5555, %r14
    jne  f80
    cmp  $0x6666, %r15
    jne  f80
    cmp  %rsp, %r8
    jne  f81
    mov  $0x2000001, %eax
    xor  %edi, %edi
    syscall
f10: mov $10, %edi
    jmp die
f11: mov $11, %edi
    jmp die
f12: mov $12, %edi
    jmp die
f20: mov $20, %edi
    jmp die
f30: mov $30, %edi
    jmp die
f31: mov $31, %edi
    jmp die
f32: mov $32, %edi
    jmp die
f40: mov $40, %edi
    jmp die
f41: mov $41, %edi
    jmp die
f50: mov $50, %edi
    jmp die
f51: mov $51, %edi
    jmp die
f60: mov $60, %edi
    jmp die
f61: mov $61, %edi
    jmp die
f62: mov $62, %edi
    jmp die
f63: mov $63, %edi
    jmp die
f64: mov $64, %edi
    jmp die
f65: mov $65, %edi
    jmp die
f66: mov $66, %edi
    jmp die
f70: mov $70, %edi
    jmp die
f71: mov $71, %edi
    jmp die
f80: mov $80, %edi
    jmp die
f81: mov $81, %edi
    jmp die
die:
    mov  $0x2000001, %eax
    syscall
ok: .ascii "ok\n"
