#!/bin/bash
# SPDX-License-Identifier: MIT
#
# yadokari-xnu の SMC の kext (src/kexts/ydksmc、IOACPIFamily の IOACPIPlatformDevice の子クラス) を作る。
#   tools\wsl.ps1 smc/build-kext.sh <出力のディレクトリ>
# IOACPIFamily そのものはソースから作らず、KDK の出来合いのもの (tools/mkwork.sh が download/work/kdk26-kc に取り出す)
# を起動時の kext にする。見出しは IOACPIFamily の公開のソース ($YX/src/IOACPIFamily-8。無ければ clone する。手を
# 入れない) を <IOKit/acpi/...> として読む (本物では Kernel.framework に入る)。公開の版は古いが、KDK の 26.7 の
# IOACPIPlatformDevice と仮想の関数の並びが同じことを vtable で確かめた (internal/design/install-stage3.md の 7.3)。
# 長さが合うことはここでも確かめる
set -euo pipefail
YX=${YX:-/root/yx}
REPO=$(cd "$(dirname "$0")/../../.." && pwd)
OUT=${1:?出力のディレクトリ}
ACPITAG=IOACPIFamily-8
ACPI=$YX/src/$ACPITAG
if [ ! -d "$ACPI/.git" ]; then
	# リポジトリ (worktree) の中で git を動かすと、Windows の形の gitfile を読んで失敗するので外で
	(cd / && git -c advice.detachedHead=false clone -q --depth 1 --branch "$ACPITAG" \
		https://github.com/apple-oss-distributions/IOACPIFamily "$ACPI")
fi
W=$(mktemp -d)
trap 'rm -rf "$W"' EXIT
mkdir -p "$W/inc/IOKit"
ln -s "$ACPI" "$W/inc/IOKit/acpi"
rm -rf "$OUT/YdkSMC.kext"
bash "$REPO/tools/wsl/mkkext.sh" -x -o "$OUT/YdkSMC.kext" -p "$REPO/src/kexts/ydksmc/Info.plist" -n YdkSMC \
	-b com.yadokari.driver.YdkSMC -v 1.0.0 -c "-I$W/inc" -c "-idirafter$YX/xnu/iokit" -- "$REPO/src/kexts/ydksmc/YdkSMC.cpp"
# 出来合いの IOACPIPlatformDevice と vtable の長さが同じか (子クラスは仮想の関数を足していない)
L=/usr/lib/llvm-21/bin
X=$OUT/YdkSMC.kext/Contents/MacOS/YdkSMC
vt_len() { # <ファイル> <記号>: 記号から次の記号までのバイト数
	$L/llvm-nm -n --arch=x86_64 "$1" | awk -v s="$2" '$3 == s { a = strtonum("0x" $1); getline; print strtonum("0x" $1) - a; exit }'
}
mine=$(vt_len "$X" __ZTV12YdkSMCDevice)
KDKACPI=${YDK_IOACPI_BIN:-$REPO/download/work/kdk26-kc/IOACPIFamily.kext/Contents/MacOS/IOACPIFamily}
if [ -f "$KDKACPI" ]; then
	theirs=$(vt_len "$KDKACPI" __ZTV20IOACPIPlatformDevice)
	[ "$mine" = "$theirs" ] || { echo "vtable の長さが違う: YdkSMCDevice $mine、出来合いの IOACPIPlatformDevice $theirs" >&2; exit 1; }
	echo "vtable: $mine バイト (出来合いの IOACPIPlatformDevice と同じ)"
else
	echo "vtable: $mine バイト (出来合いの IOACPIPlatformDevice は 2712 バイト。$KDKACPI が無いので照らしていない)"
fi
