#!/bin/bash
# libSystem に動的に結ぶ arm64 の試験のプログラムを作る (MSYS2 の bash で)。SDK の代わりに、使う名前だけの .tbd をその場で書く。
# 署名は ld64.lld の付ける ad-hoc。出力は build/a64/sys/bin (dyn.ps1 が /apple として見せる)
set -eu
cd "$(dirname "$0")/../.."
O=build/a64; B=$O/sys/bin; mkdir -p $B $O/tbd
for p in tstate cpuid recyc; do
clang -target arm64-apple-macos13 -O1 -fno-stack-protector -fno-builtin -Wall -c tests/a64/$p.c -o $O/$p.o
syms=$(llvm-nm -u $O/$p.o | sed 's/^ *U *//; s/ *$//' | tr -d '\r' | tr '\n' ',' | sed 's/,$//; s/,/, /g')
cat >$O/tbd/libSystem.tbd <<EOF
--- !tapi-tbd
tbd-version: 4
targets: [ arm64-macos ]
install-name: '/usr/lib/libSystem.B.dylib'
exports:
  - targets: [ arm64-macos ]
    symbols: [ dyld_stub_binder, $syms ]
...
EOF
ld64.lld -arch arm64 -platform_version macos 13.0 13.0 $O/$p.o $O/tbd/libSystem.tbd -o $B/$p
ls -l $B/$p
done
