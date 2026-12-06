#!/bin/bash
# libpthread の kern/ (pthread の kext、com.apple.kec.pthread) を、案 A の WinPass 付きでオブジェクトにする。
#   tools\wsl.ps1 libpthread/build.sh [出力のディレクトリ]
# libpthread のソースは $YX/src/libpthread-<版> (LIBPTHREAD_TAG。無ければ clone する。手を入れない)。
# 本物の kext と同じく、XNU の内側ではなく Kernel.framework の見出し (xnu-make.sh installhdrs が $YX/build/xnu-dst に
# 作る) に対してコンパイルする。コード生成のフラグ (-mkernel、-static、WinPass など) は XNU のコンパイルの記録
# (osfmk の sched_prim.o) から、探す場所と定義を除いて取る。定義は libpthread の xcodescripts/kext.xcconfig と同じ。
# TargetConditionals.h は SDK に無いので tools/wsl/libpthread/include の最小のものを使う。
set -euo pipefail
YX=${YX:-/root/yx}
REPO=$(cd "$(dirname "$0")/../../.." && pwd)
TAG=$(tr -d ' \r\n' <"$REPO/LIBPTHREAD_TAG")
LP=$YX/src/$TAG
OUT=${1:-$YX/build/libpthread-obj}
XNU_CONFIG=${XNU_CONFIG:-RELEASE}
T=$YX/build/xnu-obj/${XNU_CONFIG}_X86_64
KF=$YX/build/xnu-dst/System/Library/Frameworks/Kernel.framework/Versions/A
if [ ! -d "$LP/.git" ]; then
	git -c advice.detachedHead=false clone -q --depth 1 --branch "$TAG" https://github.com/apple-oss-distributions/libpthread "$LP"
fi
[ -d "$KF/PrivateHeaders" ] || { echo "Kernel.framework の見出しが無い。先に xnu-make.sh installhdrs" >&2; exit 1; }
mapfile -t base < <(python3 -I - "$T/osfmk/$XNU_CONFIG/sched_prim.o.json" <<'PY'
import json, sys
d = json.loads(open(sys.argv[1]).read().strip().rstrip(","))
args = d["arguments"][1:]
src = d["file"]
out, skip = [], 0
for a in args:
	if skip:
		skip -= 1
		continue
	if a in ("-o", "-MF", "-MT", "-MQ", "-I", "-D", "-include", "-isystem", "-iquote", "-idirafter"):
		skip = 1
		continue
	if a in ("-c", "-MD", "-MMD", src) or a.startswith(("-x", "-I", "-D", "-include", "-isystem", "-iquote", "-idirafter")):
		continue
	out.append(a)
print("\n".join(out))
PY
)
defs=(-DKERNEL -DKERNEL_PRIVATE -DXNU_KERNEL_PRIVATE -DMACH_KERNEL_PRIVATE -DPRIVATE -DAPPLE -DABSOLUTETIME_SCALAR_TYPE
	-DNEEDS_SCHED_CALL_T -D__PTHREAD_EXPOSE_INTERNALS__ -DMACH_ASSERT=1 -DDEBUG=1 -DYDK_XNU_USER=1
	# XNU の dylib に静的にリンクする間は、kext の中の名前でカーネルのものとぶつかるものを替える (kext なら別の名前空間)
	-Dpthread_kern=ydk_lp_pthread_kern -Dcurrent_uthread=ydk_lp_current_uthread)
# 偽の SDK の Kernel.framework (Availability の見出しなど。tools/wsl の SDK の作り方を参照) も本物の SDK と同じく探す
SKF=$YX/sdk/System/Library/Frameworks/Kernel.framework/Versions/A
incs=(-iquote "$LP" -I"$KF/PrivateHeaders" -I"$KF/Headers" -idirafter "$SKF/PrivateHeaders" -idirafter "$SKF/Headers"
	-idirafter "$LP/private" -idirafter "$LP/include" -idirafter "$REPO/tools/wsl/libpthread/include")
mkdir -p "$OUT"
export YDKWIN_CHECK=${YDKWIN_CHECK:-1}
for f in kern_init kern_support kern_synch; do
	/usr/lib/llvm-21/bin/clang -xc "$LP/kern/$f.c" -c -o "$OUT/$f.o" "${base[@]}" "${defs[@]}" "${incs[@]}" -Wno-everything ||
		{ echo "libpthread のコンパイルに失敗: $f" >&2; exit 1; }
done
echo "libpthread ($TAG): $OUT/{kern_init,kern_support,kern_synch}.o"
