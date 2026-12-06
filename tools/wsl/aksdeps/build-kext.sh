#!/bin/bash
# SPDX-License-Identifier: MIT
#
# KDK の AppleKeyStore.kext が x86_64 で依存する bundle のうち、ここに無いものの代わりの library kext を作る
# (src/kexts/ydkaksdeps。internal/design/install-stage3.md の 7.4)。
#   tools\wsl.ps1 aksdeps/build-kext.sh <出力のディレクトリ>
# - com.apple.driver.AppleMobileFileIntegrity (AMFIEntitlementGetBool。本物の AMFI は arch 層の policy が代わりをする)
# - com.apple.driver.AppleUSBTDM (AppleTDMAKSServices の形だけ)
# AppleSEPManager と IOSlaveProcessor は KDK の出来合いのもの (tools/mkwork.sh の kdk26-aks) を使う
set -euo pipefail
REPO=$(cd "$(dirname "$0")/../../.." && pwd)
OUT=${1:?出力のディレクトリ}
S=$REPO/src/kexts/ydkaksdeps
rm -rf "$OUT/YdkAMFI.kext" "$OUT/YdkUSBTDM.kext"
bash "$REPO/tools/wsl/mkkext.sh" -x -o "$OUT/YdkAMFI.kext" -p "$S/AMFI-Info.plist" -n YdkAMFI \
	-b com.apple.driver.AppleMobileFileIntegrity -v 1.0.5 -- "$S/YdkAMFI.cpp"
bash "$REPO/tools/wsl/mkkext.sh" -x -o "$OUT/YdkUSBTDM.kext" -p "$S/USBTDM-Info.plist" -n YdkUSBTDM \
	-b com.apple.driver.AppleUSBTDM -v 1.0.0 -- "$S/YdkUSBTDM.cpp"
# AppleKeyStore が引く記号が揃っているか
L=/usr/lib/llvm-21/bin
# (IOAcceleratorFamily2 が引く 2 つも。Metal の段 0、internal/design/metal-stage0.md)
for s in __ZN24AppleMobileFileIntegrity22AMFIEntitlementGetBoolEP5ucredPKcPb __ZN24AppleMobileFileIntegrity9metaClassE \
	__ZN24AppleMobileFileIntegrity16copyEntitlementsEP4proc; do
	$L/llvm-nm -gj --defined-only "$OUT/YdkAMFI.kext/Contents/MacOS/YdkAMFI" | grep -qx "$s" || { echo "記号が無い: $s" >&2; exit 1; }
done
for s in __ZN19AppleTDMAKSServices9metaClassE __ZN19AppleTDMAKSServices21registerActionHandlerEPFvP8OSObjectPvS2_yS2_yE \
	__ZN19AppleTDMAKSServices11sendMessageEPvyS0_yPFvP8OSObjectS0_S0_yS0_yE; do
	$L/llvm-nm -gj --defined-only "$OUT/YdkUSBTDM.kext/Contents/MacOS/YdkUSBTDM" | grep -qx "$s" || { echo "記号が無い: $s" >&2; exit 1; }
done
echo "記号: AppleKeyStore と IOAcceleratorFamily2 が引く 6 つが揃っている"
