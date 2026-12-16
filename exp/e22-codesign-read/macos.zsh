#!/bin/zsh
# exp/stage3/cmd-run.ps1 が /Volumes/ydk に置いて走らせる (12-16)。macOS 全体 (APFS) で、実行したファイルの読み・写し・署名の確かめを見て、
# 続けて soak.zsh を 300 秒まわす (done.txt は soak.zsh が作る)。結果は cs.txt
#   pwsh -File exp\stage3\cmd-run.ps1 -Script exp\e22-codesign-read\macos.zsh -Files build\e22\bin\hello.x5a,build\e22\hello.sha,exp\stage3\soak.zsh,tools\perf\ubench\ubench.c,exp\stage3\bench-t.swift
D=/Volumes/ydk
R=$D/cs.txt
W=$HOME/ydk-e22
rm -rf $W; mkdir -p $W; cd $W
want=$(cat $D/hello.sha)
put() { perl -0777 -ne 'binmode STDOUT; print $_ ^ ("\x5a" x length($_))' $D/hello.x5a > $1; chmod 755 $1 }
sum() { [[ $(shasum -a 256 < $1 | cut -d' ' -f1) == $want ]] && print "OK $2" >> $R || print "NG $2" >> $R }
run() { $1; local rc=$?; [[ $rc == 42 ]] && print "OK $2" >> $R || print "NG $2 (rc $rc)" >> $R }
cs() { local m; m=$(codesign -v $1 2>&1) && print "OK codesign $1" >> $R || print "NG codesign $1: ${m//$'\n'/ / }" >> $R }
print "start $(date '+%H:%M:%S')" >> $R
put a; sync; sum a 'a 実行の前'; run ./a 'a 実行'; sum a 'a 実行の後の read'; cs $W/a
cat a > copy; chmod 755 copy; sum copy 'a を実行した後の写し'; run ./copy '写しの実行'
put c; sync; run ./c 'c 実行'; perl -e 'open F,"+<","c"; binmode F; read F,$b,1; seek F,0,0; print F $b; close F'; sum c 'c 1 バイト書き直した後'; run ./c 'c 書き直した後の実行'
put d; run ./d 'd 書いてすぐの実行'; sum d 'd 実行の後の read'
sync; sleep 2; sync
# ディスクイメージ (仮想のディスク) の中で同じこと。外して付け直し、イメージに残った中身を見る
hdiutil create -quiet -size 24m -fs APFS -volname ydke22 img.dmg && hdiutil attach -quiet -nobrowse img.dmg && {
	V=/Volumes/ydke22
	put $V/h; run $V/h 'dmg 書いてすぐの実行'; sum $V/h 'dmg 実行の後の read'
	hdiutil detach -quiet $V; hdiutil attach -quiet -nobrowse img.dmg; sum $V/h 'dmg 付け直した後 (イメージに残った中身)'; run $V/h 'dmg 付け直した後の実行'
	hdiutil detach -quiet $V
} || print 'NG dmg を作れない' >> $R
for f in /usr/lib/dyld /bin/zsh /bin/ls /usr/libexec/xpcproxy /sbin/launchd /System/Library/CoreServices/loginwindow.app /System/Library/CoreServices/Dock.app /System/Library/CoreServices/Finder.app /System/Applications/TextEdit.app /System/Applications/Calculator.app /Applications/Safari.app; do cs $f; done
# 今走っているプログラム全部
n=0; bad=0
ps -Axo comm= | grep '^/' | sort -u | while read -r f; do
	[[ -f $f ]] || continue
	(( n++ ))
	m=$(codesign -v "$f" 2>&1) || { (( bad++ )); print "  走っているもの NG $f: ${m//$'\n'/ / }" >> $R }
done
print "走っているプログラム $n 個のうち codesign -v が通らない $bad 個" >> $R
print "end $(date '+%H:%M:%S')" >> $R
cd /; rm -rf $W
zsh $D/soak.zsh 300 10