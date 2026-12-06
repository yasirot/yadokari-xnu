#!/bin/sh
# ydkclip を組む (本物の Mac で。Xcode か Command Line Tools)。出力は引数の場所 (既定 ./ydkclip)。ad-hoc 署名
#   sh build.sh [出力]
# -mno-red-zone: ydkproc ではトラップのたびに Windows が例外の記録を rsp のすぐ下に積むので、自分で作るものは red zone を
# 使わせない (tools/wsl/userland-build.sh と同じ)
set -e
out=${1:-./ydkclip}
cd "$(dirname "$0")"
xcrun clang -arch x86_64 -mmacosx-version-min=11.0 -O2 -fobjc-arc -mno-red-zone -Wall \
	-framework AppKit -o "$out" ydkclip.m
codesign -f -s - "$out"
echo "組んだ: $out"
