#!/bin/sh
# Apple Account の手続きの記録 (akd、AuthKit、adid、AppleIDSettings)。直近 10 分
sleep "${1:-0}"
out="/Volumes/AP/out/akd.txt"
log show --last 10m --style compact --predicate 'process == "akd" OR process == "adid" OR process == "AppleIDSettings" OR subsystem BEGINSWITH "com.apple.authkit" OR subsystem BEGINSWITH "com.apple.akd"' > "$out" 2>&1
echo "lines: $(wc -l < "$out")" >> /Volumes/AP/out/probe.txt