#!/bin/bash
# C++ の kext の試験 (ydktesta、ydktestb) を作る。
#   tools\wsl.ps1 tests/kexts/build.sh <出力のディレクトリ>
set -euo pipefail
R=$(cd "$(dirname "$0")/../.." && pwd)
OUT=${1:?出力のディレクトリ}
mkdir -p "$OUT"
rm -rf "$OUT/YdkTestA.kext" "$OUT/YdkTestB.kext"
bash "$R/tools/wsl/mkkext.sh" -x -o "$OUT/YdkTestA.kext" -p "$R/tests/kexts/ydktesta/Info.plist" -n YdkTestA \
	-b com.yadokari.test.A -v 1.0.0 -- "$R/tests/kexts/ydktesta/YdkTestA.cpp"
bash "$R/tools/wsl/mkkext.sh" -x -o "$OUT/YdkTestB.kext" -p "$R/tests/kexts/ydktestb/Info.plist" -n YdkTestB \
	-b com.yadokari.test.B -v 1.0.0 -- "$R/tests/kexts/ydktestb/YdkTestB.cpp"
