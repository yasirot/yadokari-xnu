#!/bin/sh
# yadokari-xnu: busybox の Kbuild が built-in.o を作る「ld -r」の代わり。ld64.lld には -r が無いので、出力の名前の
# 空のファイルを作るだけにする (最後のリンクは userland-build.sh が、できたオブジェクトと lib.a を集めて行う)
out=
while [ $# -gt 0 ]; do
	case $1 in
	-o) out=$2; shift 2 ;;
	*) shift ;;
	esac
done
[ -n "$out" ] && : >"$out"
exit 0
