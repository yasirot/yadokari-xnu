#!/bin/bash
# 案 A の LLVM のパス (WinPass.cpp) を $YX/winpass/WinPass.so に作る。WSL の中で動かす。
#   tools\wsl.ps1 winpass/build.sh
# XNU のビルドには XNU_EXTRA_FLAGS="-fpass-plugin=$YX/winpass/WinPass.so" で入れる (tools/wsl/xnu-make.sh)。
set -euo pipefail
REPO=$(cd "$(dirname "$0")/../../.." && pwd)
YX=${YX:-/root/yx}
LLVM=/usr/lib/llvm-21/bin
mkdir -p "$YX/winpass"
"$LLVM/clang++" -shared -fPIC -O2 $("$LLVM/llvm-config" --cxxflags) "$REPO/tools/wsl/winpass/WinPass.cpp" \
	-o "$YX/winpass/WinPass.so"
echo "書いた: $YX/winpass/WinPass.so"
