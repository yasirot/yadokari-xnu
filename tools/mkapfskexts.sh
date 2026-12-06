#!/bin/bash
# SPDX-License-Identifier: MIT
#
# KDK から apfs.kext と、それが x86_64 で依存する Apple の kext を取り出し、ydkd-xnu --kextdir に渡せる置き場にする
# (Git Bash で動かす)。IOStorageFamily と com.apple.kpi.* は自前のもの (xnu-kexts) を使うので取り出さない。
#   bash tools/mkapfskexts.sh <KDK の .dmg か、そこから取り出した kdk.pkg> <出力のディレクトリ>
#   ydkd-xnu --kextdir=build/xnu-kexts --kextdir=<出力のディレクトリ> --disk=<APFS のイメージ> ...
# 実行ファイルは fat (x86_64 と arm64e) のまま置く。ydkd-xnu (src/ydkd-xnu/bootkext.c) が読み込んだ写しを x86_64 に
# する。中身は Apple のファイルなので、出力は download/ か build/ の下 (git に入れない) にする。
# 依存の鎖 (OSBundleLibraries_x86_64): apfs → AppleEFINVRAM (AppleEFIRuntime の PlugIns) → AppleEFIRuntime →
# CoreAnalyticsFamily、apfs → AppleEffaceableStorage、apfs → AppleImage4 → CoreTrust → corecrypto
set -euo pipefail
SRC=$1
OUT=$2
HERE=$(cd "$(dirname "$0")" && pwd)
SEVENZ=$(bash "$HERE/find-7z.sh")
KEXTS="apfs.kext/ AppleEffaceableStorage.kext/ CoreAnalyticsFamily.kext/ corecrypto.kext/ AppleImage4.kext/ CoreTrust.kext/ AppleEFIRuntime.kext/"
TMP=$(mktemp -d)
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
