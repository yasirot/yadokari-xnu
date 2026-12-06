#!/bin/bash
# 差分試験 (tests/gstramp) の入力 build/gstramp/cache-forms.txt を作る (Apple のバイナリから取ったバイト列なので
# リポジトリには入れない。run.sh が mac_data のあるときに呼ぶ)。共有キャッシュと dyld の命令のセクションを x86dec で
# 線形スイープし (exp/e10-gs-scan/gscount.c)、%gs の接頭辞を持つ命令のバイト列を重ねずに並べる。屑 (ずれて読んだもの)
# も入るが、試験は gs_plan が GS_COMPACT / GS_GENERIC にしたものだけを走らせる。
#   bash tests/gstramp/mkforms.sh [mac_data の場所]   (PATH に MSYS2 の python3 と x86_64-w64-mingw32-gcc が要る)
# 出力の 1 行: バイト列 (16 進) 出た回数 出どころ (cache / dyld)
set -eu
cd "$(dirname "$0")/../.."
M=${1:-mac_data}
B=build/gstramp
mkdir -p "$B"
x86_64-w64-mingw32-gcc -O2 -o "$B/gscount.exe" exp/e10-gs-scan/gscount.c src/core/x86dec.c
python3 -I exp/e10-gs-scan/index.py "$M/System/Library/dyld/dyld_shared_cache_x86_64h" > "$B/cache-index.txt"
python3 -I tests/gstramp/dyldindex.py "$M/usr/lib/dyld" > "$B/dyld-index.txt"
"$B/gscount.exe" "$B/cache-index.txt" "$B/cache-sites.txt" > /dev/null
"$B/gscount.exe" "$B/dyld-index.txt" "$B/dyld-sites.txt" > /dev/null
{
	echo "# tests/gstramp/mkforms.sh が作る。バイト列 出た回数 出どころ"
	for src in cache dyld; do
		awk -v s=$src '{print $5, s}' "$B/$src-sites.txt" | sort | uniq -c | awk '{print $2, $1, $3}'
	done
} > "$B/cache-forms.txt.tmp"
mv "$B/cache-forms.txt.tmp" "$B/cache-forms.txt"
grep -vc '^#' "$B/cache-forms.txt"
