#!/bin/bash
# SPDX-License-Identifier: MIT
# cpuload を SDK なしで作る (MSYS2 の clang と ld64.lld。tools/userland/kextload/build.sh と同じ形)。
#   bash tools/perf/ubench/build-cpuload.sh [出力]      (既定 build/cpuload/ubench。run-guest.ps1 の -Bin に build/cpuload を渡す)
# run-guest.ps1 は -Bin の中の「ubench」を /apple/ubench として走らせるので、その名前で置く
set -eu
D=$(cd "$(dirname "$0")" && pwd)
OUT=${1:-build/cpuload/ubench}
mkdir -p "$(dirname "$OUT")"
clang -target x86_64-apple-macos15 -O2 -DCPULOAD_NOSDK -fno-builtin -fno-stack-protector -Wall -c "$D/cpuload.c" -o "$OUT.o"
ld64.lld -arch x86_64 -platform_version macos 15.0 15.0 -e _main "$OUT.o" -o "$OUT" "$D/libSystem-cpuload.tbd" \
	-syslibroot /nonexistent
echo "cpuload: $OUT"
