#!/bin/sh
# FairPlay (fairplayd、fairplaydeviceidentityd) の様子。launchd の job、動いているか、launchd の記録
o=/Volumes/AP/out/fp.txt
{
echo "--- launchctl print system/com.apple.fairplayd"
launchctl print system/com.apple.fairplayd 2>&1 | head -n 60
echo "--- launchctl print system/com.apple.fairplaydeviceidentityd"
launchctl print system/com.apple.fairplaydeviceidentityd 2>&1 | head -n 30
echo "--- ps"
ps ax | grep -i -e fairplay -e fpsd | grep -v grep
echo "--- files"
ls -l /System/Library/PrivateFrameworks/CoreFP.framework/Versions/A/fairplayd /usr/libexec/fairplaydeviceidentityd 2>&1
id _fpsd 2>&1
echo "--- log (launchd、fairplay、直近 60 分)"
log show --last 60m --style compact --predicate 'eventMessage CONTAINS[c] "fairplay" OR process CONTAINS[c] "fairplay" OR eventMessage CONTAINS[c] "fpsd"' 2>&1 | grep -v -e AMSFairPlayContext -e 'Creating context' | tail -n 80
} > "$o" 2>&1
echo "済み ($(wc -l < "$o") 行)"