#!/bin/sh
# ゲストで 1 回だけ動かす: ydkclip (クリップボードと、外からのコマンドの agent) をログインしたユーザーの LaunchAgent として入れて起こす。
#   sh /Volumes/<共有>/install.sh          (同じフォルダに ydkclip があること)
#   sh /Volumes/<共有>/install.sh --build  (同じフォルダの ydkclip.m を、ゲストの Command Line Tools で組んでから入れる。12-12。
#                                           本物の Mac に届かない時。ydkclip が無くて ydkclip.m があれば --build なしでも組む)
# 外す時: sh install.sh --remove
# 入れる先: ~/Library/Application Support/yadokari/ydkclip と ~/Library/LaunchAgents/jp.yadokari.ydkclip.plist
# 記録: ~/ydk/agent-install.txt (台本 guest-cmds.ps1 -Fetch agent-install.txt で取り出す。打つ行に > や & を使わずに済むように)
set -e
mkdir -p "$HOME/ydk"
exec >"$HOME/ydk/agent-install.txt" 2>&1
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
here="$(cd "$(dirname "$0")" && pwd)"
arch=$(uname -m)
src="$here/ydkclip"
if [ "$1" != "--build" ] && [ ! -f "$src" ] && [ "$arch" = "arm64" ] && [ -f "$here/../../../build/play-a64/ydkclip" ]; then
	src="$here/../../../build/play-a64/ydkclip"
fi
if [ -f "$here/ydkclip.m" ] && { [ "$1" = "--build" ] || [ ! -f "$src" ]; }; then
	cc=/Library/Developer/CommandLineTools/usr/bin/clang
	sdk=/Library/Developer/CommandLineTools/SDKs/MacOSX.sdk
	if [ ! -x "$cc" ] || [ ! -d "$sdk" ]; then
		cc=$(xcrun -f clang)
		sdk=$(xcrun --show-sdk-path)
	fi
	tmp=$(mktemp -d)
	echo "組む: $cc ($arch, SDK $sdk)"
	flags="-O2 -fobjc-arc -Wall"
	# -mno-red-zone: x86_64 の build.sh と同じ (ydkproc ではトラップのたびに Windows が rsp のすぐ下に例外の記録を積む)
	[ "$arch" = "x86_64" ] && flags="$flags -mno-red-zone"
	"$cc" -isysroot "$sdk" -arch "$arch" -mmacosx-version-min=11.0 $flags \
		-framework AppKit -o "$tmp/ydkclip" "$here/ydkclip.m"
	codesign -f -s - "$tmp/ydkclip"
	src="$tmp/ydkclip"
fi
[ -f "$src" ] || { echo "ydkclip が無い: $src"; exit 1; }
mkdir -p "$dir" "$HOME/Library/LaunchAgents"
# 消してから写す (前に動いた署名つきのファイルを上書きせず、新しいファイルにする。カーネルが前の中身の署名を覚えたままにならないように)
rm -f "$dir/ydkclip"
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
sleep 2
cat /tmp/ydkclip.log 2>/dev/null | tail -5 || true
