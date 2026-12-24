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
# インタプリタの速い道 (まとめて計算する所) を、1 要素ずつの元のコードと突き合わせる (数秒)
A64_FAST_N=${A64_FAST_N:-100} bash tests/a64/fast.sh >$B/fast.txt 2>&1 || { bad=1; cat $B/fast.txt; }
tail -1 $B/fast.txt
# 止まり方と、でたらめな命令。未定義の動作 (大きすぎるシフト、配列の外) があればその場で止まる組で
$CC $W -O1 -g -mcx16 -mfma -msse4.1 -frounding-math -Wno-unused-function -fsanitize=undefined -fno-sanitize=alignment,null,nonnull-attribute -fsanitize-undefined-trap-on-error \
	tests/a64/a64test.c src/a64/interp.c src/a64/simd.c $B/jit.o $B/aot.o $B/cases-native.o $B/ops-native.o -o $B/a64fuzz.exe && $B/a64fuzz.exe --stops "${A64_FUZZ:-3000000}" || { echo "NG --stops: 終わりの値 $?"; bad=1; }
# 組ごとに別々のプロセスで並べて走らせる (試すものは前と同じ。出力は組の順にまとめて出す)
variant() {
	local v=$1 bad=0 o cpu f
	set -- $v
	o=$B/cases-$1-${2%%+*}
	case $2 in
	generic*) cpu="-march=armv8.5-a+nolse+${2#*+} -mno-outline-atomics" ;; # LSE の無い形 (LDXR / STXR)
	*) cpu="-mcpu=$2" ;;
	esac
	for f in cases ops; do
		[ $f = ops ] && cpu=-mcpu=apple-m1 # 命令を名指しするので、どの組でも M1
		clang -target aarch64-none-elf $cpu -$1 -ffreestanding -fno-math-errno -fno-stack-protector -fwrapv -fno-strict-aliasing -ffp-contract=off \
			-mbranch-protection=standard -w -c tests/a64/$f.c -o $o-$f.o || { echo "arm64 のビルドに失敗: $v $f"; return 1; }
	done
	ld.lld -m aarch64elf -Ttext=0x200000000 -e 0 $o-cases.o $o-ops.o -o $o.elf || { echo "arm64 のビルドに失敗: $v"; return 1; }
	$B/a64test.exe $o.elf "${A64_ROUNDS:-300}" "${A64_ONLY:-}" || bad=1
	A64_JIT=262144 $B/a64test.exe $o.elf "${A64_ROUNDS:-300}" "${A64_ONLY:-}" || bad=1
	# 先に変換する道具の形: ページをまとめて 1 つのブロックに (中の分岐は作る時に結ぶ)。ゲストの番地は基点から作る (A64_BB。まとめるだけの形は、下の 7 / 40 / 150 の組で)
	A64_JIT=262144 A64_PM=1 A64_BB=1 $B/a64test.exe $o.elf "${A64_ROUNDS:-300}" "${A64_ONLY:-}" || bad=1
	return $bad
}
vs=("O0 apple-m1" "O1 apple-m1" "O2 apple-m1" "O3 apple-m1" "Os apple-m1" "O2 generic+aes+sha2+sha3+dotprod+fp16+fp16fml+fcma")
for k in "${!vs[@]}"; do { variant "${vs[$k]}"; echo $? >$B/v$k.rc; } >$B/v$k.txt 2>&1 & done
wait
for k in "${!vs[@]}"; do cat $B/v$k.txt; [ "$(cat $B/v$k.rc)" = 0 ] || bad=1; done
# まとめる命令の数を小さくして、数の限りで切る道 (入口の手前で切る、切った先への分岐は後でつなぐ、続きは次のブロック) を通す
for m in 7 40 150; do for c in O2 O0; do
	{ A64_JIT=262144 A64_PM=$m $B/a64test.exe $B/cases-$c-apple-m1.elf "${A64_ROUNDS:-300}" "${A64_ONLY:-}"; echo $? >$B/m$m$c.rc; } >$B/m$m$c.txt 2>&1 &
done; done
wait
for m in 7 40 150; do for c in O2 O0; do cat $B/m$m$c.txt; [ "$(cat $B/m$m$c.rc)" = 0 ] || bad=1; done; done
# JIT: でたらめな命令の並びを、インタプリタと突き合わせる
# 終わりの値も書く: 何も出さずに落ちた時 (2026-12-19 に 1 回あった。出力が空で、同じ種をやり直しても出ない) に、落ち方が分かるように
for s in 1 2 3 4; do { $B/a64test.exe --diff "${A64_DIFF:-1000000}" $s; echo "終わりの値 $?"; } >$B/diff$s.txt 2>&1 & done
# 5、6 は、まとめた形で (並びの中の分岐の先を入口に。フォルトの時の pc とフラグも、この形で突き合わせる)
{ A64_PM=1 $B/a64test.exe --diff "${A64_DIFF:-1000000}" 5; echo "終わりの値 $?"; } >$B/diff5.txt 2>&1 &
{ A64_PM=1 A64_BB=1 $B/a64test.exe --diff "${A64_DIFF:-1000000}" 6; echo "終わりの値 $?"; } >$B/diff6.txt 2>&1 & # ゲストの番地を基点から作る形
wait
for s in 1 2 3 4 5 6; do grep -v "^終わりの値 0\$" $B/diff$s.txt | tail -1; grep -q "違い 0\$" $B/diff$s.txt && grep -q "^終わりの値 0\$" $B/diff$s.txt || { head -20 $B/diff$s.txt; bad=1; }; done
e=$B/cases-O2-apple-m1.elf
# 置き場を使い切った時 (残りはインタプリタで走る)。コードが小さくなり 256 KB では足りるようになった (2026-12-19、つなぐ口を 17 → 7 バイト)
A64_JIT=192 $B/a64test.exe $e 100 >$B/full.txt || bad=1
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
# ページをまとめた形の AOT: 作る、使う (まとめずに走るプロセスが読む。道具が作ったものを ydkproc が読むのと同じ)
rm -f $B/tp.aot
A64_JIT=262144 A64_PM=1 A64_AOT=$B/tp.aot $B/a64test.exe $e 100 || bad=1
A64_JIT=262144 A64_AOT=$B/tp.aot $B/a64test.exe $e 100 >$B/aotp.txt || bad=1
cat $B/aotp.txt; set -- $(sed -n "s/.*ブロック \([0-9]*\) (うち AOT から \([0-9]*\)).*/\1 \2/p" $B/aotp.txt)
[ "$2" -ge $(($1 - 3)) ] || { echo "NG まとめた形の AOT が使われていない"; bad=1; }
# 共有キャッシュの分のファイルの形 (鍵は UUID とページの番号。元のページの写しが無い): 作る、使う、a64.aot と一緒に使う (そのページは a64.aot に書かない)
aotn() { cat $1; set -- $(sed -n "s/.*ブロック \([0-9]*\) (うち AOT から \([0-9]*\)).*AOT に書いたページ \([0-9]*\).*/\1 \2 \3/p" $1); nb=$1; na=$2; nw=$3; }
rm -f $B/td.aot $B/td2.aot $B/td3.aot
A64_JIT=262144 A64_PM=1 A64_DSC_OUT=$B/td.aot $B/a64test.exe $e 100 || bad=1
A64_JIT=262144 A64_DSC=$B/td.aot $B/a64test.exe $e 100 >$B/dsc.txt || bad=1
aotn $B/dsc.txt; [ "$na" -ge $(($nb - 3)) ] || { echo "NG 共有キャッシュの分のファイルが使われていない"; bad=1; }
A64_JIT=262144 A64_DSC=$B/td.aot A64_AOT=$B/td2.aot $B/a64test.exe $e 100 >$B/dsc.txt || bad=1
aotn $B/dsc.txt; [ "$na" -ge $(($nb - 3)) -a "$nw" -le 2 ] || { echo "NG 共有キャッシュの分のページを a64.aot に書いた"; bad=1; }
# BL だけの深い呼び出し: この形は、戻り番地の積みすぎを呼ばれる入口で見る (jit.c の ras_check)。受けた数が 0 なら、見ていない
rasn() { sed -n "s/.*戻り番地の積みすぎ \([0-9]*\).*/\1/p" $1; }
A64_JIT=262144 A64_PM=1 A64_BB=1 $B/a64test.exe $e 30 i_deepbl >$B/deep.txt || bad=1
[ "$(rasn $B/deep.txt)" -gt 0 ] || { echo "NG 呼ばれる入口で積みすぎを見ていない (まとめた形)"; bad=1; }
A64_JIT=262144 A64_DSC=$B/td.aot $B/a64test.exe $e 30 i_deepbl >$B/deep.txt || bad=1
[ "$(rasn $B/deep.txt)" -gt 0 ] || { echo "NG 呼ばれる入口で積みすぎを見ていない (共有キャッシュの分のファイルから)"; bad=1; }
# 使ってはいけないもの: 違う UUID、ページの中身のハッシュが違う (1 ページだけ使わない)、塊が壊れている、作りかけ (見出しの印が無い)
A64_JIT=262144 A64_DSC=$B/td.aot A64_DSC_UUID=1 $B/a64test.exe $e 100 >$B/dsc.txt || bad=1
aotn $B/dsc.txt; [ "$na" = 0 ] || { echo "NG 違う UUID のファイルを使っている"; bad=1; }
A64_JIT=262144 A64_DSC=$B/td.aot $B/a64test.exe $e 100 >$B/dsc.txt || bad=1
aotn $B/dsc.txt; all=$na
python - $B/td.aot $B/td3.aot <<"EOF"
import sys
d = bytearray(open(sys.argv[1], "rb").read())
np = int.from_bytes(d[20:24], "little")
ix = [int.from_bytes(d[4096 + 4 * k:4100 + 4 * k], "little") * 64 for k in range(np)]
ix = [o for o in ix if o]
assert len(ix) >= 3, ix
d[ix[0] + 32] ^= 1                                        # 1 つ目の塊: 中身のハッシュ (鍵) を変える
size = int.from_bytes(d[ix[1] + 4:ix[1] + 8], "little")
d[ix[1] + size - 9] ^= 0x40                               # 2 つ目の塊: コードの終わりのあたりを壊す
open(sys.argv[1], "wb").write(d)
d[0:8] = bytes(8)                                         # 作りかけ
open(sys.argv[2], "wb").write(d)
EOF
A64_JIT=262144 A64_DSC=$B/td.aot $B/a64test.exe $e 100 >$B/dsc.txt || bad=1
aotn $B/dsc.txt; [ "$na" -gt 0 -a "$na" -lt "$all" -a "$nb" -gt $(($na + 20)) ] || { echo "NG 壊したものを使っている (共有キャッシュの分)"; bad=1; }
A64_JIT=262144 A64_DSC=$B/td3.aot $B/a64test.exe $e 100 >$B/dsc.txt || bad=1
aotn $B/dsc.txt; [ "$na" = 0 ] || { echo "NG 作りかけのファイルを使っている"; bad=1; }
# direct map の形 (PAGE_EXECUTE_READ で直に写す。リロケーション・コピー・表登録無し): 作る、使う、除外ページ (TBFIX 模擬)、深い呼び出し (rasfull)、違う UUID、inval
rm -f $B/tdm.dmaot $B/tdms.dmaot
dmn() { cat $1; set -- $(sed -n "s/.*ブロック \([0-9]*\) (うち AOT から \([0-9]*\))、direct map \([0-9]*\).*/\1 \2 \3/p" $1); nb=$1; na=$2; dm=$3; }
A64_JIT=262144 A64_PM=1 A64_DMAP_OUT=$B/tdm.dmaot $B/a64test.exe $e 1 || bad=1
A64_JIT=262144 A64_DMAP=$B/tdm.dmaot $B/a64test.exe $e 100 >$B/dmap.txt || bad=1
dmn $B/dmap.txt; [ "$dm" -gt 0 -a "$nb" -le 3 ] || { echo "NG direct map が使われていない (nb=$nb dm=$dm)"; bad=1; }
# 1 ページ除外 (TBFIX 模擬): 除外ページへの S_callmiss / S_miss と、jit_base → dmap の trampoline 結合を通す
A64_JIT=262144 A64_PM=1 A64_DMAP_SKIP=1 A64_DMAP_OUT=$B/tdms.dmaot $B/a64test.exe $e 1 || bad=1
A64_JIT=262144 A64_DMAP=$B/tdms.dmaot $B/a64test.exe $e 100 >$B/dmaps.txt || bad=1
dmn $B/dmaps.txt; [ "$dm" -gt 0 -a "$nb" -ge 1 ] || { echo "NG direct map 除外ページの道を通っていない (nb=$nb dm=$dm)"; bad=1; }
# BL だけの深い呼び出し: direct map の中での戻り番地の積みすぎ例外 (a64_jit_priv → jit_loc_at → a64_dmap_loc)
A64_JIT=262144 A64_DMAP=$B/tdm.dmaot $B/a64test.exe $e 30 i_deepbl >$B/dmdeep.txt || bad=1
[ "$(rasn $B/dmdeep.txt)" -gt 0 ] || { echo "NG direct map で積みすぎを見ていない"; bad=1; }
# 違う UUID は断る
A64_JIT=262144 A64_DMAP=$B/tdm.dmaot A64_DSC_UUID=1 $B/a64test.exe $e 30 >$B/dmapu.txt || bad=1
dmn $B/dmapu.txt; [ "$dm" = 0 ] || { echo "NG 違う UUID の direct map を使っている"; bad=1; }
# 実行中の書き換え (a64_jit_inval) で direct map を安全に切って通常 JIT に戻る
A64_JIT=262144 A64_DMAP=$B/tdm.dmaot A64_DMAP_INVAL=1 $B/a64test.exe $e 30 >$B/dmapi.txt || bad=1
dmn $B/dmapi.txt; [ "$dm" -gt 0 -a "$nb" -gt 10 ] || { echo "NG direct map の inval が効いていない (nb=$nb dm=$dm)"; bad=1; }
# 単体バイナリ (kind=2、dyld など) の direct map: 作成、実行、深い呼び出し (rasfull)、違う UUID 拒否、inval
rm -f $B/tdmb.dmaot
A64_JIT=262144 A64_PM=1 A64_BMAP_OUT=$B/tdmb.dmaot $B/a64test.exe $e 1 || bad=1
A64_JIT=262144 A64_BMAP=$B/tdmb.dmaot $B/a64test.exe $e 100 >$B/bmap.txt || bad=1
dmn $B/bmap.txt; [ "$dm" -gt 0 -a "$nb" -le 3 ] || { echo "NG direct map (bin) が使われていない (nb=$nb dm=$dm)"; bad=1; }
A64_JIT=262144 A64_BMAP=$B/tdmb.dmaot $B/a64test.exe $e 30 i_deepbl >$B/bmdeep.txt || bad=1
[ "$(rasn $B/bmdeep.txt)" -gt 0 ] || { echo "NG direct map (bin) で積みすぎを見ていない"; bad=1; }
A64_JIT=262144 A64_BMAP=$B/tdmb.dmaot A64_DSC_UUID=1 $B/a64test.exe $e 30 >$B/bmapu.txt || bad=1
dmn $B/bmapu.txt; [ "$dm" = 0 ] || { echo "NG 違う UUID の direct map (bin) を使っている"; bad=1; }
A64_JIT=262144 A64_BMAP=$B/tdmb.dmaot A64_DMAP_INVAL=1 $B/a64test.exe $e 30 >$B/bmapi.txt || bad=1
dmn $B/bmapi.txt; [ "$dm" -gt 0 -a "$nb" -gt 10 ] || { echo "NG direct map (bin) の inval が効いていない (nb=$nb dm=$dm)"; bad=1; }
# ふつうのプログラム (kind 3。基点をビューの前から rip の差で読む) と、iOS シミュレーターの共有キャッシュ (kind 4。番地をそのまま書く): 作成、実行、深い呼び出し、違う UUID、inval
for fx in "" 1; do
	n=img$fx; [ -n "$fx" ] && export A64_FIXED=1
	rm -rf $B/tdmi$fx; mkdir -p $B/tdmi$fx/img
	A64_JIT=262144 A64_PM=1 A64_IMAP_OUT=$B/tdmi$fx $B/a64test.exe $e 1 || bad=1
	A64_JIT=262144 A64_IMAP=$B/tdmi$fx $B/a64test.exe $e 100 >$B/imap.txt || bad=1
	dmn $B/imap.txt; [ "$dm" -gt 0 -a "$nb" -le 3 ] || { echo "NG direct map ($n) が使われていない (nb=$nb dm=$dm)"; bad=1; }
	A64_JIT=262144 A64_IMAP=$B/tdmi$fx $B/a64test.exe $e 30 i_deepbl >$B/imdeep.txt || bad=1
	[ "$(rasn $B/imdeep.txt)" -gt 0 ] || { echo "NG direct map ($n) で積みすぎを見ていない"; bad=1; }
	A64_JIT=262144 A64_IMAP=$B/tdmi$fx A64_DSC_UUID=1 $B/a64test.exe $e 30 >$B/imapu.txt || bad=1
	dmn $B/imapu.txt; [ "$dm" = 0 ] || { echo "NG 違う UUID の direct map ($n) を使っている"; bad=1; }
	A64_JIT=262144 A64_IMAP=$B/tdmi$fx A64_DMAP_INVAL=1 $B/a64test.exe $e 30 >$B/imapi.txt || bad=1
	dmn $B/imapi.txt; [ "$dm" -gt 0 -a "$nb" -gt 10 ] || { echo "NG direct map ($n) の inval が効いていない (nb=$nb dm=$dm)"; bad=1; }
done
unset A64_FIXED
[ $bad = 0 ] && echo "PASS a64" || echo "FAIL a64"
exit $bad
