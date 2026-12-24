#!/bin/bash
# JIT の速さを、前の版と比べる (tests/a64/jitbench.c、kern.c)。
#   PATH=/opt/bin:/usr/bin bash tests/a64/jitbench.sh [前のコミット (既定 HEAD)] [CPU のマスク (既定 1)]
# インタプリタ (interp.c、simd.c) は、どちらも今のもの。計算の答え (出したメモリのハッシュ) が違えば NG
set -u
cd "$(dirname "$0")/../.."
B=build/a64/jb
REV=${1:-HEAD} CPU=${2:-1}
mkdir -p $B/old
CC=x86_64-w64-mingw32-gcc
W="-std=gnu11 -Wall -Wextra -Wno-unused-parameter -D__USE_MINGW_ANSI_STDIO=1"
for f in jit.c jit.h jit_int.h jit_asm.h jit_simd.h a64.h; do git show "$REV:src/a64/$f" >$B/old/$f || exit 1; done
$CC $W -O2 -g -mcx16 -c src/a64/interp.c -o $B/interp.o 2>/dev/null &&
	$CC $W -O2 -g -mfma -msse4.1 -frounding-math -Wno-unused-function -c src/a64/simd.c -o $B/simd.o &&
	$CC $W -O2 -g -c src/a64/jit.c -o $B/jit-new.o &&
	$CC $W -O2 -g -c $B/old/jit.c -o $B/jit-old.o &&
	$CC $W -O2 -g -Wno-unused-function -c src/a64/aot.c -o $B/aot.o || { echo "ビルドに失敗"; exit 1; }
for v in old new; do $CC $W -O2 -g tests/a64/jitbench.c $B/interp.o $B/simd.o $B/jit-$v.o $B/aot.o -o $B/jb-$v.exe || exit 1; done
clang -target aarch64-none-elf -mcpu=apple-m1 -O2 -ffreestanding -fno-stack-protector -fno-math-errno -Wall -c tests/a64/kern.c -o $B/kern.o &&
	ld.lld -m aarch64elf -Ttext=0x200010000 --oformat binary -e 0 $B/kern.o -o $B/kern.bin || { echo "arm64 のビルドに失敗"; exit 1; }
for v in old new; do $B/jb-$v.exe $CPU $B/kern.bin >$B/$v.txt || { echo "走らせるのに失敗 ($v)"; exit 1; }; done
paste $B/old.txt $B/new.txt | tr -d '\r' | awk -F'\t' '
	$1 == "命令" { if (!h++) printf "%-24s %8s %8s %7s %7s %5s %5s\n", "ns / 命令、バイト / 命令", "前", "後", "前 B", "後 B", "渡%", "渡%"; printf "%-24s %8.2f %8.2f %7.1f %7.1f %5d %5d\n", $2, $3, $8, $4, $9, $5, $10 }
	$1 == "計算" { if (!g++) printf "\n%-34s %9s %9s %6s\n", "計算 (64 KB、μs)", "前", "後", "倍"; printf "%-34s %9.2f %9.2f %6.2f%s\n", $2, $3, $7, $3 / $7, $4 == $8 ? "" : "  NG 答えが違う"; bad += $4 != $8 }
	END { exit bad != 0 }'
