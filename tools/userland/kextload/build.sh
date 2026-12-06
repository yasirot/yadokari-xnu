#!/bin/bash
# kextload を作る (macOS の x86_64 の Mach-O。共有キャッシュの libSystem を使う)。
#   bash tools/userland/kextload/build.sh [出力]      (MSYS2 の clang と ld64.lld。kextls と同じ)
set -eu
D=$(cd "$(dirname "$0")" && pwd)
OUT=${1:-build/xnu-boot/kextload}
mkdir -p "$(dirname "$OUT")"
clang -target x86_64-apple-macos15 -O2 -c "$D/kextload.c" -o "$OUT.o" -fno-builtin -Wall
ld64.lld -arch x86_64 -platform_version macos 15.0 15.0 -e _main "$OUT.o" -o "$OUT" "$D/libSystem.tbd" \
	-syslibroot /nonexistent
echo "kextload: $OUT"
