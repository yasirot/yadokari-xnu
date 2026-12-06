#!/bin/bash
# iig の出力を利用者の Mac で作るための pack を作る (tools/mac/iig-gen.sh に渡す)。
#   tools\wsl.ps1 iig-pack.sh
# 先に `xnu-make.sh -k installhdrs` を動かし、$YX/build/iig-requests.txt (代わりの iig が記録した引数) を作っておく。
# 中身: XNU_TAG、iig-requests.txt、obj/bsd (ビルドで生成した bsd のヘッダ。iig が -I で読む)
# できるもの: リポジトリの build/iig-pack.tar.gz
set -euo pipefail
REPO=$(cd "$(dirname "$0")/../.." && pwd)
YX=${YX:-/root/yx}
REQ=$YX/build/iig-requests.txt
[ -s "$REQ" ] || { echo "iig の要求が無い ($REQ)。先に xnu-make.sh -k installhdrs" >&2; exit 1; }
T=$(mktemp -d)
trap 'rm -rf "$T"' EXIT
cp "$REPO/XNU_TAG" "$T/"
sort -u "$REQ" >"$T/iig-requests.txt"
mkdir -p "$T/obj"
cp -r "$YX/build/xnu-obj/bsd" "$T/obj/"
mkdir -p "$REPO/build"
tar -czf "$REPO/build/iig-pack.tar.gz" -C "$T" .
echo "$(wc -l <"$T/iig-requests.txt") 個の要求を $REPO/build/iig-pack.tar.gz にまとめた ($(du -h "$REPO/build/iig-pack.tar.gz" | cut -f1))"
