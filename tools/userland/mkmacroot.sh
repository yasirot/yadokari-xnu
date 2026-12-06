#!/bin/bash
# Apple の launchd を pid 1 で起動するための小さな RAM ディスク (macOS と同じ並びの /private、/etc → private/etc など) を作る。
# 中身のほとんど (launchd、dyld、コマンド、共有キャッシュ、zoneinfo など) は mac_data を --hostdir=/=mac_data で重ねる。
#   bash tools/userland/mkmacroot.sh [出力.cpio]
# 起動: build/ydkd-xnu.exe --boot --boot-args=rd=md0 --ramdisk=build/xnu-boot/macroot.cpio --hostdir=/=mac_data \
#       --hostdir=/System/Library/LaunchDaemons=tools/userland/launchd build/xnu.dylib   (YDK_TRAP=debug)
set -eu
cd "$(dirname "$0")/../.."
OUT=${1:-build/xnu-boot/macroot.cpio}
E=tools/userland/rootfs/etc
K=$E/hostname
TZ=$(ls mac_data/private/var/db/timezone/tz 2>/dev/null | tail -1)
args=(private/etc/hostname=$E/hostname private/etc/passwd=$E/passwd private/etc/master.passwd=$E/master.passwd
	private/etc/group=$E/group private/tmp/.keep=$K private/var/db/.keep=$K private/var/log/.keep=$K
	private/var/run/.keep=$K private/var/tmp/.keep=$K private/var/root/.keep=$K
	"etc@=private/etc" "tmp@=private/tmp" "var@=private/var"
	# mount -vat nonfs がルート (ramfs) について呼ぶ補助。ramfs はもうマウントしてあるので何もしない
	"Library/Filesystems/ramfs.fs/Contents/Resources/mount_ramfs@=/usr/bin/true")
if [ -n "$TZ" ]; then
	# tzinit が求めるタイムゾーンのデータの形 (Mac と同じ。データは mac_data/private/var/db/timezone/tz/<版>)
	args+=("private/var/db/timezone/zoneinfo@=/var/db/timezone/tz/$TZ/zoneinfo"
		"private/var/db/timezone/icutz@=/var/db/timezone/tz/$TZ/icutz"
		"private/var/db/timezone/tz_latest@=/var/db/timezone/tz/$TZ"
		"usr/share/zoneinfo@=/var/db/timezone/zoneinfo")
fi
MSYS_NO_PATHCONV=1 python -I tools/userland/mkcpio.py "$OUT" "${args[@]}"
