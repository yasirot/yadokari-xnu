#!/bin/sh
# SPDX-License-Identifier: MIT
# ydkdbg: ホスト (Windows) からの root デバッグ用コマンド実行 LaunchDaemon。
# 必要な時だけ導入し、不要になったら --remove で完全に削除できる。
#   導入: sudo sh /Volumes/G/yadokari-xnu/tools/guest/ydkdbg/install.sh
#   削除: sudo sh /Volumes/G/yadokari-xnu/tools/guest/ydkdbg/install.sh --remove
set -e

LABEL="local.yadokari.ydkdbg"
PLIST="/Library/LaunchDaemons/${LABEL}.plist"
BIN="/usr/local/libexec/ydkdbg.sh"
LOG="/var/log/ydkdbg.log"

if [ "$(id -u)" != "0" ]; then
	echo "sudo で実行してください: sudo sh $0 $*" >&2
	exit 1
fi

if [ "$1" = "--remove" ]; then
	launchctl bootout "system/${LABEL}" 2>/dev/null || true
	rm -f "$PLIST" "$BIN" "$LOG"
	echo "ydkdbg を削除しました。"
	exit 0
fi

here="$(cd "$(dirname "$0")" && pwd)"
repo="$(cd "$here/../../.." && pwd)"
watch="${1:-$repo/.ydk-dbg}"

mkdir -p /usr/local/libexec
cat > "$BIN" <<'EOF'
#!/bin/sh
WATCH="$1"
[ -n "$WATCH" ] || exit 1
export PATH="/usr/local/bin:/usr/bin:/bin:/usr/sbin:/sbin"
while true; do
	if [ -d "$WATCH" ]; then
		[ -f "$WATCH/ready" ] || printf 'pid=%d uid=%d\n' "$$" "$(id -u)" > "$WATCH/ready" 2>/dev/null
		if [ -f "$WATCH/job.sh" ]; then
			if mv "$WATCH/job.sh" "$WATCH/job.running" 2>/dev/null; then
				rm -f "$WATCH/job.rc" "$WATCH/job.out" "$WATCH/job.out.tmp" "$WATCH/job.rc.tmp"
				/bin/sh "$WATCH/job.running" > "$WATCH/job.out.tmp" 2>&1
				rc=$?
				mv "$WATCH/job.out.tmp" "$WATCH/job.out" 2>/dev/null || cp "$WATCH/job.out.tmp" "$WATCH/job.out"
				printf '%d\n' "$rc" > "$WATCH/job.rc.tmp"
				mv "$WATCH/job.rc.tmp" "$WATCH/job.rc" 2>/dev/null || cp "$WATCH/job.rc.tmp" "$WATCH/job.rc"
				rm -f "$WATCH/job.running" "$WATCH/job.out.tmp" "$WATCH/job.rc.tmp"
			fi
		fi
	fi
	sleep 0.3
done
EOF
chown root:wheel "$BIN"
chmod 700 "$BIN"

cat > "$PLIST" <<EOF
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
	<key>Label</key>
	<string>${LABEL}</string>
	<key>ProgramArguments</key>
	<array>
		<string>/bin/sh</string>
		<string>${BIN}</string>
		<string>${watch}</string>
	</array>
	<key>RunAtLoad</key>
	<true/>
	<key>KeepAlive</key>
	<true/>
	<key>StandardOutPath</key>
	<string>${LOG}</string>
	<key>StandardErrorPath</key>
	<string>${LOG}</string>
</dict>
</plist>
EOF
chown root:wheel "$PLIST"
chmod 644 "$PLIST"

launchctl bootout "system/${LABEL}" 2>/dev/null || true
launchctl bootstrap system "$PLIST"
launchctl kickstart -k "system/${LABEL}" 2>/dev/null || true

mkdir -p "$watch" 2>/dev/null || true
sleep 1
echo "ydkdbg を導入しました (監視先: $watch)"
launchctl list | grep "$LABEL" || true
