#!/bin/bash
# XNU の作業用のツリーを WSL の中 ($YX、既定 /root/yx) に作る。ref/ の clone は使わない。
#   tools\wsl.ps1 xnu-tree.sh
# - $YX/src/<タグ>: タグを浅く clone したもの (手を入れない)
# - $YX/xnu: そこへ patches/xnu/NNNN-*.patch を番号の順に当てたもの (毎回作り直す)
# タグは XNU_TAG (リポジトリの直下) に書く。yadokari の LKL_COMMIT と patches/lkl と同じ形。
set -euo pipefail
REPO=$(cd "$(dirname "$0")/../.." && pwd)
YX=${YX:-/root/yx}
TAG=$(tr -d ' \r\n' <"$REPO/XNU_TAG")
SRC=$YX/src/$TAG
mkdir -p "$YX/src"
if [ ! -d "$SRC/.git" ]; then
	git -c advice.detachedHead=false clone -q --depth 1 --branch "$TAG" https://github.com/apple-oss-distributions/xnu "$SRC"
fi
echo "xnu: $TAG $(git -C "$SRC" rev-parse --short HEAD)、ファイル $(git -C "$SRC" ls-files | wc -l)、シンボリックリンク $(git -C "$SRC" ls-files -s | grep -c '^120000' || true)"
# 前のツリーは、時刻の比べのために最後まで残す
rm -rf "$YX/xnu.old"
[ -d "$YX/xnu" ] && mv "$YX/xnu" "$YX/xnu.old"
git -C "$SRC" worktree prune
cp -a "$SRC" "$YX/xnu"
rm -rf "$YX/xnu/.git"
n=0
for p in "$REPO"/patches/xnu/[0-9][0-9][0-9][0-9]-*.patch; do
	[ -e "$p" ] || continue
	patch -s -p1 -d "$YX/xnu" <"$p"
	n=$((n + 1))
done
# 時刻: make が作り直す範囲を、中身が変わったファイルだけにする。前か今のパッチが触るファイルのうち、前のツリーと
# 中身が同じものは前の時刻に戻し、違うものは今にする (パッチを外したファイルは cp -a でタグの古い時刻に戻り、
# make が作り直さなかった。config/MASTER から mockfs を外したときに起きた)
LIST=$YX/build/xnu-patched-files.txt
NEW=$(cat "$REPO"/patches/xnu/[0-9][0-9][0-9][0-9]-*.patch 2>/dev/null | sed -n 's|^+++ b/\([^[:space:]]*\).*|\1|p' | sort -u)
mkdir -p "$YX/build"
changed=0
while read -r f; do
	[ -n "$f" ] && [ -e "$YX/xnu/$f" ] || continue
	if [ -e "$YX/xnu.old/$f" ] && cmp -s "$YX/xnu/$f" "$YX/xnu.old/$f"; then
		touch -r "$YX/xnu.old/$f" "$YX/xnu/$f"
	else
		touch "$YX/xnu/$f"
		changed=$((changed + 1))
	fi
done < <({ [ -f "$LIST" ] && cat "$LIST"; echo "$NEW"; } | sort -u)
echo "$NEW" >"$LIST"
rm -rf "$YX/xnu.old"
echo "中身が変わったファイル $changed 個"
echo "パッチ $n 本を当てた: $YX/xnu"
# APSL 2.0 の 2.2 (b) のライセンス表示 (変えたこと、変えた日、Exhibit A) が無いパッチを知らせる (止めはしない)
python3 "$REPO/tools/patch-notice.py" --check || echo "注意: 上のパッチに APSL のライセンス表示が無い (python3 tools/patch-notice.py で入れる)"
