#!/bin/bash
# Mac で作った iig の出力 (tools/mac/iig-gen.sh の iig-out.tar.gz) を $YX/iig-out に取り込む。
#   tools\wsl.ps1 iig-import.sh [iig-out.tar.gz]
# 既定はリポジトリの build/iig-out.tar.gz。取り込む前に、各出力の元の .iig の sha256 が今の作業用のツリーと合うかを確かめる。
# 出力は Apple の道具が作ったものなので、リポジトリには入れない。
set -euo pipefail
REPO=$(cd "$(dirname "$0")/../.." && pwd)
YX=${YX:-/root/yx}
IN=${1:-$REPO/build/iig-out.tar.gz}
DEST=${IIG_OUT:-$YX/iig-out}
T=$(mktemp -d)
trap 'rm -rf "$T"' EXIT
tar -xzf "$IN" -C "$T" 2>/dev/null || tar -xzf "$IN" -C "$T"
# macOS の tar が付ける AppleDouble (._*) は使わない
find "$T" -name '._*' -delete
n=0
for s in "$T"/*.iig.sha256; do
	base=$(basename "$s" .iig.sha256)
	src=$(find "$YX/xnu/iokit" -name "$base.iig" | head -1)
	[ -n "$src" ] || { echo "$base.iig が作業用のツリーに無い" >&2; exit 1; }
	[ "$(cut -d' ' -f1 "$s")" = "$(sha256sum "$src" | cut -d' ' -f1)" ] ||
		{ echo "$base: 出力の元の .iig と、作業用のツリーの .iig が違う" >&2; exit 1; }
	[ -s "$T/$base.h" ] && [ -s "$T/$base.iig.cpp" ] || { echo "$base: .h か .iig.cpp が無い" >&2; exit 1; }
	n=$((n + 1))
done
rm -rf "$DEST"
mkdir -p "$DEST"
cp "$T"/* "$DEST/"
echo "$n 個の iig の出力を取り込んだ ($DEST)"
