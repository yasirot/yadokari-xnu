#!/bin/bash
# IOStorageFamily (com.apple.iokit.IOStorageFamily。IOMedia、IOBlockStorageDriver、GUID などの区画の表、
# /dev/disk を作る IOMediaBSDClient) をソースから kext にする。
#   tools\wsl.ps1 iostorage/build-kext.sh <出力のディレクトリ>
# ソースは $YX/src/IOStorageFamily-<版> (IOSTORAGE_TAG。無ければ clone する。手を入れない: 作業用に写し、DriverKit の
# 口 (IOUserBlockStorageDevice。iig が要る) だけ yadokari-xnu の代わりのもの (同じディレクトリ) に替える)
set -euo pipefail
YX=${YX:-/root/yx}
REPO=$(cd "$(dirname "$0")/../../.." && pwd)
TAG=$(tr -d ' \r\n' <"$REPO/IOSTORAGE_TAG")
SRC=$YX/src/$TAG
OUT=${1:?出力のディレクトリ}
# IOStorageFamily (と、その見出しを使う yadokari-xnu のディスクの kext) を作る
if [ ! -d "$SRC/.git" ]; then
	git -c advice.detachedHead=false clone -q --depth 1 --branch "$TAG" https://github.com/apple-oss-distributions/IOStorageFamily "$SRC"
fi
W=$(mktemp -d)
trap 'rm -rf "$W"' EXIT
cp "$SRC"/*.cpp "$SRC"/*.h "$SRC/Info.plist" "$W/"
rm -f "$W/IOUserBlockStorageDevice_kext.cpp"
cp "$REPO/tools/wsl/iostorage/IOUserBlockStorageDevice_kext.h" "$REPO/tools/wsl/iostorage/IOUserBlockStorageDevice_ydk.cpp" "$W/"
# <IOKit/storage/X.h> で自分の見出しを読む (本物では Kernel.framework に入る)
mkdir -p "$W/inc/IOKit"
ln -s "$W" "$W/inc/IOKit/storage"
rm -rf "$OUT/IOStorageFamily.kext"
bash "$REPO/tools/wsl/mkkext.sh" -x -o "$OUT/IOStorageFamily.kext" -p "$W/Info.plist" -n IOStorageFamily \
	-b com.apple.iokit.IOStorageFamily -v 2.1 -c "-I$W/inc" -c -iquote"$W" -c "-idirafter$YX/xnu/iokit" -- "$W"/*.cpp
# yadokari-xnu のディスクの kext (src/kexts/ydkdisk。IOStorageFamily の見出しを使う)
rm -rf "$OUT/YdkDisk.kext"
bash "$REPO/tools/wsl/mkkext.sh" -x -o "$OUT/YdkDisk.kext" -p "$REPO/src/kexts/ydkdisk/Info.plist" -n YdkDisk \
	-b com.yadokari.driver.YdkDisk -v 1.0.0 -c "-I$W/inc" -c "-idirafter$YX/xnu/iokit" -- "$REPO/src/kexts/ydkdisk/YdkDisk.cpp"
