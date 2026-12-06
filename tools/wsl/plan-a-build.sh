#!/bin/bash
# XNU を、ふだんの作業場所 (/root/yx) とは別の作業場所で作る (試しの変更で、動く版の build/xnu.dylib を壊さないため)。
#   tools\wsl.ps1 plan-a-build.sh [tree|make|arch|clean|all]
# - 作業場所は WORK (既定 /root/yxa)。/root/yx の道具と元のソースを共有し (シンボリックリンク)、xnu/ と build/ だけを持つ
# - 出力は XNU_DYLIB_OUT (既定 build/plan-a/xnu.dylib)。試験は bash tools/build.sh test-xnu-boot XNU_DYLIB=build/plan-a/xnu.dylib
# - 案 A のパスは xnu-make.sh が既定で入れる。パスを変えたら clean してから作る (make はパスの変更を見ない)
# 案 A を作ったときの作業場所 (名前はその名残り)。internal/design/x1-plan.md の「案 A の実装」。
set -uo pipefail
REPO=$(cd "$(dirname "$0")/../.." && pwd)
export YX=${WORK:-/root/yxa}
WHAT=${1:-all}
mkdir -p "$YX/build"
for e in /root/yx/*; do
	n=$(basename "$e")
	case $n in xnu | xnu.old | build | xnu-arch-include | scan | winpass) ;; *) [ -e "$YX/$n" ] || ln -s "$e" "$YX/$n" ;; esac
done
export XNU_DYLIB_OUT=${XNU_DYLIB_OUT:-$REPO/build/plan-a/xnu.dylib}
step() { echo "== $*"; "$@" || { echo "失敗: $*" >&2; exit 1; }; }
tree() { for g in "$REPO"/tools/wsl/patchgen/0[0-9][0-9][0-9].py; do step python3 -I "$g"; done; step bash "$REPO/tools/wsl/xnu-tree.sh"; }
case $WHAT in
tree) tree ;;
make) bash "$REPO/tools/wsl/xnu-make.sh" -k | tail -3 ;;
arch) step bash "$REPO/tools/wsl/xnu-arch-build.sh" ;;
clean) rm -rf "$YX/build/xnu-obj" "$YX/build/xnu-sym" "$YX/build/xnu-dst" ;;
all)
	tree
	bash "$REPO/tools/wsl/xnu-make.sh" -k | tail -3
	step bash "$REPO/tools/wsl/xnu-arch-build.sh"
	;;
*) echo "使い方: plan-a-build.sh [tree|make|arch|clean|all]" >&2; exit 2 ;;
esac
