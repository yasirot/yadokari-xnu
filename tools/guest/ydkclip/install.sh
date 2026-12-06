#!/bin/sh
# ゲストで 1 回だけ動かす: ydkclip (クリップボードの agent) をログインしたユーザーの LaunchAgent として入れて起こす。
#   sh /Volumes/<共有>/install.sh        (同じフォルダに ydkclip があること)
# 外す時: sh install.sh --remove
# 入れる先: ~/Library/Application Support/yadokari/ydkclip と ~/Library/LaunchAgents/jp.yadokari.ydkclip.plist
set -e
label=jp.yadokari.ydkclip
dir="$HOME/Library/Application Support/yadokari"
plist="$HOME/Library/LaunchAgents/$label.plist"
uid=$(id -u)
launchctl bootout "gui/$uid/$label" 2>/dev/null || true
if [ "$1" = "--remove" ]; then
	rm -f "$plist" "$dir/ydkclip"
	echo "外した"
	exit 0
fi
src="$(cd "$(dirname "$0")" && pwd)/ydkclip"
[ -f "$src" ] || { echo "ydkclip が無い: $src"; exit 1; }
mkdir -p "$dir" "$HOME/Library/LaunchAgents"
cp "$src" "$dir/ydkclip"
chmod 755 "$dir/ydkclip"
xattr -c "$dir/ydkclip" 2>/dev/null || true
cat > "$plist" <<EOF
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
	<key>Label</key><string>$label</string>
	<key>ProgramArguments</key><array><string>$dir/ydkclip</string></array>
	<key>RunAtLoad</key><true/>
	<key>KeepAlive</key><dict><key>SuccessfulExit</key><false/></dict>
	<key>LimitLoadToSessionType</key><string>Aqua</string>
	<key>ProcessType</key><string>Interactive</string>
	<key>StandardErrorPath</key><string>/tmp/ydkclip.log</string>
</dict>
</plist>
EOF
launchctl bootstrap "gui/$uid" "$plist"
echo "入れた。記録は /tmp/ydkclip.log"
