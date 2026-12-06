# X3 の試験 (internal/design/x1-plan.md の「2: %gs のトランポリン」): %gs を使う命令の 3 つの書き換え方を確かめる。
# --hostdir で置き (hostfs が書き換える)、YDK_GS_TRAMP=1 で走らせる。thread_fast_set_cthread_self で TSD の基点を
# buf にし、%gs で読み書きする:
# - mov %gs:(%rcx),%rax (4 バイト): 0x65 を int3 にし、カーネルが真似る
# - mov %gs:0x10,%rdx: 速い形のトランポリン
# - movq $0x77,%gs:0x18: 汎用の形のトランポリン (作業用のレジスターを push / pop)
# - cmp %gs:0x20,%rbx (4 バイトではない。汎用の形でフラグを立てる)
# 終了コード: 0 すべて合った、1〜5 合わなかった所
.text
.globl _start
_start:
    lea  buf(%rip), %rdi
    mov  $0x3000003, %eax      # thread_fast_set_cthread_self(buf)
    syscall
    mov  $8, %ecx
    mov  %gs:(%rcx), %rax      # buf[8] = 0x55
    cmp  $0x55, %rax
    jne  fail1
    mov  %gs:0x10, %rdx        # buf[0x10] = 0x66
    cmp  $0x66, %rdx
    jne  fail2
    movq $0x77, %gs:0x18
    mov  buf+0x18(%rip), %rax
    cmp  $0x77, %rax
    jne  fail3
    mov  $0x88, %ebx
    cmp  %gs:0x20, %rbx        # buf[0x20] = 0x88
    jne  fail4
    mov  $0x2000001, %eax      # exit(0)
    xor  %edi, %edi
    syscall
fail1:
    mov  $1, %edi
    jmp  out
fail2:
    mov  $2, %edi
    jmp  out
fail3:
    mov  $3, %edi
    jmp  out
fail4:
    mov  $4, %edi
out:
    mov  $0x2000001, %eax
    syscall

.data
.p2align 4
buf:
    .quad 0, 0x55, 0x66, 0, 0x88, 0, 0, 0
