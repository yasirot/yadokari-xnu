#!/bin/bash
# libpthread の kern/ を本物の kext (com.apple.kec.pthread、pthread.kext) にする。
#   tools\wsl.ps1 libpthread/build-kext.sh <出力のディレクトリ>
# 出力のディレクトリに pthread.kext を作る (ydkd-xnu が起動時の kext として渡す xnu-kexts)。カーネルは起動の早い所で
# AppleKernelExternalComponent の kext (com.apple.kec.*) を読み込むので、最初のユーザーのプロセスより前に登録される。
# 定義は libpthread の xcodescripts/kext.xcconfig と同じ (build.sh の静的にリンクする版から、名前の付け替えを除いたもの)
set -euo pipefail
YX=${YX:-/root/yx}
REPO=$(cd "$(dirname "$0")/../../.." && pwd)
TAG=$(tr -d ' \r\n' <"$REPO/LIBPTHREAD_TAG")
LP=$YX/src/$TAG
OUT=${1:?出力のディレクトリ}
if [ ! -d "$LP/.git" ]; then
	git -c advice.detachedHead=false clone -q --depth 1 --branch "$TAG" https://github.com/apple-oss-distributions/libpthread "$LP"
fi
c=()
for f in -DXNU_KERNEL_PRIVATE -DMACH_KERNEL_PRIVATE -DABSOLUTETIME_SCALAR_TYPE -DNEEDS_SCHED_CALL_T \
	-D__PTHREAD_EXPOSE_INTERNALS__ -DMACH_ASSERT=1 -DDEBUG=1 -iquote"$LP" -idirafter"$LP/private" -idirafter"$LP/include"; do
	c+=(-c "$f")
done
rm -rf "$OUT/pthread.kext"
bash "$REPO/tools/wsl/mkkext.sh" -o "$OUT/pthread.kext" -p "$LP/kern/pthread-Info.plist" -n pthread \
	-b com.apple.kec.pthread -v 1.0.0d1 -s pthread_start -t pthread_stop "${c[@]}" -- \
	"$LP/kern/kern_init.c" "$LP/kern/kern_support.c" "$LP/kern/kern_synch.c"
