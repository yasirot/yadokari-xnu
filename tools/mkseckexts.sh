#!/bin/bash
# SPDX-License-Identifier: MIT
#
# KDK から本物の AMFI、Sandbox、Quarantine の kext (と Sandbox と Quarantine が要る AppleMatch) を取り出し、ydkd-xnu
# --kextdir に渡せる置き場にする (Git Bash か MSYS2 の bash で動かす)。internal/todo/plan-real-amfi.md。
#   bash tools/mkseckexts.sh <KDK の .dmg か、そこから取り出した kdk.pkg> <download/work>
#   → <download/work>/kdk26-amfi/AppleMobileFileIntegrity.kext   (play.ps1 -RealAmfi が渡す)
#   → <download/work>/kdk26-sbx/{Sandbox,AppleMatch}.kext   (play.ps1 -RealSandbox が渡す)
#   → <download/work>/kdk26-qtn/Quarantine.kext   (後の段)
# KDK は入れた macOS と同じ版 (26.7.3 の 25G342) を使う。中身は Apple のファイルなので、出力は download/ の下 (git に
# 入れない)。依存: AMFI → CoreAnalyticsFamily、corecrypto、CoreTrust、AppleImage4 (どれも tools/mkapfskexts.sh の
# kdk26-apfs にある)。Sandbox → AMFI、AppleMatch、IOStorageFamily (自前)。Quarantine → AppleMatch、Sandbox
set -euo pipefail
SRC=$1
WORK=$2
HERE=$(cd "$(dirname "$0")" && pwd)
SEVENZ=$(bash "$HERE/find-7z.sh")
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
"$SEVENZ" e -so "$PKG" KDK.pkg/Payload | python3 -I "$HERE/kdkextract.py" "$TMP/x" \
	"AppleMobileFileIntegrity.kext/,Sandbox.kext/,Quarantine.kext/,AppleMatch.kext/"
put() {
	mkdir -p "$WORK/$1"
	rm -rf "$WORK/$1/$2"
	cp -r "$TMP/x/System/Library/Extensions/$2" "$WORK/$1/"
}
put kdk26-amfi AppleMobileFileIntegrity.kext
put kdk26-sbx Sandbox.kext
put kdk26-qtn Quarantine.kext
put kdk26-sbx AppleMatch.kext
ls "$WORK/kdk26-amfi" "$WORK/kdk26-sbx" "$WORK/kdk26-qtn"
