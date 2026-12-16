#!/bin/zsh
# exp/stage3/soak-run.ps1 が /Volumes/ydk に置いて走らせる長時間の試験の仕事 (12-15)。
#   zsh /Volumes/ydk/soak.zsh <続ける秒> <1 周ごとに休む秒>
# 1 周: ビルド (clang -O2、swiftc -O)、シェル (fork と exec 300 回、find、tar)、アプリ (TextEdit、Calculator、Safari を開いて
# 閉じる)、休み。1 周ごとに out.txt へ 1 行 (各段の秒、rc、process の数、空きページ、swap)。30 分ごとに ps の全部を ps-<n>.txt へ。
# 共有フォルダのファイルは足すだけで消さない (todo の hostfs-unlink。開いたまま消したファイルが読めない)。作業は /tmp で。
zmodload zsh/datetime
DUR=${1:-7200}
IDLE=${2:-60}
X=/Applications/Xcode.app/Contents/Developer
T=$X/Toolchains/XcodeDefault.xctoolchain/usr/bin
SDK=$X/Platforms/MacOSX.platform/Developer/SDKs/MacOSX.sdk
D=/Volumes/ydk
W=/tmp/ydksoak.$$
mkdir -p $W
cp $D/ubench.c $D/bench-t.swift $W/
o=$D/out.txt
log=$D/log.txt
T0=$EPOCHREALTIME
print "start $(date '+%H:%M:%S') dur=$DUR idle=$IDLE" >> $o
# 1 段を走らせて秒を返す (変数 st に秒、rc に終わりの値)
step() {
	local t0=$EPOCHREALTIME
	"$@" >> $log 2>&1
	rc=$?
	st=$(printf '%.2f' $(( EPOCHREALTIME - t0 )))
}
build() {
	$T/clang -isysroot $SDK -O2 -c $W/ubench.c -o $W/u.o || return 1
	$T/swiftc -sdk $SDK -O -c $W/bench-t.swift -o $W/t.o -module-cache-path $W/mc || return 2
	rm -f $W/u.o $W/t.o
}
shellwork() {
	local i
	for i in {1..300}; do /usr/bin/true; done
	find /System/Library/Frameworks -maxdepth 3 -name '*.plist' > $W/f.txt 2>/dev/null
	tar -czf $W/m.tgz -C /usr/share man 2>/dev/null
	rm -f $W/f.txt $W/m.tgz
	return 0
}
apps() {
	local a
	for a in TextEdit Calculator Safari; do
		open -g -a $a || return 1
	done
	sleep 8
	# osascript の quit は TCC の確かめが出うるので使わない (誰も答えないと止まる)
	killall -TERM TextEdit Calculator Safari 2>/dev/null
	sleep 3
	return 0
}
n=0
pn=0
lastps=0
while (( EPOCHREALTIME - T0 < DUR )); do
	(( n++ ))
	step build; b=$st; brc=$rc
	step shellwork; s=$st; src=$rc
	step apps; a=$st; arc=$rc
	np=$(ps -A | wc -l | tr -d ' ')
	fr=$(vm_stat | awk '/Pages free/ {gsub(/\./,"",$3); print $3}')
	sw=$(sysctl -n vm.swapusage | awk '{print $6}')
	printf 'c %d t=%.0f build=%s/%d shell=%s/%d apps=%s/%d procs=%s free=%s swap=%s\n' $n $(( EPOCHREALTIME - T0 )) $b $brc $s $src $a $arc $np $fr $sw >> $o
	if (( EPOCHREALTIME - lastps >= 1800 )); then
		ps -Ao pid,ppid,time,rss,vsz,comm > $D/ps-$pn.txt 2>&1
		(( pn++ ))
		lastps=$EPOCHREALTIME
	fi
	sleep $IDLE
done
ps -Ao pid,ppid,time,rss,vsz,comm > $D/ps-end.txt 2>&1
rm -rf $W
print "end $(date '+%H:%M:%S') cycles=$n" >> $o
echo done > $D/done.txt
sync
