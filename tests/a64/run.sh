#!/bin/bash
# arm64 のインタプリタ、JIT、AOT (src/a64) の答え合わせ (internal/design/arm64.md の段 0 と段 5)。
#   bash tools/build.sh test-a64        回数は A64_ROUNDS (既定 300)、名前の頭は A64_ONLY
# cases.c を arm64 (clang) でいくつかの最適化と CPU の組でビルドし、ネイティブ (gcc) の結果と比べる。
set -u
cd "$(dirname "$0")/../.."
B=build/a64
mkdir -p $B
CC=x86_64-w64-mingw32-gcc
W="-std=gnu11 -Wall -Wextra -Wno-unused-parameter -D__USE_MINGW_ANSI_STDIO=1"
$CC $W -O2 -g -mcx16 -c src/a64/interp.c -o $B/interp.o &&
	$CC $W -O2 -g -mfma -msse4.1 -frounding-math -Wno-unused-function -c src/a64/simd.c -o $B/simd.o &&
	$CC -std=gnu11 -O1 -mfma -msse4.1 -fwrapv -fno-strict-aliasing -ffp-contract=off -fno-builtin-memcpy -w -c tests/a64/cases.c -o $B/cases-native.o &&
	$CC -std=gnu11 -O1 -mfma -msse4.1 -frounding-math -fwrapv -fno-strict-aliasing -ffp-contract=off -w -c tests/a64/ops.c -o $B/ops-native.o &&
	$CC $W -O2 -g -c src/a64/jit.c -o $B/jit.o &&
	$CC $W -O2 -g -Wno-unused-function -c src/a64/aot.c -o $B/aot.o &&
	$CC $W -O1 -g tests/a64/a64test.c $B/interp.o $B/simd.o $B/jit.o $B/aot.o $B/cases-native.o $B/ops-native.o -o $B/a64test.exe || { echo "ビルドに失敗"; exit 1; }
bad=0
# 止まり方と、でたらめな命令。未定義の動作 (大きすぎるシフト、配列の外) があればその場で止まる組で
$CC $W -O1 -g -mcx16 -mfma -msse4.1 -frounding-math -Wno-unused-function -fsanitize=undefined -fno-sanitize=alignment,null,nonnull-attribute -fsanitize-undefined-trap-on-error \
	tests/a64/a64test.c src/a64/interp.c src/a64/simd.c $B/jit.o $B/aot.o $B/cases-native.o $B/ops-native.o -o $B/a64fuzz.exe && $B/a64fuzz.exe --stops "${A64_FUZZ:-3000000}" || bad=1
for v in "O0 apple-m1" "O1 apple-m1" "O2 apple-m1" "O3 apple-m1" "Os apple-m1" "O2 generic+aes+sha2+sha3+dotprod+fp16+fp16fml+fcma"; do
	set -- $v
	o=$B/cases-$1-${2%%+*}
	case $2 in
	generic*) cpu="-march=armv8.5-a+nolse+${2#*+} -mno-outline-atomics" ;; # LSE の無い形 (LDXR / STXR)
	*) cpu="-mcpu=$2" ;;
	esac
	for f in cases ops; do
		[ $f = ops ] && cpu=-mcpu=apple-m1 # 命令を名指しするので、どの組でも M1
		clang -target aarch64-none-elf $cpu -$1 -ffreestanding -fno-math-errno -fno-stack-protector -fwrapv -fno-strict-aliasing -ffp-contract=off \
			-mbranch-protection=standard -w -c tests/a64/$f.c -o $o-$f.o || { echo "arm64 のビルドに失敗: $v $f"; bad=1; continue 2; }
	done
	ld.lld -m aarch64elf -Ttext=0x200000000 -e 0 $o-cases.o $o-ops.o -o $o.elf || { echo "arm64 のビルドに失敗: $v"; bad=1; continue; }
	$B/a64test.exe $o.elf "${A64_ROUNDS:-300}" "${A64_ONLY:-}" || bad=1
	A64_JIT=262144 $B/a64test.exe $o.elf "${A64_ROUNDS:-300}" "${A64_ONLY:-}" || bad=1
done
# JIT: でたらめな命令の並びを、インタプリタと突き合わせる
for s in 1 2 3 4; do $B/a64test.exe --diff "${A64_DIFF:-1000000}" $s >$B/diff$s.txt 2>&1 & done
wait
for s in 1 2 3 4; do tail -1 $B/diff$s.txt; grep -q "違い 0\$" $B/diff$s.txt || { head -20 $B/diff$s.txt; bad=1; }; done
e=$B/cases-O2-apple-m1.elf
# 置き場を使い切った時 (残りはインタプリタで走る)
A64_JIT=256 $B/a64test.exe $e 100 >$B/full.txt || bad=1
cat $B/full.txt; grep -q "あふれ 0、" $B/full.txt && { echo "NG 置き場を使い切っていない"; bad=1; }
# AOT: 作る、使う (新しい変換が要らない)、壊れたもの (使わずに変換し直す)
rm -f $B/t.aot
A64_JIT=262144 A64_AOT=$B/t.aot $B/a64test.exe $e 100 || bad=1
A64_JIT=262144 A64_AOT=$B/t.aot $B/a64test.exe $e 100 >$B/aot.txt || bad=1
cat $B/aot.txt; set -- $(sed -n "s/.*ブロック \([0-9]*\) (うち AOT から \([0-9]*\)).*/\1 \2/p" $B/aot.txt)
[ "$2" -ge $(($1 - 3)) ] || { echo "NG AOT が使われていない"; bad=1; } # 試験のプログラム自身のページの分は毎回違う
python - $B/t.aot <<"EOF"
import random, sys
random.seed(5)
f = open(sys.argv[1], "r+b"); f.seek(24); used = int.from_bytes(f.read(8), "little"); f.seek(4096); slots = f.read(8 << 20)
lo = min(int.from_bytes(slots[k + 8:k + 16], "little") for k in range(0, len(slots), 16) if slots[k:k + 8] != bytes(8))
for k in range(12):  # 塊の中身 (8 ページのうちのいくつか)
    f.seek(random.randrange(lo, used)); f.write(bytes([random.randrange(256)]))
n = [k for k in range(0, len(slots), 16) if slots[k:k + 8] != bytes(8)]
f.seek(4096 + n[0] + 8); f.write((used + 64).to_bytes(8, "little"))  # 表の 1 つは終わりの先を指す
f.close()
EOF
A64_JIT=262144 A64_AOT=$B/t.aot $B/a64test.exe $e 100 >$B/aot.txt || bad=1
cat $B/aot.txt; set -- $(sed -n "s/.*ブロック \([0-9]*\) (うち AOT から \([0-9]*\)).*/\1 \2/p" $B/aot.txt)
[ "$2" -lt $(($1 - 20)) ] || { echo "NG 壊したものを使っている"; bad=1; }
[ $bad = 0 ] && echo "PASS a64" || echo "FAIL a64"
exit $bad
