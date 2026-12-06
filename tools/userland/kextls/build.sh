#!/bin/bash
# kextls を作る (macOS の x86_64 の Mach-O。共有キャッシュの IOKit / CoreFoundation / libSystem を使う)。
#   bash tools/userland/kextls/build.sh [出力]      (MSYS2 の clang と ld64.lld。tools/build.sh と同じ道具)
# macOS の SDK は使わない。関数の宣言は kextls.c に、書き出しの一覧は *.tbd にある。
set -eu
D=$(cd "$(dirname "$0")" && pwd)
OUT=${1:-build/xnu-boot/kextls}
mkdir -p "$(dirname "$OUT")"
clang -target x86_64-apple-macos15 -O2 -c "$D/kextls.c" -o "$OUT.o" -fno-builtin -Wall
ld64.lld -arch x86_64 -platform_version macos 15.0 15.0 -e _main "$OUT.o" -o "$OUT" \
	"$D/libSystem.tbd" "$D/CoreFoundation.tbd" "$D/IOKit.tbd" -syslibroot /nonexistent
echo "kextls: $OUT"
