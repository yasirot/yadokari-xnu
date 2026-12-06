#!/bin/bash
# hfs (HFS+ のファイルシステム。com.apple.filesystems.hfs.kext と、その文字の符号の
# com.apple.filesystems.hfs.encodings.kext) をソースから kext にする。macOS の Recovery の BaseSystem は HFS+。
#   tools\wsl.ps1 hfs/build-kext.sh <出力のディレクトリ>
# ソースは $YX/src/hfs-<版> (HFS_TAG。無ければ clone する。手を入れない)。定義は hfs の core/kext.xcconfig と同じ
# (前に読む見出し core/kext-config.h)
set -euo pipefail
YX=${YX:-/root/yx}
REPO=$(cd "$(dirname "$0")/../../.." && pwd)
TAG=$(tr -d ' \r\n' <"$REPO/HFS_TAG")
SRC=$YX/src/$TAG
OUT=${1:?出力のディレクトリ}
if [ ! -d "$SRC/.git" ]; then
	git -c advice.detachedHead=false clone -q --depth 1 --branch "$TAG" https://github.com/apple-oss-distributions/hfs "$SRC"
fi
# hfs_allocated (割り当ての数え) は hfs と符号の kext の両方にある。符号の側を隠す (kxld が二重の定義で止まる)
common=(-c "-include$SRC/core/kext-config.h" -c -iquote"$SRC/core" -c -iquote"$SRC/hfs_encodings" -c "-I$SRC"
	-c "-idirafter$REPO/tools/wsl/hfs/include")
rm -rf "$OUT/HFSEncodings.kext" "$OUT/HFS.kext"
bash "$REPO/tools/wsl/mkkext.sh" -x -o "$OUT/HFSEncodings.kext" -p "$SRC/hfs_encodings/HFSEncodings-Info.plist" \
	-n HFSEncodings -b com.apple.filesystems.hfs.encodings.kext -v 1.0 "${common[@]}" -H _hfs_allocated -- \
	"$SRC"/hfs_encodings/*.c "$SRC/hfs_encodings/hfs_encodings_kext.cpp"
bash "$REPO/tools/wsl/mkkext.sh" -x -o "$OUT/HFS.kext" -p "$SRC/core/macosx-Info.plist" \
	-n HFS -b com.apple.filesystems.hfs.kext -v 715.120.4 "${common[@]}" -- "$SRC"/core/*.c "$SRC/core/hfs_iokit.cpp"
