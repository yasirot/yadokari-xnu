#!/bin/zsh
# exp/stage3/cmd-run.ps1 が /Volumes/ydk に置いて走らせる (12-12)。共有キャッシュの外の大きいコード (clang、swift-driver、
# swift-frontend) を何度も起こし、1 回ごとの壁時計の秒を /Volumes/ydk/out.txt に書く。1 回目は起動してから初めて (冷たい)。
# 入力は同じフォルダの ubench.c と bench-t.swift。終わったら done.txt
zmodload zsh/datetime
X=/Applications/Xcode.app/Contents/Developer
T=$X/Toolchains/XcodeDefault.xctoolchain/usr/bin
SDK=$X/Platforms/MacOSX.platform/Developer/SDKs/MacOSX.sdk
D=/Volumes/ydk
W=/tmp/ydkb.$$
mkdir -p $W
cp $D/ubench.c $D/bench-t.swift $W/
o=$D/out.txt
: > $o
run() {
	local name=$1; shift
	local t0=$EPOCHREALTIME
	"$@" >> $D/log.txt 2>&1
	local rc=$?
	local t1=$EPOCHREALTIME
	printf '%s %.3f rc=%d\n' $name $(( t1 - t0 )) $rc >> $o
}
# ubench (同じフォルダにあれば。12-13: macOS 全体の上での fork、spawn、fault の 1 回の µs を「ub 名前 µs」で out.txt に)
if [[ -f $D/ubench ]]; then
	cp $D/ubench $W/ubench && chmod +x $W/ubench
	$W/ubench getppid stat open_read mmap_anon fault munmap pthread fork posix_spawn 2>> $D/log.txt | while read -r a n c us; do
		# [[ ]] の中の < > は文字列の比べになるので、数の形は正規表現で見る (12-13 の sweep では <->.<-> で 1 行も出なかった)
		[[ $a == ubench: && $us =~ '^[0-9]+\.[0-9]+$' ]] && print "ub $n $us" >> $o
	done
fi
for i in 1 2 3 4 5 6 7 8; do run clang_version $T/clang --version; done
for i in 1 2 3 4 5 6; do run clang_O2 $T/clang -isysroot $SDK -O2 -c $W/ubench.c -o $W/u.o; done
for i in 1 2 3 4 5 6; do run swiftc_O $T/swiftc -sdk $SDK -O -c $W/bench-t.swift -o $W/t.o; done
rm -rf $W
echo done > $D/done.txt
sync
