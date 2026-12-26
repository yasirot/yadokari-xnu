#!/bin/bash
# SPDX-License-Identifier: MIT
# jointest、fedist、keeptest を SDK なしで作る (build-cpuload.sh と同じ形)。run-guest.ps1 の -Bin に build/<名前> を渡す
#   bash tools/perf/ubench/build-jointest.sh      (build/<名前>/ubench)
set -eu
D=$(cd "$(dirname "$0")" && pwd)
for n in jointest fedist keeptest; do
	OUT=build/$n/ubench
	mkdir -p "$(dirname "$OUT")"
	clang -target x86_64-apple-macos15 -O2 -fno-builtin -fno-stack-protector -Wall -c "$D/$n.c" -o "$OUT.o"
	ld64.lld -arch x86_64 -platform_version macos 15.0 15.0 -e _main "$OUT.o" -o "$OUT" "$D/libSystem-cpuload.tbd" \
		-syslibroot /nonexistent
	echo "$n: $OUT"
done
