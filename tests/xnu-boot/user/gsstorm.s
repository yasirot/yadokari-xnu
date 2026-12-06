# 段取り 5 の試験 (internal/design/x1-plan.md の「advisor の検討」): %gs のトランポリンの途中でシグナルが来ても正しい。
# 1 ms ごとのタイマー (ITIMER_REAL → SIGALRM) を浴びせながら、%gs を使う命令 (速い形、汎用の形、フラグを立てる cmp) を
# 何百万回も繰り返し、値とフラグが毎回合うかを見る。シグナルは走っているスレッドを止めて (ustop) 届くので、
# トランポリンの途中で止まり、sendsig が rsp の下 128 バイトより下に枠を作り、sigreturn で途中から続く。
# --hostdir で置く (hostfs が書き換える)。終了コード: 0 合った (シグナルを 10 回以上受けた)、1〜4 値が違った、
# 5 シグナルが少ない
.text
.globl _start
_start:
    lea  buf(%rip), %rdi
    mov  $0x3000003, %eax      # thread_fast_set_cthread_self(buf)
    syscall
    lea  handler(%rip), %rax   # act の番地は実行時に入れる (静的なバイナリなので rebase できない)
    mov  %rax, act(%rip)
    lea  tramp(%rip), %rax
    mov  %rax, act+8(%rip)
    mov  $14, %edi             # sigaction(SIGALRM, &act, NULL)
    lea  act(%rip), %rsi
    xor  %edx, %edx
    mov  $0x200002e, %eax      # 番号は syscall の直前 (hostfs は直前 16 バイトの番号を見て syscall と決める)
    syscall
    jc   fail5
    xor  %edi, %edi            # setitimer(ITIMER_REAL, &itv, NULL)
    lea  itv(%rip), %rsi
    xor  %edx, %edx
    mov  $0x2000053, %eax
    syscall
    jc   fail5
    mov  $300000000, %r12d      # 繰り返しの数
    mov  $0x88, %ebx
loop:
    mov  %gs:0x10, %rdx        # 速い形: 0x66
    cmp  $0x66, %rdx
    jne  fail1
    movq $0x77, %gs:0x18       # 汎用の形 (書き込み)
    mov  buf+0x18(%rip), %rax
    cmp  $0x77, %rax
    jne  fail2
    cmp  %gs:0x20, %rbx        # 汎用の形 (フラグ): 0x88
    jne  fail3
    movq $0, %gs:0x18
    mov  %gs:0x28, %rcx        # 速い形: 0x99
    cmp  $0x99, %rcx
    jne  fail4
    dec  %r12d
    jnz  loop
    mov  count(%rip), %eax
    cmp  $10, %eax
    jb   fail5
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
    jmp  out
fail5:
    mov  $5, %edi
out:
    mov  $0x2000001, %eax
    syscall

# シグナルのハンドラ: 数えるだけ
handler:
    incl count(%rip)
    ret

# sa_tramp: カーネルが rdi = ハンドラ、esi = infostyle、edx = シグナル、rcx = siginfo、r8 = ucontext、r9 = sigreturn の
# トークンで呼ぶ (unix_signal.c の sendsig)
tramp:
    mov  %r8, %r14
    mov  %esi, %r15d
    mov  %r9, %r13
    mov  %rdi, %rax
    mov  %edx, %edi
    call *%rax
    mov  %r14, %rdi            # sigreturn(uctx, infostyle, token)
    mov  %r15d, %esi
    mov  %r13, %rdx
    mov  $0x20000b8, %eax
    syscall
    ud2

.data
.p2align 4
buf:
    .quad 0, 0x55, 0x66, 0, 0x88, 0x99, 0, 0
count:
    .long 0
.p2align 3
act:                           # struct __sigaction: handler, tramp, mask, flags
    .quad 0
    .quad 0
    .long 0
    .long 0
itv:                           # struct itimerval: interval {sec, usec}, value {sec, usec} (timeval は 16 バイト)
    .quad 0, 1000
    .quad 0, 1000
