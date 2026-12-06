#!/bin/bash
# 上位ビットの前提を探す (internal/design/x1-plan.md の「上位ビットの対策の比較」)。WSL の中で動かす。
#   tools\wsl.ps1 xnu-upperscan.sh [nomask|masks]
# 先に xnu-make.sh で全部コンパイルしておく (コンパイルの引数 *.o.json を使う)。
# 注意: 案 A (tools/wsl/winpass) に切り替えたとき (2026-11-29)、この道具が使うパッチ 0003 / 0004 と patchgen/0004.py を
# 外した。窓の形の整数の前提を探す道具なので、案 A の XNU には当てはまらない。使うならタグ x2-busybox-distro から戻す。
# - nomask (既定): パッチ 0004 から直し (マスクと印の扱い) を抜いたツリーを $YX/scan/nomask/xnu に作って調べる。
#   既に見つけた箇所を道具が拾えるかを測るため (直しの AND が入ると、-O2 が符号拡張を消して形が変わる)
# - masks: 今のパッチのまま ($YX/xnu と同じ中身) を調べる
# できるもの: $YX/scan/<モード>/ups/ (オブジェクトごとのパスの出力)、summary.py の集計
set -euo pipefail
REPO=$(cd "$(dirname "$0")/../.." && pwd)
YX=${YX:-/root/yx}
LLVM=/usr/lib/llvm-21/bin
MODE=${1:-nomask}
XNU_CONFIG=${XNU_CONFIG:-RELEASE}
T=$YX/build/xnu-obj/${XNU_CONFIG}_X86_64
TAG=$(tr -d ' \r\n' <"$REPO/XNU_TAG")
SRC=$YX/src/$TAG
S=$YX/scan/$MODE
mkdir -p "$S"

# パス
P=$YX/scan/UpperScan.so
if [ ! -e "$P" ] || [ "$REPO/tools/wsl/upperscan/UpperScan.cpp" -nt "$P" ]; then
	"$LLVM/clang++" -shared -fPIC -O1 $("$LLVM/llvm-config" --cxxflags) "$REPO/tools/wsl/upperscan/UpperScan.cpp" -o "$P"
	echo "パスを作った: $P"
fi

# ツリー (毎回作り直す。ビットコードは中身が変わらなければ使い回す: REBUILD=1 で作り直す)
if [ "$MODE" = nomask ]; then
	PATCH_OUT=$S/0004-nomask.patch python3 -I "$REPO/tools/wsl/patchgen/0004.py" >/dev/null
	rm -rf "$S/xnu"
	cp -a "$SRC" "$S/xnu"
	rm -rf "$S/xnu/.git"
	for p in "$REPO"/patches/xnu/[0-9][0-9][0-9][0-9]-*.patch; do
		case $(basename "$p") in 0004-*) p=$S/0004-nomask.patch ;; esac
		patch -s -p1 -d "$S/xnu" <"$p"
	done
	# 書き出されたヘッダ (EXPORT_HDRS) のうち、ツリーで中身が違うものを差し替える
	rm -rf "$S/EXPORT_HDRS"
	cp -a "$YX/build/xnu-obj/EXPORT_HDRS" "$S/EXPORT_HDRS"
	n=0
	while read -r f; do
		rel=${f#$YX/xnu/}
		if [ -e "$S/EXPORT_HDRS/$rel" ]; then
			cp "$S/xnu/$rel" "$S/EXPORT_HDRS/$rel"
			n=$((n + 1))
		fi
	done < <(diff -rq "$YX/xnu" "$S/xnu" 2>/dev/null | awk '/^Files /{print $2}')
	echo "ツリー: $S/xnu (書き出されたヘッダを $n 個差し替えた)"
	SUBST=("$YX/xnu/=$S/xnu/" "$YX/build/xnu-obj/EXPORT_HDRS=$S/EXPORT_HDRS")
	TREE=$S/xnu
else
	SUBST=()
	TREE=$YX/xnu
fi

python3 -I "$REPO/tools/wsl/upperscan/run.py" "$T" "$S" "$P" "${SUBST[@]}" || echo "失敗したオブジェクトがある (上)"
python3 -I "$REPO/tools/wsl/upperscan/summary.py" "$S" "$TREE"
