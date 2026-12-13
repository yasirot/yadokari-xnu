#!/bin/zsh
# bench-ub.zsh の 2 回版 (12-13): ログインの直後と、60 秒待った後に同じ ubench を走らせ、out1.txt と out2.txt に。
# 裏の仕事 (ログイン直後) で遅いのか、いつも遅いのかを分ける。args.txt があれば ubench に渡す
D=/Volumes/ydk
W=/tmp/ydkub.$$
mkdir -p $W
cp $D/ubench $W/ubench && chmod +x $W/ubench
args=()
[[ -f $D/args.txt ]] && args=(${=$(<$D/args.txt)})
$W/ubench $args > $D/out1.txt 2>> $D/log.txt
sleep 60
$W/ubench $args > $D/out2.txt 2>> $D/log.txt
ps -axo pid,pcpu,comm -r | head -n 15 > $D/ps.txt
rm -rf $W
echo done > $D/done.txt
sync
