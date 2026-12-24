#!/bin/bash
# インタプリタの速い道 (src/a64/simd.c と interp.c の「速い道」) を、1 要素ずつの元のコードと突き合わせる (tests/a64/fast.c)。
#   PATH=/opt/bin:/usr/bin bash tests/a64/fast.sh [bench]     1 プロセスあたりの回数は A64_FAST_N (万回、既定 400)、プロセスの数は A64_FAST_P (既定 16)、種は A64_FAST_SEED (既定 0)
# 元のコードは、同じソースを A64_SLOW で作ったもの。A64_REF=<コミット> なら、その版の interp.c と simd.c を使う (元のコードを変えていないことも確かめる)
set -u
cd "$(dirname "$0")/../.."
B=build/a64/fast
mkdir -p $B/ref
CC=x86_64-w64-mingw32-gcc
W="-std=gnu11 -Wall -Wextra -Wno-unused-parameter -D__USE_MINGW_ANSI_STDIO=1"
RN="-DA64_SLOW -Da64_step=ref_a64_step -Da64_simd=ref_a64_simd -Da64_run=ref_a64_run -Da64_init=ref_a64_init -Da64_cond=ref_a64_cond -Da64_bitmask=ref_a64_bitmask"
if [ -n "${A64_REF:-}" ]; then
	for f in interp.c simd.c a64.h fp.h; do git show "$A64_REF:src/a64/$f" >$B/ref/$f || exit 1; done
	R=$B/ref
else
	R=src/a64
fi
$CC $W -O2 -g -mcx16 $RN -c $R/interp.c -o $B/ref-interp.o &&
	$CC $W -O2 -g -mfma -msse4.1 -frounding-math -Wno-unused-function $RN -c $R/simd.c -o $B/ref-simd.o &&
	$CC $W -O2 -g -mcx16 -DA64_FAST_TEST -c src/a64/interp.c -o $B/interp.o &&
	$CC $W -O2 -g -mfma -msse4.1 -frounding-math -Wno-unused-function -DA64_FAST_TEST -c src/a64/simd.c -o $B/simd.o &&
	$CC $W -O2 -g -mbmi2 -mfma tests/a64/fast.c $B/interp.o $B/simd.o $B/ref-interp.o $B/ref-simd.o -o $B/fast.exe || { echo "ビルドに失敗"; exit 1; }
if [ "${1:-}" = bench ]; then
	$B/fast.exe bench
	exit
fi
N=${A64_FAST_N:-400} P=${A64_FAST_P:-16} S=${A64_FAST_SEED:-0} bad=0
rm -f $B/out*.txt
# 種ごとに 1 つのプロセス。1/4 はでたらめな命令、1/4 は新しい CPU の命令 (SHA-NI、VSHA512、VNNI-INT8、GFNI) が無いふりをする形
for ((k = 1; k <= P; k++)); do
	case $((k % 4)) in
	0) a="word $((S + k)) $N" ;;
	1) a="rand $((S + k)) $N 0x3" ;; # FF_READY | FF_BASE。interp.c の方は、CRC32 だけ
	*) a="rand $((S + k)) $N" ;;
	esac
	{ $B/fast.exe $a; echo "終わりの値 $?"; } >$B/out$k.txt 2>&1 &
done
{ $B/fast.exe fault; echo "終わりの値 $?"; } >$B/out0.txt 2>&1 &
wait
for ((k = 0; k <= P; k++)); do
	grep -q "^終わりの値 0\$" $B/out$k.txt || { bad=1; head -40 $B/out$k.txt; }
	grep "違い" $B/out$k.txt
done
[ $bad = 0 ] && echo "PASS fast" || echo "FAIL fast"
exit $bad
