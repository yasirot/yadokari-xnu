#!/bin/bash
# MSYS2 の道具 (make、x86_64-w64-mingw32-gcc、clang、ld64.lld、python) を PATH に入れて make を動かす。
#   bash tools/build.sh          ビルド
#   bash tools/build.sh test     X0 の試験
# MSYS2 の場所は $MSYS2_ROOT。無ければ、MSYS2 の bash の中ならその MSYS2、ほか (Git Bash など) なら各ドライブの直下の
# msys64 か MSYS2 を探す。
set -e
root=${MSYS2_ROOT:-}
if [ -z "$root" ]; then
	if [ -x /usr/bin/pacman ] && [ -x /usr/bin/make ]; then
		root=/
	else
		# /c などのドライブは仮想のマウントで glob に出ないので、名前で回す (Windows のパスは大文字小文字を区別しない)
		for l in {a..z}; do
			for d in /$l/msys64 /$l/MSYS2; do
				[ -x "$d/usr/bin/make" ] && { root=$d; break 2; }
			done
		done
	fi
fi
root=$(cygpath -u "$root" 2>/dev/null || echo "$root")
root=${root%/} # MSYS2 の中では D:/MSYS2 が / になる (// は UNC になるので落とす)
[ -x "$root/usr/bin/make" ] || { echo "MSYS2 の make が無い: $root" >&2; exit 2; }
export PATH="$root/opt/bin:$root/usr/bin:$PATH"
cd "$(dirname "$0")/.."
exec make "$@"
