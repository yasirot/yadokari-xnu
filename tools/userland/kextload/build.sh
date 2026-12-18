#!/bin/bash
# kextload を作る (macOS の Mach-O。共有キャッシュの libSystem を使う)。
#   bash tools/userland/kextload/build.sh [出力] [arch]      (MSYS2 の clang と ld64.lld。kextls と同じ)
#   arch は x86_64 (既定) か arm64 (arm64 の kext の試験で、ARM のプロセスとして動かす。tests/a64/kext.ps1)
set -eu
D=$(cd "$(dirname "$0")" && pwd)
OUT=${1:-build/xnu-boot/kextload}
ARCH=${2:-x86_64}
mkdir -p "$(dirname "$OUT")"
clang -target $ARCH-apple-macos15 -O2 -c "$D/kextload.c" -o "$OUT.o" -fno-builtin -Wall
sed "s/x86_64-macos/$ARCH-macos/g" "$D/libSystem.tbd" >"$OUT.tbd"
ld64.lld -arch $ARCH -platform_version macos 15.0 15.0 -e _main "$OUT.o" -o "$OUT" "$OUT.tbd" \
	-syslibroot /nonexistent
echo "kextload: $OUT"
