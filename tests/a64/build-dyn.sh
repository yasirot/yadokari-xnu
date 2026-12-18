#!/bin/bash
# libSystem (と、使うなら CoreFoundation) に動的に結ぶ arm64 の試験のプログラムを作る (MSYS2 の bash で)。SDK の代わりに、使う名前だけの .tbd を
# その場で書く (_CF と _kCF で始まる名前は CoreFoundation、ほかは libSystem)。署名は ld64.lld の付ける ad-hoc。出力は build/a64/sys/bin (dyn.ps1 が /apple として見せる)
#   A64_DYN='ttime tfsenum' bash tests/a64/build-dyn.sh で、作るものを選べる
set -eu
cd "$(dirname "$0")/../.."
O=build/a64; B=$O/sys/bin; mkdir -p $B $O/tbd
tbd() { # $1: 出力、$2: install-name、$3: 名前 (, で区切る)
cat >$1 <<EOF
--- !tapi-tbd
tbd-version: 4
targets: [ arm64-macos ]
install-name: '$2'
exports:
  - targets: [ arm64-macos ]
    symbols: [ $3 ]
...
EOF
}
for p in ${A64_DYN:-tstate cpuid recyc ttime tfsenum taudio}; do
clang -target arm64-apple-macos13 -O1 -fno-stack-protector -fno-builtin -Wall -c tests/a64/$p.c -o $O/$p.o
all=$(llvm-nm -u $O/$p.o | sed 's/^ *U *//; s/ *$//' | tr -d '\r')
cf=$(echo "$all" | grep -E '^_k?CF' | tr '\n' ',' | sed 's/,$//; s/,/, /g' || true)
sys=$(echo "$all" | grep -vE '^_k?CF' | tr '\n' ',' | sed 's/,$//; s/,/, /g' || true)
tbd $O/tbd/libSystem.tbd /usr/lib/libSystem.B.dylib "dyld_stub_binder${sys:+, $sys}"
libs=$O/tbd/libSystem.tbd
if [ -n "$cf" ]; then tbd $O/tbd/CoreFoundation.tbd /System/Library/Frameworks/CoreFoundation.framework/Versions/A/CoreFoundation "$cf"; libs="$libs $O/tbd/CoreFoundation.tbd"; fi
ld64.lld -arch arm64 -platform_version macos 13.0 13.0 $O/$p.o $libs -o $B/$p
ls -l $B/$p
done
