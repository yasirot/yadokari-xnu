#!/bin/sh
# FairPlayIOKit を読み込もうとしたか (kernelmanagerd、kextload の記録) と、ゲストの中の今の様子
o=/Volumes/AP/out/fpkext.txt
{
echo "--- ioreg (fairplay)"
ioreg -l -w0 2>/dev/null | grep -i fairplay | cut -c1-200 | head -n 20
echo "--- kmutil showloaded (fair)"
kmutil showloaded 2>&1 | grep -i fair | head
echo "--- kext の bundle"
ls -ld /System/Library/Extensions/FairPlayIOKit.kext 2>&1
echo "--- log (kext の読み込み、FairPlay の失敗、直近 15 分)"
log show --last 15m --style compact --predicate 'eventMessage CONTAINS[c] "FairPlayIOKit" OR eventMessage CONTAINS[c] "com.apple.driver.FairPlay" OR process == "kernelmanagerd" OR process == "kextload" OR process == "kmutil" OR (process == "appstoreagent" AND eventMessage CONTAINS[c] "fairplay")' 2>&1 | grep -v -e "Creating context" | tail -n 120
} > "$o" 2>&1
echo "済み"