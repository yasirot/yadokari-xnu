#!/bin/bash
# 画面の kext 一式を作る: KDK の出来合いの IOGraphicsFamily (書き換えずに写す)、IOPCIFamily (その依存。ソースから)、
# yadokari-xnu の画面の口 YdkDisplay (src/kexts/ydkdisplay。IOBootFramebuffer の personality を持つ)。
#   tools\wsl.ps1 iographics/kdk-kexts.sh <KDK の Extensions> <出力のディレクトリ>
# <KDK の Extensions> は tools/kdkextract.py で "IOGraphicsFamily.kext/" を取り出した先の System/Library/Extensions。
# 出力は ydkd-xnu の --kextdir に渡す (xnu-kexts と並べて、--kextdir を 2 つ)。
#
# 公開されている IOGraphics のソース (tools/wsl/iographics/build-kext.sh) は非公開の見出しが欠けるので、出来合いの
# kext を使う (利用者と決めた)。出来合いの kext は案 A の WinPass を通っていないので、整数の番地をポインタにする所で
# 本物の形の番地に触れる。ydkd-xnu の安全網が直した所を「案 A: ...kext の rip」として記録する
set -euo pipefail
YX=${YX:-/root/yx}
REPO=$(cd "$(dirname "$0")/../../.." && pwd)
KDK=${1:?KDK の Extensions}
OUT=${2:?出力のディレクトリ}
mkdir -p "$OUT"
# IOGraphicsFamily: そのまま写す (x86_64 と arm64e の fat。kxld が x86_64 を選ぶ)。KDK の版は直下に Info.plist と
# 実行ファイルを置く形 (Contents が無い)。_development、_kasan、iogdiagnose は写さない
rm -rf "$OUT/IOGraphicsFamily.kext"
mkdir -p "$OUT/IOGraphicsFamily.kext"
cp "$KDK/IOGraphicsFamily.kext/Info.plist" "$KDK/IOGraphicsFamily.kext/IOGraphicsFamily" "$OUT/IOGraphicsFamily.kext/"
echo "kext: $OUT/IOGraphicsFamily.kext (KDK の出来合い)"
# IOSurface (WindowServer が使う。IOSurfaceRoot が IOResources の IOBSD に合わせて起動する。依存は KPI だけ)。
# KDK に "IOSurface.kext/" を取り出してあれば写す
if [ -f "$KDK/IOSurface.kext/Contents/MacOS/IOSurface" ]; then
	rm -rf "$OUT/IOSurface.kext"
	mkdir -p "$OUT/IOSurface.kext/Contents/MacOS"
	cp "$KDK/IOSurface.kext/Contents/Info.plist" "$OUT/IOSurface.kext/Contents/"
	cp "$KDK/IOSurface.kext/Contents/MacOS/IOSurface" "$OUT/IOSurface.kext/Contents/MacOS/"
	echo "kext: $OUT/IOSurface.kext (KDK の出来合い)"
fi
bash "$REPO/tools/wsl/iopci/build-kext.sh" "$OUT" | grep "^kext:" || true
rm -rf "$OUT/YdkDisplay.kext"
bash "$REPO/tools/wsl/mkkext.sh" -x -o "$OUT/YdkDisplay.kext" -p "$REPO/src/kexts/ydkdisplay/Info.plist" -n YdkDisplay \
	-b com.yadokari.driver.YdkDisplay -v 1.0.0 -c "-idirafter$YX/xnu/iokit" -- "$REPO/src/kexts/ydkdisplay/YdkDisplay.cpp" |
	grep "^kext:" || true
