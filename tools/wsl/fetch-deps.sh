#!/bin/bash
# XNU のビルドが SDK から読む部品のソース (Apple の公開ソース) を $YX/src に取ってくる。タグは internal/design/x1-plan.md の表と同じ。
#   tools\wsl.ps1 fetch-deps.sh
set -euo pipefail
YX=${YX:-/root/yx}
mkdir -p "$YX/src"
for spec in AvailabilityVersions:AvailabilityVersions-157.2 libplatform:libplatform-375.120.2 \
	libdispatch:libdispatch-1542.100.32; do
	repo=${spec%%:*}
	tag=${spec#*:}
	d=$YX/src/$tag
	[ -d "$d/.git" ] || git -c advice.detachedHead=false clone -q --depth 1 --branch "$tag" \
		"https://github.com/apple-oss-distributions/$repo" "$d"
	echo "$tag $(git -C "$d" rev-parse --short HEAD)"
done
# ユーザーランド (userland-build.sh) の元のソース。配布元の tar を sha256 で確かめてからほどく
for spec in "musl-1.2.5|https://musl.libc.org/releases/musl-1.2.5.tar.gz|a9a118bbe84d8764da0ea0d28b3ab3fae8477fc7e4085d90102b8596fc7c75e4" \
	"busybox-1.37.0|https://busybox.net/downloads/busybox-1.37.0.tar.bz2|3311dff32e746499f4df0d5df04d7eb396382d7e108bb9250e7b519b837043a4"; do
	IFS='|' read -r name url sum <<<"$spec"
	d=$YX/src/$name
	if [ ! -d "$d" ]; then
		t=$YX/src/$(basename "$url")
		[ -f "$t" ] || { wget -q -O "$t.part" "$url" && mv "$t.part" "$t"; }
		echo "$sum  $t" | sha256sum -c --quiet || { echo "$name: sha256 が合わない ($t)" >&2; exit 1; }
		tar -xf "$t" -C "$YX/src"
	fi
	echo "$name"
done
