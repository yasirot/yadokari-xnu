# syscall の速い経路の試験と測り (internal/design/x1-plan.md の「syscall の速い経路」)。--hostdir で置く (hostfs が
# syscall をトランポリンにする。RAM ディスクに置けば int3; nop のまま)。syscall は Apple の形
# (mov $N,%eax; mov %rcx,%r10; syscall) で書く。
# 1. 測り: getpid を N 回 (rdtsc で挟む)。「sys-cyc=<1 回の rdtsc の数> n=<回数>」を出す
# 2. 1 ms ごとの SIGALRM (SA_RESTART) を浴びせながら getpid と close(-1) を繰り返し、毎回、戻り値と CF、壊れない
#    はずのレジスタ (rbx rbp rsi rdi r8 r9 r10 r12〜r15、xmm0〜5)、red zone (rsp の下 128 バイト) を確かめる
# 3. やり直し: 子を fork し (子は select で 300 ms 眠って exit(5))、親は wait4(子, &st, 0, &rusage) で待つ。待つ間の
#    SIGALRM で wait4 は何度もやり直される (ERESTART。引数 4 つなので r10 が要る)。戻り値が子の pid、st が 5 << 8
# 終了コード: 0 合った、1 getpid の値、2 CF / close の errno、3 レジスタ、4 red zone、5 xmm、6 シグナルが少ない、
# 7 wait4、8 準備の失敗
.text
.globl _start
_start:
    mov  $0x2000014, %eax      # getpid
    mov  %rcx, %r10
    syscall
    mov  %eax, pid(%rip)

    # --- 1. 測り (rdtsc。ゲストの時計 (gettimeofday) は粗いので使わない。ydkd-xnu の YDK_UTIMING が 1 µs の数を出す) ---
    rdtsc
    shl  $32, %rdx
    or   %rdx, %rax
    mov  %rax, %r14
    mov  $200000, %r12d
bench:
    mov  $0x2000014, %eax
    mov  %rcx, %r10
    syscall
    dec  %r12d
    jnz  bench
    rdtsc
    shl  $32, %rdx
    or   %rdx, %rax
    sub  %r14, %rax
    xor  %edx, %edx
    mov  $200000, %ecx
    div  %rcx                  # 1 回の rdtsc の数
    mov  %rax, %r14
    lea  msg_ns(%rip), %rsi
    mov  $8, %edx
    call puts_n                # rax は write の戻り値になる
    mov  %r14, %rax
    call put_dec
    lea  msg_n(%rip), %rsi
    mov  $10, %edx
    call puts_n

    # --- 2. シグナルを浴びせながら確かめる ---
    lea  handler(%rip), %rax
    mov  %rax, act(%rip)
    lea  tramp(%rip), %rax
    mov  %rax, act+8(%rip)
    mov  $14, %edi             # sigaction(SIGALRM, &act, NULL)
    lea  act(%rip), %rsi
    xor  %edx, %edx
    mov  $0x200002e, %eax
    mov  %rcx, %r10
    syscall
    jc   fail8
    xor  %edi, %edi            # setitimer(ITIMER_REAL, &itv, NULL)
    lea  itv(%rip), %rsi
    xor  %edx, %edx
    mov  $0x2000053, %eax
    mov  %rcx, %r10
    syscall
    jc   fail8
    mov  $30000, %r12d
storm:
    push %r12
    # red zone の印 (rsp の下 128 バイト)
    mov  $16, %ecx
1:
    lea  (%rcx,%rcx,2), %rax
    shl  $40, %rax
    add  %rcx, %rax
    neg  %rcx
    mov  %rax, (%rsp,%rcx,8)
    neg  %rcx
    dec  %ecx
    jnz  1b
    mov  $0x1111111111111111, %rbx
    mov  $0x2222222222222222, %rbp
    mov  $0x3333333333333333, %rsi
    mov  $0x4444444444444444, %rdi
    mov  $0x5555555555555555, %r8
    mov  $0x6666666666666666, %r9
    mov  $0x7777777777777777, %r12
    mov  $0x8888888888888888, %r13
    mov  $0x9999999999999999, %r14
    mov  $0xaaaaaaaaaaaaaaaa, %r15
    movq %rbx, %xmm0
    movq %rbp, %xmm1
    movq %rsi, %xmm2
    movq %rdi, %xmm3
    movq %r8, %xmm4
    movq %r9, %xmm5
    mov  $0xbbbbbbbbbbbbbbbb, %rcx
    mov  $0x2000014, %eax      # getpid (r10 = rcx = 4 番目の引数の形)
    mov  %rcx, %r10
    syscall
    jc   fail2
    cmp  pid(%rip), %eax
    jne  fail1
    call check_regs
    mov  $0xbbbbbbbbbbbbbbbb, %rcx
    mov  $-1, %edi             # close(-1): EBADF (9) と CF
    mov  $0x2000006, %eax
    mov  %rcx, %r10
    syscall
    jnc  fail2
    cmp  $9, %rax
    jne  fail2
    call check_regs
    pop  %r12
    dec  %r12d
    jnz  storm
    cmpl $10, count(%rip)
    jb   fail6a

    # --- 3. やり直し (wait4) ---
    mov  count(%rip), %eax
    mov  %eax, count0(%rip)
    mov  $0x2000002, %eax      # fork
    mov  %rcx, %r10
    syscall
    jc   fail8
    test %edx, %edx
    jnz  child
    mov  %eax, cpid(%rip)
    rdtsc
    mov  %eax, t4lo(%rip)
    mov  %edx, t4hi(%rip)
    mov  cpid(%rip), %edi      # wait4(子, &st, 0, &rusage)
    lea  wst(%rip), %rsi
    xor  %edx, %edx
    lea  rusage(%rip), %rcx
    mov  $0x2000007, %eax
    mov  %rcx, %r10
    syscall
    jc   fail7
    cmp  cpid(%rip), %eax
    jne  fail7
    cmpl $0x500, wst(%rip)
    jne  fail7
    mov  count(%rip), %eax
    sub  count0(%rip), %eax
    cmp  $10, %eax             # 待つ間 (300 ms) にシグナルが来た
    jb   fail6b
    lea  msg_ok(%rip), %rsi
    mov  $9, %edx
    call puts_n
    xor  %edi, %edi
    jmp  out
child:
    xor  %edi, %edi            # select(0, NULL, NULL, NULL, &tv) で 300 ms
    xor  %esi, %esi
    xor  %edx, %edx
    xor  %ecx, %ecx
    lea  tv300(%rip), %r8
    mov  $0x200005d, %eax
    mov  %rcx, %r10
    syscall
    jnc  1f
    cmp  $4, %eax              # EINTR (子にもタイマーは残らないが念のため): もう一度
    je   child
    mov  $9, %edi              # select が誤りを返した (親の wait4 の st が 5 << 8 にならず 7 になる)
    jmp  out
1:
    mov  $5, %edi
    jmp  out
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
    jmp  out
fail6a:                        # 調べるため: どちらの段か (a / b) とシグナルの数を出す
    lea  msg_6a(%rip), %rsi
    jmp  1f
fail6b:
    rdtsc                      # wait4 の長さ (100 万 rdtsc 単位) も出す
    shl  $32, %rdx
    or   %rdx, %rax
    mov  t4hi(%rip), %edx
    shl  $32, %rdx
    mov  t4lo(%rip), %ecx
    or   %rcx, %rdx
    sub  %rdx, %rax
    xor  %edx, %edx
    mov  $1000000, %ecx
    div  %rcx
    mov  %rax, dbg1(%rip)
    lea  msg_6b(%rip), %rsi
    mov  $4, %edx
    call puts_n
    mov  dbg1(%rip), %rax
    call put_dec
    lea  msg_sp(%rip), %rsi
    mov  $1, %edx
    call puts_n
    jmp  2f
1:
    mov  $4, %edx
    call puts_n
2:
    mov  count(%rip), %eax
    sub  count0(%rip), %eax
    call put_dec
    lea  msg_n+9(%rip), %rsi
    mov  $1, %edx
    call puts_n
fail6:
    mov  $6, %edi
    jmp  out
fail7:
    mov  $7, %edi
    jmp  out
fail8:
    mov  $8, %edi
out:
    mov  $0x2000001, %eax
    mov  %rcx, %r10
    syscall
    ud2

# 壊れないはずのレジスタと red zone と xmm (call の戻り番地は rsp の 1 つ下にあるので、印は 8 ずれて見える)
check_regs:
    mov  $0x1111111111111111, %rax
    cmp  %rax, %rbx
    mov  $20, %r11d
    jne  fail3c
    mov  $0x2222222222222222, %rax
    cmp  %rax, %rbp
    mov  $21, %r11d
    jne  fail3c
    mov  $0x3333333333333333, %rax
    cmp  %rax, %rsi
    mov  $22, %r11d
    jne  fail3c
    cmp  $-1, %edi             # close の後は edi = -1
    je   2f
    mov  $0x4444444444444444, %rax
    cmp  %rax, %rdi
    mov  $23, %r11d
    jne  fail3c
2:
    mov  $0x5555555555555555, %rax
    cmp  %rax, %r8
    mov  $24, %r11d
    jne  fail3c
    mov  $0x6666666666666666, %rax
    cmp  %rax, %r9
    mov  $25, %r11d
    jne  fail3c
    mov  $0xbbbbbbbbbbbbbbbb, %rax
    cmp  %rax, %r10
    mov  $26, %r11d
    jne  fail3c
    mov  $0x7777777777777777, %rax
    cmp  %rax, %r12
    mov  $27, %r11d
    jne  fail3c
    mov  $0x8888888888888888, %rax
    cmp  %rax, %r13
    mov  $28, %r11d
    jne  fail3c
    mov  $0x9999999999999999, %rax
    cmp  %rax, %r14
    mov  $29, %r11d
    jne  fail3c
    mov  $0xaaaaaaaaaaaaaaaa, %rax
    cmp  %rax, %r15
    mov  $30, %r11d
    jne  fail3c
    # red zone: 呼んだ側の rsp (= 今の rsp + 8) の下 128 バイト。いちばん下の 1 つは call の戻り番地で上書きされる
    mov  $16, %ecx
1:
    lea  (%rcx,%rcx,2), %rax
    shl  $40, %rax
    add  %rcx, %rax
    lea  8(%rsp), %rdx
    neg  %rcx
    cmp  %rax, (%rdx,%rcx,8)
    jne  fail4c
    neg  %rcx
    dec  %ecx
    cmp  $1, %ecx
    jne  1b
    movq %xmm0, %rax
    cmp  %rax, %rbx
    jne  fail5c
    movq %xmm1, %rax
    cmp  %rax, %rbp
    jne  fail5c
    movq %xmm2, %rax
    cmp  %rax, %rsi
    jne  fail5c
    movq %xmm4, %rax
    cmp  %rax, %r8
    jne  fail5c
    movq %xmm5, %rax
    cmp  %rax, %r9
    jne  fail5c
    mov  $0x4444444444444444, %rax
    movq %xmm3, %rdx
    cmp  %rax, %rdx
    jne  fail5c
    ret
fail3c:
    # 20 + 何番目のレジスタか (rbx rbp rsi rdi r8 r9 r10 r12 r13 r14 r15)。調べるため r10 と rcx の値も出す
    mov  %r11d, failcode(%rip)
    mov  %rcx, dbg1(%rip)
    mov  %r10, %rax
    call put_dec
    lea  msg_sp(%rip), %rsi
    mov  $1, %edx
    call puts_n
    mov  dbg1(%rip), %rax
    call put_dec
    lea  msg_n+9(%rip), %rsi
    mov  $1, %edx
    call puts_n
    mov  failcode(%rip), %edi
    jmp  out
fail4c:
    add  $16, %rsp
    jmp  fail4
fail5c:
    add  $16, %rsp
    jmp  fail5

# rsi の edx バイトを標準出力に
puts_n:
    mov  $1, %edi
    mov  $0x2000004, %eax
    mov  %rcx, %r10
    syscall
    ret

# rax を 10 進で出す
put_dec:
    lea  decbuf+24(%rip), %rsi
    mov  $10, %ecx
1:
    xor  %edx, %edx
    div  %rcx
    add  $'0', %dl
    dec  %rsi
    mov  %dl, (%rsi)
    test %rax, %rax
    jnz  1b
    lea  decbuf+24(%rip), %rdx
    sub  %rsi, %rdx
    jmp  puts_n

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
    mov  %rcx, %r10
    syscall
    ud2

.data
msg_ns:
    .ascii "sys-cyc="
msg_n:
    .ascii " n=200000\n"
msg_6a:
    .ascii "6a: "
msg_6b:
    .ascii "6b: "
msg_sp:
    .ascii " "
msg_ok:
    .ascii "sysok-42\n"
.p2align 4
dbg1:
    .quad 0
failcode:
    .long 0
pid:
    .long 0
cpid:
    .long 0
count:
    .long 0
count0:
    .long 0
t4lo:
    .long 0
t4hi:
    .long 0
wst:
    .long 0, 0
.p2align 3
act:                           # struct __sigaction: handler, tramp, mask, flags (SA_RESTART = 2)
    .quad 0
    .quad 0
    .long 0
    .long 2
itv:                           # struct itimerval: interval {sec, usec}, value {sec, usec}
    .quad 0, 1000
    .quad 0, 1000
tv300:
    .quad 0, 300000
decbuf:
    .space 24
rusage:
    .space 256
