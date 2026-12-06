#!/bin/bash
# SPDX-License-Identifier: MIT
#
# yadokari-xnu の Ethernet の kext (src/kexts/ydkethernet、IONetworkingFamily の IOEthernetController の子クラス) を作る。
#   tools\wsl.ps1 net/build-kext.sh <出力のディレクトリ>
# IONetworkingFamily そのものはソースから作らず、KDK の出来合いのもの (tools/mkwork.sh が download/work/kdk26-net に
# 取り出す) を起動時の kext にする。見出しは IONetworkingFamily のソース ($YX/src/<版>。無ければ clone する。手を
# 入れない) を <IOKit/network/...> として読む (本物では Kernel.framework に入る)。出来合いのものと大きさが合うことは
# YdkEthernet.cpp の static_assert で確かめる
set -euo pipefail
YX=${YX:-/root/yx}
REPO=$(cd "$(dirname "$0")/../../.." && pwd)
OUT=${1:?出力のディレクトリ}
NETTAG=IONetworkingFamily-188
NET=$YX/src/$NETTAG
if [ ! -d "$NET/.git" ]; then
	# リポジトリ (worktree) の中で git を動かすと、Windows の形の gitfile を読んで失敗するので外で
	(cd / && git -c advice.detachedHead=false clone -q --depth 1 --branch "$NETTAG" \
		https://github.com/apple-oss-distributions/IONetworkingFamily "$NET")
fi
W=$(mktemp -d)
trap 'rm -rf "$W"' EXIT
mkdir -p "$W/inc/IOKit"
ln -s "$NET" "$W/inc/IOKit/network"
rm -rf "$OUT/YdkEthernet.kext"
bash "$REPO/tools/wsl/mkkext.sh" -x -o "$OUT/YdkEthernet.kext" -p "$REPO/src/kexts/ydkethernet/Info.plist" -n YdkEthernet \
	-b com.yadokari.driver.YdkEthernet -v 1.0.0 -c "-I$W/inc" -c "-I$REPO/src/xnu-arch/include" \
	-c "-idirafter$YX/xnu/iokit" -- "$REPO/src/kexts/ydkethernet/YdkEthernet.cpp"
# 出来合いの IOEthernetController と vtable の長さが同じか (子クラスは仮想の関数を足していない)
L=/usr/lib/llvm-21/bin
X=$OUT/YdkEthernet.kext/Contents/MacOS/YdkEthernet
vt_len() { # <ファイル> <記号>: 記号から次の記号までのバイト数
	$L/llvm-nm -n "$1" | awk -v s="$2" '$3 == s { a = strtonum("0x" $1); getline; print strtonum("0x" $1) - a; exit }'
}
mine=$(vt_len "$X" __ZTV11YdkEthernet)
if [ -n "${YDK_IONET_BIN:-}" ]; then
	theirs=$(vt_len "$YDK_IONET_BIN" __ZTV20IOEthernetController)
	[ "$mine" = "$theirs" ] || { echo "vtable の長さが違う: YdkEthernet $mine、出来合いの IOEthernetController $theirs" >&2; exit 1; }
	echo "vtable: $mine バイト (出来合いの IOEthernetController と同じ)"
else
	echo "vtable: $mine バイト (出来合いの IOEthernetController は 3176 バイト。YDK_IONET_BIN で照らす)"
fi
