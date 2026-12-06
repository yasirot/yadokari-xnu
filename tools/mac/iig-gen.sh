#!/bin/bash
# 利用者の Mac で、XNU の DriverKit の .iig から iig の出力を作る (iig は Xcode にだけあり、公開されていない)。
# WSL の側の tools/wsl/iig-pack.sh が作った iig-pack.tar.gz を受け、iig-out.tar.gz を作る。
#
#   bash iig-gen.sh iig-pack.tar.gz [出力先 (既定 ./iig-out.tar.gz)]
#
# 要るもの: Xcode (xcrun -find iig が通ること)、git、ネットワーク (XNU の同じタグを clone する)。
# Arm の Mac でも Intel の Mac でもよい (iig の出力は C++ のソースで、ターゲットは引数の -x c++ などで決まる)。
# やること:
# 1. pack を展開し、XNU_TAG のタグの XNU を作業用のディレクトリに浅く clone する
# 2. 記録された引数の、WSL のパス (/root/yx/xnu、/root/yx/build/xnu-obj、-isysroot /root/yx/sdk) を
#    Mac のもの (clone した XNU、pack の中の生成済みのヘッダ、Xcode の macOS の SDK) に置き換える
# 3. 元の .iig の sha256 が記録と同じかを確かめてから、xcrun iig を同じ引数で動かす
# 4. <名前>.h、<名前>.iig.cpp、<名前>.iig.sha256 を集めて tar にする
#
# 試すとき (Mac でなくても): IIG に iig の代わりのコマンド、SDK に SDK のパスを与えると、xcrun を使わない。
set -euo pipefail
PACK=${1:?使い方: iig-gen.sh iig-pack.tar.gz [出力先]}
OUT=${2:-$PWD/iig-out.tar.gz}
case "$OUT" in /*) ;; *) OUT=$PWD/$OUT ;; esac
IIG=${IIG:-$(xcrun -find iig)}
SDK=${SDK:-$(xcrun --sdk macosx --show-sdk-path)}
sha256() { if command -v shasum >/dev/null; then shasum -a 256 "$1"; else sha256sum "$1"; fi | cut -d' ' -f1; }

T=$(mktemp -d "${TMPDIR:-/tmp}/iig-gen.XXXXXX")
trap 'rm -rf "$T"' EXIT
tar -xzf "$PACK" -C "$T"
TAG=$(tr -d ' \r\n' <"$T/XNU_TAG")
echo "XNU $TAG を clone する"
git -c advice.detachedHead=false clone -q --depth 1 --branch "$TAG" https://github.com/apple-oss-distributions/xnu "$T/xnu"
echo "iig: $IIG"
echo "SDK: $SDK"
mkdir -p "$T/out"
n=0
while IFS= read -r line; do
	[ -n "$line" ] || continue
	want=$(printf '%s' "$line" | cut -f2)
	rest=$(printf '%s' "$line" | cut -f3-)
	eval "args=($(printf '%s' "$rest" | tr '\t' ' '))"
	# WSL のパスを Mac のものに置き換える
	for i in "${!args[@]}"; do
		a=${args[$i]}
		a=${a//\/root\/yx\/build\/xnu-obj/$T/obj}
		a=${a//\/root\/yx\/xnu/$T/xnu}
		a=${a//\/root\/yx\/sdk/$SDK}
		args[$i]=$a
	done
	def= header= impl=
	for ((i = 0; i < ${#args[@]}; i++)); do
		case "${args[$i]}" in
		--def) def=${args[$((i + 1))]} ;;
		--header) header=${args[$((i + 1))]} ;;
		--impl) impl=${args[$((i + 1))]} ;;
		esac
	done
	base=$(basename "$def" .iig)
	have=$(sha256 "$def")
	if [ "$have" != "$want" ]; then
		echo "$base.iig の sha256 が記録と違う (clone した $TAG と WSL の作業用のツリーが違う)" >&2
		exit 1
	fi
	w=$T/work/$base
	mkdir -p "$w"
	(cd "$w" && "$IIG" "${args[@]}") || { echo "$base: iig が失敗した" >&2; exit 1; }
	cp "$w/$header" "$T/out/$base.h"
	cp "$w/$impl" "$T/out/$base.iig.cpp"
	echo "$have  $base.iig" >"$T/out/$base.iig.sha256"
	n=$((n + 1))
	echo "  $base"
done <"$T/iig-requests.txt"
# AppleDouble (._*) と拡張属性を入れない
COPYFILE_DISABLE=1 tar -czf "$OUT" -C "$T/out" .
echo "$n 個の出力を $OUT にまとめた。Windows のリポジトリの build/iig-out.tar.gz に置き、tools\\wsl.ps1 iig-import.sh で取り込む"
