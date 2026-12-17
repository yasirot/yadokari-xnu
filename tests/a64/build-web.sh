#!/bin/bash
# tests/a64/webbench.c の arm64 版 (/apple/webbench) と x86_64 版 (/apple/x_webbench) を作る (MSYS2 の bash で)。N=recyc AR=arm64 OPT=-O1 なら recyc
# JIT の許可を付けたもの: python tests/a64/entsign.py build/a64/sys/bin/webbench build/a64/sys/bin/wbjit com.apple.security.cs.allow-jit dynamic-codesigning
set -eu
cd "$(dirname "$0")/../.."; mkdir -p build/a64/tbd build/a64/sys/bin; O=build/a64; B=$O/sys/bin
N=${N:-webbench}
for A in ${AR:-arm64 x86_64}; do
P=$B/$N; [ $A = x86_64 ] && P=$B/x_$N
clang -target $A-apple-macos13 ${OPT:--O2} -fno-stack-protector -fno-builtin -Wall -Wno-incompatible-pointer-types -c tests/a64/$N.c -o $O/webbench-$A.o
syms='_printf, _snprintf, _dlopen, _dlsym, _dlerror, _clock_gettime_nsec_np, _strcmp, _memcpy, _memset, _malloc, _fflush'
cat >$O/tbd/wb-$A.tbd <<EOF
--- !tapi-tbd
tbd-version: 4
targets: [ $A-macos ]
install-name: '/usr/lib/libSystem.B.dylib'
exports:
  - targets: [ $A-macos ]
    symbols: [ dyld_stub_binder, $syms, _mmap, _mprotect, _sys_icache_invalidate, _sigsetjmp, _siglongjmp, _sigaction, _atoi, _exit ]
...
EOF
ld64.lld -arch $A -platform_version macos 13.0 13.0 -adhoc_codesign $O/webbench-$A.o $O/tbd/wb-$A.tbd -o $P
done
ls -l $B/$N