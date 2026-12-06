#!/bin/sh
# FairPlay まわりの process のコード署名の状態 (csops)。App Store を開いて appstoreagent と FairPlay を起こしてから
o=/Volumes/AP/out/csflags.txt
cp /Volumes/AP/csflags /tmp/csflags && chmod +x /tmp/csflags
open -a "App Store"
sleep 40
/tmp/csflags $(pgrep -x appstoreagent) $(pgrep -x fairplayd) $(pgrep -x fairplaydeviceidentityd) $(pgrep -x adid) $(pgrep -x akd) $(pgrep -x storekitagent) $(pgrep -x "App Store") > "$o" 2>&1
log show --last 3m --style compact --predicate 'process == "appstoreagent" AND eventMessage CONTAINS[c] "fairplay"' 2>&1 | grep -v "Creating context" | tail -n 5 >> "$o"
echo "済み"