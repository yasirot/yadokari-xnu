#!/bin/bash
# yadokari-xnu の入力の kext (src/kexts/ydkhid、IOHIDFamily の IOHIDDevice の子クラス) を作る。
#   tools\wsl.ps1 hid/build-kext.sh <出力のディレクトリ>
# IOHIDFamily そのものはソースから作らず、KDK の出来合いのもの (tools/mkhidkexts.sh) を起動時の kext にする。
# 見出しは IOHIDFamily のソース ($YX/src/IOHIDFamily-<版>。無ければ clone する。手を入れない) の IOHIDFamily/ と
# IOHIDSystem/ を <IOKit/hid/...>、<IOKit/hidsystem/...> として読む (本物では Kernel.framework に入る)。
# IOHIDDevice.h が読む <HIDDriverKit/IOHIDDevice.h> は iig の出力 (DriverKit の側の宣言) で、カーネルの IOHIDDevice の
# vtable には入らないので、空の代わり (hiddk/) を置く。出来合いの IOHIDFamily と大きさが合うことは YdkHID.cpp の
# static_assert で確かめる
set -euo pipefail
YX=${YX:-/root/yx}
REPO=$(cd "$(dirname "$0")/../../.." && pwd)
OUT=${1:?出力のディレクトリ}
HIDTAG=IOHIDFamily-2238.120.5
HID=$YX/src/$HIDTAG
if [ ! -d "$HID/.git" ]; then
	git -c advice.detachedHead=false clone -q --depth 1 --branch "$HIDTAG" https://github.com/apple-oss-distributions/IOHIDFamily "$HID"
fi
# <IOKit/graphics/IOGraphicsTypes.h> (IOHIDTypes.h が読む): IOGraphics のソース (iographics/build-kext.sh と同じもの)
GTAG=$(tr -d ' \r\n' <"$REPO/IOGRAPHICS_TAG")
G=$YX/src/$GTAG
if [ ! -d "$G/.git" ]; then
	git -c advice.detachedHead=false clone -q --depth 1 --branch "$GTAG" https://github.com/apple-oss-distributions/IOGraphics "$G"
fi
W=$(mktemp -d)
trap 'rm -rf "$W"' EXIT
mkdir -p "$W/inc/IOKit"
ln -s "$HID/IOHIDFamily" "$W/inc/IOKit/hid"
ln -s "$G/IOGraphicsFamily/IOKit/graphics" "$W/inc/IOKit/graphics"
cp -r "$REPO/tools/wsl/hid/hiddk" "$W/inc/HIDDriverKit"
rm -rf "$OUT/YdkHID.kext"
bash "$REPO/tools/wsl/mkkext.sh" -x -o "$OUT/YdkHID.kext" -p "$REPO/src/kexts/ydkhid/Info.plist" -n YdkHID \
	-b com.yadokari.driver.YdkHID -v 1.0.0 -c "-I$W/inc" -c "-idirafter$HID/IOHIDSystem" \
	-c "-I$REPO/src/xnu-arch/include" -c "-idirafter$YX/xnu/iokit" -- "$REPO/src/kexts/ydkhid/YdkHID.cpp"
