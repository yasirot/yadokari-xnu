#!/bin/sh
# クリップボードの確かめ (todo の clipboard)。ホストが先に置いた文字をゲストで読み、ゲストから試しの文字を置く
#   sh clip-test.sh <しるし>
o=/Volumes/AP/out
sleep 2
pbpaste > "$o/clip-h2g.txt" 2>&1
printf 'ydk-g2h-%s' "$1" | pbcopy
sleep 1
launchctl print "gui/$(id -u)/jp.yadokari.ydkclip" 2>&1 | grep -E 'state|pid|last exit' > "$o/clip-agent.txt"
cat /tmp/ydkclip.log >> "$o/clip-agent.txt" 2>&1
echo done > "$o/clip-done.txt"