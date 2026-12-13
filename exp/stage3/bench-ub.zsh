#!/bin/zsh
# exp/stage3/cmd-run.ps1 で、macOS 全体の上で ubench を走らせる (12-13)。結果は /Volumes/ydk/out.txt に ubench の行のまま。
# 引数を付けた時は ubench にそのまま渡す (名前の前方一致)。UB_ARGS の環境変数は ydkclip から渡せないので、ファイル args.txt を読む
D=/Volumes/ydk
W=/tmp/ydkub.$$
mkdir -p $W
cp $D/ubench $W/ubench && chmod +x $W/ubench
args=()
[[ -f $D/args.txt ]] && args=(${=$(<$D/args.txt)})
$W/ubench $args > $D/out.txt 2>> $D/log.txt
rm -rf $W
echo done > $D/done.txt
sync
