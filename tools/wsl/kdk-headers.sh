#!/bin/bash
# 利用者が Apple の開発者サイトから自分の Apple ID で落とした KDK (Kernel Debug Kit) の .dmg から、XNU のビルドが
# 読む Apple の非公開のヘッダだけを取り出し、偽の SDK ($YX/sdk) の同じ場所に入れる。KDK とこのヘッダはリポジトリに入れない。
#   tools\wsl.ps1 kdk-headers.sh download/Kernel_Debug_Kit_*.dmg
# 取り出すのは KDK_SDK.pkg の Kernel.framework/Versions/A/PrivateHeaders/platform の下の、TrustCache、CoreEntitlements、
# CodeSignature、TrustedExecutionMonitor のヘッダ (DroidVM の kdk と同じ範囲) と、KDK.pkg の CoreEntitlements/V2/Kernel.h だけ。
# ライブラリ (.a) は取り出さない。KDK.pkg のペイロードは 1.2GB あり、ほどくのに数分かかる。
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
YX=${YX:-/root/yx}
DMG=${1:?使い方: kdk-headers.sh KDK の .dmg}
SDK=$YX/sdk
W=$YX/build/kdk-work
rm -rf "$W"
mkdir -p "$W"
trap 'rm -rf "$W"' EXIT

7z x -y -o"$W/dmg" "$DMG" 'Kernel Debug Kit/KernelDebugKit.pkg' >/dev/null
PKG="$W/dmg/Kernel Debug Kit/KernelDebugKit.pkg"
7z x -y -o"$W/pkg" "$PKG" 'KDK_SDK.pkg/Payload' 'KDK_SDK.pkg/PackageInfo' 'KDK.pkg/Payload' >/dev/null
rm -rf "$W/dmg"
id=$(grep -o 'identifier="[^"]*"' "$W/pkg/KDK_SDK.pkg/PackageInfo" | head -1 | cut -d'"' -f2)
loc=$(grep -o 'install-location="[^"]*"' "$W/pkg/KDK_SDK.pkg/PackageInfo" | head -1 | cut -d'"' -f2)
python3 -I "$HERE/pbzx.py" "$W/pkg/KDK_SDK.pkg/Payload" >"$W/sdk.cpio"

P=System/Library/Frameworks/Kernel.framework/Versions/A/PrivateHeaders/platform
mkdir -p "$W/x"
(cd "$W/x" && cpio -idm --quiet \
	"./$P/TrustCache/*.h" "./$P/CoreEntitlements/*.h" "./$P/CodeSignature/*.h" "./$P/TrustedExecutionMonitor/*.h" \
	<"$W/sdk.cpio")
# KDK 本体 (KDK.pkg) の System/Library/KernelSupport/CoreEntitlements/V2/Kernel.h (libkern/libkern/amfi/amfi.h が読む)。
# XNU は KDKROOT を与えたときだけ KernelSupport を -I で読むので、すでに読まれている PrivateHeaders/platform の同じ名前の
# 場所に置く。KernelSupport のほかのヘッダ (Tightbeam、Exclaves、xnuproxy など) は arm と Exclaves 向けで、x86 には要らない
KS=System/Library/KernelSupport
python3 -I "$HERE/pbzx.py" "$W/pkg/KDK.pkg/Payload" | (cd "$W" && cpio -idm --quiet "./$KS/CoreEntitlements/V2/Kernel.h")
[ -f "$W/$KS/CoreEntitlements/V2/Kernel.h" ] || { echo "KDK に CoreEntitlements/V2/Kernel.h が無い" >&2; exit 1; }
install -D -m 0644 "$W/$KS/CoreEntitlements/V2/Kernel.h" "$W/x/$P/CoreEntitlements/V2/Kernel.h"
n=$(find "$W/x" -name '*.h' | wc -l)
[ "$n" -gt 0 ] || { echo "KDK からヘッダを取り出せなかった" >&2; exit 1; }
for d in TrustCache CoreEntitlements CodeSignature TrustedExecutionMonitor; do
	rm -rf "${SDK:?}/$P/$d"
done
mkdir -p "$SDK/$P"
cp -r "$W/x/$P"/. "$SDK/$P"/
printf '%s\t%s\t%s\n' "$(basename "$DMG")" "$id" "$loc" >"$SDK/.kdk-source"
echo "KDK のヘッダ $n 個を入れた ($id、$loc)"
