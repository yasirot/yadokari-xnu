#!/bin/sh
# Safari の WebContent の地図 (todo の safarislow)。WebCore などをどこから読んでいるか、JIT の領域の保護。sudo で動かす
o=/Volumes/AP/out/wkmap.txt
: > "$o"
for p in $(pgrep -f com.apple.WebKit.WebContent); do
	echo "=== pid $p" >> "$o"
	vmmap -w "$p" 2>&1 | grep -E "WebCore|JavaScriptCore|/WebKit$|WebKit.framework/Versions/A/WebKit|JS JIT|JIT|StagedFrameworks" | cut -c1-220 | head -n 40 >> "$o"
	vmmap -summary "$p" 2>&1 | grep -E "JIT|TOTAL|__TEXT|__DATA" | head -n 20 >> "$o"
done
echo 済み >> "$o"