#!/bin/sh
# キーの focus の配り (BackBoard の event deferring、FrontBoard の scene、ExtensionKit) の記録。直近 6 分
sleep "${1:-0}"
out="/Volumes/AP/out/focus.txt"
log show --last 6m --style compact --info --debug --predicate 'subsystem BEGINSWITH "com.apple.BackBoard" OR subsystem BEGINSWITH "com.apple.BoardServices" OR subsystem BEGINSWITH "com.apple.FrontBoard" OR subsystem BEGINSWITH "com.apple.extensionkit" OR subsystem BEGINSWITH "com.apple.SkyLight" OR subsystem == "com.apple.AppKit" OR subsystem BEGINSWITH "com.apple.ViewBridge" OR ((process == "System Settings" OR process == "AppleIDSettings") AND (subsystem BEGINSWITH "com.apple.UIKit" OR subsystem BEGINSWITH "com.apple.SwiftUI")) OR (process == "WindowServer" AND messageType == error) OR (process == "System Settings" AND messageType == error)' > "$out" 2>&1
echo "focus lines: $(wc -l < "$out")" >> /Volumes/AP/out/probe.txt