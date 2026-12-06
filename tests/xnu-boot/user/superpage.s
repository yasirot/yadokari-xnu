# 段 7 の試験 T6 (internal/design/x1-plan.md の「段 7 の監査の結果」): superpage (2MB) を外したら、どの 4KB にも触れなくなる。
# XNU は superpage を外すとき先頭の 4KB の範囲でしか TLB を消さないので、ydkproc のビューが残っていると、外した後の
# 1MB 目に書けてしまう (解放済みのページを書き換える)。
# 終了: SIGSEGV で死ぬのが正しい (シェルの $? は 139)。生き延びたら 1、superpage を作れなければ 77
.text
.globl _start
_start:
    mov  $0x20000c5, %eax      # mmap(0, 2MB, PROT_READ|PROT_WRITE, MAP_ANON|MAP_PRIVATE, VM_FLAGS_SUPERPAGE_SIZE_2MB, 0)
    xor  %edi, %edi
    mov  $0x200000, %esi
    mov  $3, %edx
    mov  $0x1002, %r10d
    mov  $0x20000, %r8d
    xor  %r9d, %r9d
    syscall
    jc   skip
    mov  %rax, %rbx
    movq $1, (%rbx)
    movq $2, 0x100000(%rbx)
    mov  $0x2000049, %eax      # munmap(p, 2MB)
    mov  %rbx, %rdi
    mov  $0x200000, %esi
    syscall
    jc   skip
    movq $3, 0x100000(%rbx)    # ここで SIGSEGV になるはず
    mov  $1, %edi
    jmp  out
skip:
    mov  $77, %edi
out:
    mov  $0x2000001, %eax
    syscall
