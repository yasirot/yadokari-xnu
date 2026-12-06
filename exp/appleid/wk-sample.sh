#!/bin/sh
# Safari でページを開き、いちばん働いている WebContent を sample する (todo の safarislow)。sudo で動かす
o=/Volumes/AP/out/wksample.txt
: > "$o"
date >> "$o"
sudo -u tomo open -a Safari https://watch.impress.co.jp/
sleep 1.5
ps -axo pid,%cpu,comm | grep -i 'WebContent' >> "$o"
p=$(ps -axo pid,%cpu,comm | grep -i 'WebKit.WebContent' | grep -v grep | sort -k2 -nr | head -1 | awk '{print $1}')
echo "pid $p" >> "$o"
sample "$p" 4 1 >> "$o" 2>&1
echo "---- vmmap" >> "$o"
vmmap -w "$p" 2>&1 | grep -E 'JavaScriptCore|WebCore|JS JIT|StagedFrameworks' | cut -c1-200 | head -40 >> "$o"
date >> "$o"
echo 済み >> "$o"