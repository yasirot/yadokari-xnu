#!/bin/bash
# SPDX-License-Identifier: MIT
#
# yadokari-xnu のオーディオの kext (src/kexts/ydkaudio、IOAudioFamily の IOAudioDevice と IOAudioEngine の子クラス) を作る。
#   tools\wsl.ps1 audio/build-kext.sh <出力のディレクトリ>
# IOAudioFamily そのものは、KDK の出来合いのもの (tools/mkwork.sh が download/work/kdk26-audio に取り出す。740.1) を起動時の kext にする。
# 見出しは同じ版のソース ($YX/src/<版>。無ければ clone する。手を入れない) を <IOKit/audio/...> として読む
set -euo pipefail
YX=${YX:-/root/yx}
REPO=$(cd "$(dirname "$0")/../../.." && pwd)
OUT=${1:?出力のディレクトリ}
TAG=IOAudioFamily-740.1
SRC=$YX/src/$TAG
if [ ! -d "$SRC/.git" ]; then
	(cd / && git -c advice.detachedHead=false clone -q --depth 1 --branch "$TAG" \
		https://github.com/apple-oss-distributions/IOAudioFamily "$SRC")
fi
W=$(mktemp -d)
trap 'rm -rf "$W"' EXIT
mkdir -p "$W/inc/IOKit"
HDR=$(dirname "$(find "$SRC" -name IOAudioEngine.h -not -path '*/.git/*' | head -1)")
ln -s "$HDR" "$W/inc/IOKit/audio"
rm -rf "$OUT/YdkAudio.kext"
bash "$REPO/tools/wsl/mkkext.sh" -x -o "$OUT/YdkAudio.kext" -p "$REPO/src/kexts/ydkaudio/Info.plist" -n YdkAudio \
	-b com.yadokari.driver.YdkAudio -v 1.0.0 -c "-I$W/inc" -c "-I$REPO/src/xnu-arch/include" \
	-c "-idirafter$YX/xnu/iokit" -- "$REPO/src/kexts/ydkaudio/YdkAudio.cpp"
# 出来合いのものと vtable の長さが同じか (IOAudioDevice 2616 バイト。IOAudioEngine は 3088 バイトで、YdkAudioEngine は init を 1 つ足している)
L=/usr/lib/llvm-21/bin
X=$OUT/YdkAudio.kext/Contents/MacOS/YdkAudio
vt_len() { # <記号>: 次の記号までのバイト数
	$L/llvm-nm -n "$X" | awk -v s="$1" '$3 == s { a = strtonum("0x" $1); getline; print strtonum("0x" $1) - a; exit }'
}
d=$(vt_len __ZTV14YdkAudioDevice)
e=$(vt_len __ZTV14YdkAudioEngine)
[ "$d" -ge 2616 ] && [ "$d" -lt 2632 ] && [ "$e" -ge 3096 ] && [ "$e" -lt 3112 ] ||
	{ echo "vtable の長さが出来合いの IOAudioFamily と合わない: 装置 $d (2616)、エンジン $e (3096)" >&2; exit 1; }
echo "vtable: 装置 $d、エンジン $e バイト (出来合いの IOAudioFamily と合う)"
