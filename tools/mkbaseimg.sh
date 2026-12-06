#!/bin/bash
# macOS の Recovery の BaseSystem.dmg (UDIF、圧縮) を、生のディスクのイメージ (GPT と区画そのまま) にする。
#   bash tools/mkbaseimg.sh <BaseSystem.dmg> <出力.img>
# ydkd-xnu の --disk=出力.img で XNU のディスク (disk0、区画は disk0s1 …) になる。7-Zip (scoop の 7z) で dmg を
# 区画ごと (MBR、GPT、HFS+ の区画、空き …) に取り出し、番号の順につなぐ (取り出した区画は元の並びのまま)
set -euo pipefail
DMG=${1:?BaseSystem.dmg}
OUT=${2:?出力.img}
Z=$(bash "$(dirname "$0")/find-7z.sh")
W=$(mktemp -d "$(dirname "$OUT")/mkbaseimg.XXXX")
trap 'rm -rf "$W"' EXIT
"$Z" x -y -tdmg -o"$W" "$DMG" >/dev/null
: >"$OUT"
# 名前に空白がある (1.Primary GPT Header など)
ls "$W" | sort -n | while IFS= read -r f; do
	cat "$W/$f" >>"$OUT"
	echo "  $f ($(stat -c %s "$W/$f") バイト)"
done
echo "イメージ: $OUT ($(stat -c %s "$OUT") バイト)"
