#!/bin/bash
# 画面の道 A (internal/design/arm64.md): reims-vgpu (ref/reims-vgpu。読むだけ) の arm64e の ReimsGraphics.kext を外枠に包む (WSL で)。
#   tools\wsl.ps1 tests/a64/kext/reims.sh [出力のディレクトリ]      既定は build/a64/kexts。先に k4.sh (family の外枠) と build.sh (vtables.json)
# Graft の manifest (__DATA,__graft) の取り込みと vtable の枠は、道具が読み込みの時に結ぶ (Graft の代わり)。manifest の
# ライブラリの IOAVFamily は x86_64 に無いので、KDK の arm64e の IOAVFamily.kext (tools/kdkextract.py で取り出す) も包んで依存にする。
# IOAVFamily の依存のうち、arm64 にしか無いものと小さな環境に無いものは外す (その記号は解けないまま。呼ばれたら名前を言って止まる)
set -euo pipefail
R=$(cd "$(dirname "$0")/../../.." && pwd)
OUT=${1:-$R/build/a64/kexts}
AV=$R/download/work/kdk-armdisp/System/Library/Extensions/IOAVFamily.kext
[ -d "$AV" ] || { echo "$AV が無い (KDK から tools/kdkextract.py で取り出す)" >&2; exit 1; }
python3 -I "$R/tools/a64kext.py" --vt "$R/build/a64/vtables.json" -o "$OUT/IOAVFamily.kext" \
	--drop-lib com.apple.driver.AppleARMPlatform --drop-lib com.apple.driver.AppleAudioClockLibs --drop-lib com.apple.driver.AppleIISController \
	--drop-lib com.apple.iokit.IOAudio2Family --drop-lib com.apple.iokit.IOCECFamily --drop-lib com.apple.iokit.IOHDCPFamily \
	--drop-lib com.apple.kec.Libm "$AV" | sed 's/)、/)\n  /g' | grep -v MetaClassE | tail -4
python3 -I "$R/tools/a64kext.py" --vt "$R/build/a64/vtables.json" --arm-dep "$OUT/IOMobileGraphicsFamily.kext" \
	--arm-dep "$OUT/IOAVFamily.kext" -o "$OUT/ReimsGraphics.kext" \
	"$R/ref/reims-vgpu/guest/prebuilt-arm64e/ReimsGraphics.kext" | sed 's/)、/)\n  /g' | grep -v MetaClassE