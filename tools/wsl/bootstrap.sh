#!/bin/bash
# 新しい WSL2 のディストリに、XNU のビルドの準備を一通り入れる (root で。一度だけ。やり直してもよい)。
#   tools\wsl.ps1 bootstrap.sh [KDK の .dmg] [iig の出力の .tar.gz]
# 既定は download/Kernel_Debug_Kit_26.7.3_build_26C5047e.dmg (ヘッダを取る KDK。internal/design/x1-plan.md) と
# build/iig-out.tar.gz (Mac で tools/mac/iig-gen.sh が作ったもの)。どちらもリポジトリには入れないので、先に置いておく。
# この後は tools\xnu-boot.ps1 -Full (XNU のビルドと試験)。
set -euo pipefail
REPO=$(cd "$(dirname "$0")/../.." && pwd)
W=$REPO/tools/wsl
KDK=${1:-$REPO/download/Kernel_Debug_Kit_26.7.3_build_26C5047e.dmg}
IIG=${2:-$REPO/build/iig-out.tar.gz}
for f in "$KDK" "$IIG"; do
	[ -f "$f" ] || { echo "無い: $f (internal/design/handoff-2026-11-30.md の「別の PC で動かすには」)" >&2; exit 1; }
done
step() { echo "== $*"; "$@"; }
step bash "$W/setup.sh"
step bash "$W/xnu-tree.sh"
step bash "$W/fetch-deps.sh"
step bash "$W/build-mig.sh"
step bash "$W/install-tools.sh"
step bash "$W/mksdk.sh"
step bash "$W/kdk-headers.sh" "$KDK"
step bash "$W/iig-import.sh" "$IIG"
echo "bootstrap done"
