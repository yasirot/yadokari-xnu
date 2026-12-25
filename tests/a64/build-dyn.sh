#!/bin/bash
# 本物の SDK の見出しを使うなら A64_DYN_CFLAGS='-isysroot <MacOSX.sdk>'。
# libSystem (と、使うなら CoreFoundation) に動的に結ぶ arm64 の試験のプログラムを作る (MSYS2 の bash で)。SDK の代わりに、使う名前だけの .tbd を
# その場で書く (_CF と _kCF で始まる名前は CoreFoundation、ほかは libSystem)。署名は ld64.lld の付ける ad-hoc。出力は build/a64/sys/bin (dyn.ps1 が /apple として見せる)
#   A64_DYN='ttime tfsenum' bash tests/a64/build-dyn.sh で、作るものを選べる。A64_DYN_ARCH=x86_64 なら x86_64 のものを build/a64/x86_64 に作る
set -eu
cd "$(dirname "$0")/../.."
ARCH=${A64_DYN_ARCH:-arm64}
O=build/a64; B=$O/sys/bin; [ $ARCH = arm64 ] || B=$O/$ARCH; mkdir -p $B $O/tbd
tbd() { # $1: 出力、$2: install-name、$3: 名前 (, で区切る)
cat >$1 <<EOF
--- !tapi-tbd
tbd-version: 4
targets: [ $TT ]
install-name: '$2'
exports:
  - targets: [ $TT ]
    symbols: [ $3 ]
...
EOF
}
# iOS シミュレーターの形 (platform 7): A64_DYN_SIM=1
PV="macos 13.0 13.0"; TT=$ARCH-macos; CT=$ARCH-apple-macos13; [ -z "${A64_DYN_SIM:-}" ] || { PV="ios-simulator 17.0 17.0"; TT=$ARCH-ios-simulator; CT=$ARCH-apple-ios17.0-simulator; }
for p in ${A64_DYN:-tstate cpuid recyc ttime tfsenum taudio}; do
clang -target $CT -O1 -fno-stack-protector -fno-builtin -Wall ${A64_DYN_CFLAGS:-} -c tests/a64/$p.c -o $O/$p.o
all=$(llvm-nm -u $O/$p.o | sed 's/^ *U *//; s/ *$//' | tr -d '\r')
cf=$(echo "$all" | grep -E '^_k?CF' | tr '\n' ',' | sed 's/,$//; s/,/, /g' || true)
mfb=$(echo "$all" | grep -E '^_k?IOMobileFramebuffer' | tr '\n' ',' | sed 's/,$//; s/,/, /g' || true)
srf=$(echo "$all" | grep -E '^_k?IOSurface' | tr '\n' ',' | sed 's/,$//; s/,/, /g' || true)
iok=$(echo "$all" | grep -E '^_IO(Service|Object|Connect|Registry|Iterator|MasterPort|MainPort)' | tr '\n' ',' | sed 's/,$//; s/,/, /g' || true)
sys=$(echo "$all" | grep -vE '^_k?CF|^_k?IOMobileFramebuffer|^_k?IOSurface|^_IO(Service|Object|Connect|Registry|Iterator|MasterPort|MainPort)' | tr '\n' ',' | sed 's/,$//; s/,/, /g' || true)
tbd $O/tbd/libSystem.tbd /usr/lib/libSystem.B.dylib "dyld_stub_binder${sys:+, $sys}"
libs=$O/tbd/libSystem.tbd
if [ -n "$iok" ]; then tbd $O/tbd/IOKit.tbd /System/Library/Frameworks/IOKit.framework/Versions/A/IOKit "$iok"; libs="$libs $O/tbd/IOKit.tbd"; fi
if [ -n "$srf" ]; then tbd $O/tbd/IOSurface.tbd /System/Library/Frameworks/IOSurface.framework/Versions/A/IOSurface "$srf"; libs="$libs $O/tbd/IOSurface.tbd"; fi
if [ -n "$mfb" ]; then tbd $O/tbd/IOMobileFramebuffer.tbd /System/Library/PrivateFrameworks/IOMobileFramebuffer.framework/Versions/A/IOMobileFramebuffer "$mfb"; libs="$libs $O/tbd/IOMobileFramebuffer.tbd"; fi
if [ -n "$cf" ]; then tbd $O/tbd/CoreFoundation.tbd /System/Library/Frameworks/CoreFoundation.framework/Versions/A/CoreFoundation "$cf"; libs="$libs $O/tbd/CoreFoundation.tbd"; fi
ld64.lld -arch $ARCH -adhoc_codesign -platform_version $PV $O/$p.o $libs -o $B/$p
ls -l $B/$p
done
