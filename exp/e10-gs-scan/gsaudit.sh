#!/bin/bash
# E10 段取り 3: hostfs の書き換えの監査を WSL で動かす (gsaudit.c を作り、記録ごとに動かし、gsreport.py でまとめる)。
#   bash exp/e10-gs-scan/gsaudit.sh <XED のディレクトリ> <出力のディレクトリ> <キャッシュの本体> <関数の先頭の区切りの記録> <記録>...
# 記録は Windows で ydkd-xnu を YDK_GS_TRAMP=1 YDK_HOSTFS_DUMP=<記録> で動かして作る (--hostdir にキャッシュと dyld。
# YDK_HOSTFS_NOFS=1 で関数の先頭でやり直さない版)。関数の先頭の区切りの記録は、やり直す版の記録 (XED と jump table の
# 見つけ方が使う)。gsreport.py は最初の記録を「前」、最後の記録を「後」として比べる。
# XED: git clone https://github.com/intelxed/xed と mbuild を並べ、xed で python3 mfile.py --jobs=16 examples (約 1 分)。
set -eu
cd "$(dirname "$0")/../.."
XED=$1 O=$2 DSC=$3 FR=$4
shift 4
mkdir -p "$O"
gcc -O2 -Wall -o "$O/gsaudit" exp/e10-gs-scan/gsaudit.c src/core/x86dec.c -I"$XED/obj/wkit/include" "$XED/obj/wkit/lib/libxed.a"
python3 -I exp/e10-gs-scan/dice.py "$DSC" >"$O/dice.txt"
outs=()
for d in "$@"; do
	o="$O/audit-$(basename "$d").txt"
	"$O/gsaudit" --dump="$d" --fr="$FR" --root="$(pwd)" --dice="$O/dice.txt" --jobs=12 >"$o"
	outs+=("$o")
done
python3 -I exp/e10-gs-scan/gsreport.py "${outs[@]}" "$DSC.map" >"$O/report.txt"
cat "$O/report.txt"
