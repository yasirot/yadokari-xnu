#!/bin/bash
# 27.3 の Sandbox.kext (arm64e だけ。KDK 26C5047e から取り出したもの) を外枠に包み、試験用の ramdisk を作る (WSL で)。
#   pwsh -File tools\wsl.ps1 tests/a64/kext/sbx27.sh   (AOT= を付けると先に訳さない) → build/a64/kext27/{Sandbox,AppleMatch}.kext と signed.cpio。走らせるのは tests\a64\sbx27.ps1
set -euo pipefail
R=$(cd "$(dirname "$0")/../../.." && pwd)
O=$R/build/a64/kext27; W=$R/download/work
mkdir -p "$O"
python3 -I "$R/tools/a64kext.py" ${AOT---aot} --vt "$R/build/a64/vtables.json" -o "$O/Sandbox.kext" "$W/kdk27-sec/Sandbox.kext"
rm -rf "$O/AppleMatch.kext"; cp -r "$W/kdk26-sbx/AppleMatch.kext" "$O/"
python3 -I "$R/tests/a64/kext/adhoc-cpio.py" "$R/build/xnu-boot/dyld.cpio" "$O/signed.cpio"