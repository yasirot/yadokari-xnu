#!/bin/bash
# SPDX-License-Identifier: MIT
#
# KDK から IOHIDFamily.kext (キーボードとマウスの土台。PlugIns の IOHIDEventDriver.kext などを含む) と、それが x86_64 で
# 依存する Apple の kext を取り出し、ydkd-xnu --kextdir に渡せる置き場にする (Git Bash で動かす)。com.apple.kpi.* は
# 自前のもの (xnu-kexts) を使うので取り出さない。yadokari-xnu の入力の kext (YdkHID.kext。xnu-arch-build.sh が
# build/hid-kexts に作る) が IOHIDFamily の IOHIDDevice の子クラスとして、ydkd-xnu のウィンドウのキーボードとマウスを見せる。
# PlugIns は codeless の kext (IOHIDEventDriver の personality。キーボードは IOHIDEventDriver.kext、マウスは
# IOHIDEventDriverSafeBoot.kext。OSBundleRequired の Safe Boot は「セーフブートでも読み込んでよい」の意味) と、
# ユーザーランドの plugin。
#   bash tools/mkhidkexts.sh <KDK の .dmg か、そこから取り出した kdk.pkg> <出力のディレクトリ>
#   ydkd-xnu --fb=1024x768 --kextdir=build/xnu-kexts --kextdir=build/hid-kexts --kextdir=<出力のディレクトリ> ...
# 依存の鎖 (OSBundleLibraries): IOHIDFamily → IOReportFamily、CoreAnalyticsFamily (と com.apple.kpi.*)。
# tools/mkapfskexts.sh と同じ出力のディレクトリにしてよい (kext ごとに置き換えるので、CoreAnalyticsFamily が二重に
# ならない)。実行ファイルは fat (x86_64 と arm64e) のまま置く (ydkd-xnu の bootkext.c が x86_64 にする)。
# 中身は Apple のファイルなので、出力は download/ か build/ の下 (git に入れない) にする。
set -euo pipefail
SRC=$1
OUT=$2
HERE=$(cd "$(dirname "$0")" && pwd)
SEVENZ=$(bash "$HERE/find-7z.sh")
KEXTS="IOHIDFamily.kext/ IOReportFamily.kext/ CoreAnalyticsFamily.kext/"
# KDK の pkg (1 GB 余り) を一度ファイルにするので、作業場所は出力の横に取る (/tmp が RAM ディスクのことがある)
mkdir -p "$OUT"
TMP=$(mktemp -d -p "$(dirname "$OUT")" mkhidkexts.XXXXXX)
trap 'rm -rf "$TMP"' EXIT
case "$SRC" in
*.dmg)
	"$SEVENZ" e -so "$SRC" "Kernel Debug Kit/KernelDebugKit.pkg" > "$TMP/kdk.pkg"
	PKG=$TMP/kdk.pkg;;
*)
	PKG=$SRC;;
esac
# MSYS は「/」で始まる引数をパスに変えるので、名前は「/」で始めない
"$SEVENZ" e -so "$PKG" KDK.pkg/Payload | python3 -I "$HERE/kdkextract.py" "$TMP/x" "$(echo $KEXTS | tr ' ' ',')"
mkdir -p "$OUT"
for k in $KEXTS; do
	k=${k%/}
	rm -rf "$OUT/$k"
	cp -r "$TMP/x/System/Library/Extensions/$k" "$OUT/"
done
ls "$OUT"
