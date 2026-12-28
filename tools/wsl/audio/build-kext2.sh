#!/bin/bash
# SPDX-License-Identifier: MIT
#
# iOS 用のオーディオの kext (src/kexts/ydkaudio2、IOAudio2 の形の装置) を作る。IOAudioFamily は要らない。
#   tools\wsl.ps1 audio/build-kext2.sh <出力のディレクトリ>
set -euo pipefail
YX=${YX:-/root/yx}
REPO=$(cd "$(dirname "$0")/../../.." && pwd)
OUT=${1:?出力のディレクトリ}
mkdir -p "$OUT"
rm -rf "$OUT/YdkAudio2.kext"
bash "$REPO/tools/wsl/mkkext.sh" -x -o "$OUT/YdkAudio2.kext" -p "$REPO/src/kexts/ydkaudio2/Info.plist" -n YdkAudio2 \
	-b com.yadokari.driver.YdkAudio2 -v 1.0.0 -c "-I$REPO/src/xnu-arch/include" \
	-c "-idirafter$YX/xnu/iokit" -- "$REPO/src/kexts/ydkaudio2/YdkAudio2.cpp"
