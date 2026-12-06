#!/bin/bash
# yadokari-xnu の kext を作る (ソースから、案 A の WinPass 付きで)。
#   bash tools/wsl/mkkext.sh -o 出力.kext -p Info.plist -n 実行ファイル名 -b バンドルID -v 版 \
#        -s 開始の関数 -t 終わりの関数 [-x] [-c フラグ]... -- ソース...
#   -x: C++ の kext (今は C と同じ。.cpp は拡張子で C++ としてコンパイルする)
#   -c: コンパイルのフラグを足す (-D、-I など。何度でも)
#   -H: 記号を依存する kext から隠す (private extern。何度でも。Xcode の書き出しの一覧に当たる)
#
# 本物の kext と同じく Kernel.framework の見出し (xnu-make.sh installhdrs が $YX/build/xnu-dst に作る) に対して
# コンパイルし、コード生成のフラグ (-mkernel、-static、-O2、WinPass) は XNU のコンパイルの記録から取る。
#
# kext の形: ld64.lld は kext の形 (MH_KEXT_BUNDLE) も -r (オブジェクトをまとめる) も作れないので、各ソースを
# ビットコードにし (最適化なし)、llvm-link で 1 つにまとめてから、一度だけ最適化と WinPass を通して 1 個の MH_OBJECT に
# する。カーネルの kxld が MH_OBJECT の kext を受ける (パッチ 0008)。kmod_info は Xcode が作るものと同じ
# (KMOD_EXPLICIT_DECL、_realmain / _antimain)
set -euo pipefail
YX=${YX:-/root/yx}
XNU_CONFIG=${XNU_CONFIG:-RELEASE}
T=$YX/build/xnu-obj/${XNU_CONFIG}_X86_64
KF=$YX/build/xnu-dst/System/Library/Frameworks/Kernel.framework/Versions/A
SKF=$YX/sdk/System/Library/Frameworks/Kernel.framework/Versions/A
LLVM=/usr/lib/llvm-21/bin
OUT= PLIST= EXE= BID= VER= START= STOP= CXX=0
extra=()
hide=()
while [ $# -gt 0 ]; do
	case "$1" in
	-o) OUT=$2; shift 2 ;;
	-p) PLIST=$2; shift 2 ;;
	-n) EXE=$2; shift 2 ;;
	-b) BID=$2; shift 2 ;;
	-v) VER=$2; shift 2 ;;
	-s) START=$2; shift 2 ;;
	-t) STOP=$2; shift 2 ;;
	-x) CXX=1; shift ;;
	-c) extra+=("$2"); shift 2 ;;
	-H) hide+=(-H "$2"); shift 2 ;;
	--) shift; break ;;
	*) echo "mkkext: 知らない引数 $1" >&2; exit 2 ;;
	esac
done
[ -n "$OUT" ] && [ -n "$PLIST" ] && [ -n "$EXE" ] && [ -n "$BID" ] && [ -n "$VER" ] && [ $# -gt 0 ] ||
	{ echo "mkkext: -o -p -n -b -v とソースが要る" >&2; exit 2; }
[ -d "$KF/PrivateHeaders" ] || { echo "Kernel.framework の見出しが無い。先に xnu-make.sh installhdrs" >&2; exit 1; }
flags_from() {
python3 -I - "$1" <<'PY'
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
}
# C は osfmk の sched_prim.o、C++ は iokit の IOService.cpo (-fapple-kext など、XNU の IOKit と同じ) の記録から
mapfile -t base < <(flags_from "$T/osfmk/$XNU_CONFIG/sched_prim.o.json")
mapfile -t basecxx < <(flags_from "$T/iokit/$XNU_CONFIG/IOService.cpo.json")
defs=(-DKERNEL -DKERNEL_PRIVATE -DPRIVATE -DAPPLE -DYDK_XNU_USER=1)
incs=(-I"$KF/PrivateHeaders" -I"$KF/Headers" -idirafter "$SKF/PrivateHeaders" -idirafter "$SKF/Headers"
	-idirafter "$YX/xnu/EXTERNAL_HEADERS" -idirafter "$(dirname "$0")/libpthread/include")
W=$(mktemp -d)
trap 'rm -rf "$W"' EXIT
# kmod_info (Xcode が kext ごとに作る <名前>_info.c と同じ)
{
	echo '#include <mach/mach_types.h>'
	echo 'extern kern_return_t _start(kmod_info_t *, void *);'
	echo 'extern kern_return_t _stop(kmod_info_t *, void *);'
	[ -n "$START" ] && echo "extern kern_return_t $START(kmod_info_t *, void *);"
	[ -n "$STOP" ] && echo "extern kern_return_t $STOP(kmod_info_t *, void *);"
	echo "__attribute__((visibility(\"default\"))) KMOD_EXPLICIT_DECL($BID, \"$VER\", _start, _stop)"
	echo "__private_extern__ kmod_start_func_t *_realmain = ${START:-0};"
	echo "__private_extern__ kmod_stop_func_t *_antimain = ${STOP:-0};"
	echo '__private_extern__ int _kext_apple_cc = __APPLE_CC__;'
	# __dso_handle: リンカーが image の Mach-O ヘッダに置く記号 (os_log が渡す)。MH_OBJECT の kext には無いので置く。
	# yadokari-xnu のカーネルは KCFormatStatic で、os_log はこれを使わず KC の基点を使う (libkern/os/log.c)
	echo '__attribute__((visibility("hidden"))) const char __dso_handle = 0;'
} >"$W/kmod_info.c"
# _start / _stop (kmod_info の入口)。今の libkern/kmod の cplus_start.c は空で、C++ の kext も c_start の _start が
# _realmain を呼ぶ (C++ の静的な初期化は OSKext が OSRuntimeInitializeCPP でする)
kmod=("$YX/xnu/libkern/kmod/c_start.c" "$YX/xnu/libkern/kmod/c_stop.c")
export YDKWIN_CHECK=${YDKWIN_CHECK:-1}
bcs=()
i=0
for src in "$@" "$W/kmod_info.c" "${kmod[@]}"; do
	case "$src" in
	*.cpp | *.cc) lang=(-xc++); fl=("${basecxx[@]}" -fno-rtti -fno-exceptions) ;;
	*) lang=(-xc); fl=("${base[@]}") ;;
	esac
	i=$((i + 1))
	# ビットコードまで (最適化と WinPass はまとめた後で一度だけ)
	# kext 自身の見出し (-c で渡すもの) を Kernel.framework より先に探す (古い版の同じ名前の見出しがある。IOGraphics)
	$LLVM/clang "${lang[@]}" "$src" -c -emit-llvm -Xclang -disable-llvm-passes -o "$W/$i.bc" "${fl[@]}" "${defs[@]}" \
		"${extra[@]}" "${incs[@]}" -g0 -fno-jump-tables -Wno-everything ||
		{ echo "mkkext: コンパイルに失敗: $src" >&2; exit 1; }
	bcs+=("$W/$i.bc")
done
$LLVM/llvm-link "${bcs[@]}" -o "$W/all.bc"
# -g0: MH_OBJECT の kext は 1 つのセグメントに全部のセクションを入れるので、DWARF (__debug_*) も kxld が置こうとする
# -fno-jump-tables: switch の表 (32 ビットの差の表。SUBTRACTOR と 32 ビットの UNSIGNED) をカーネルの kxld は扱えない
$LLVM/clang -c "$W/all.bc" -o "$W/$EXE" "${base[@]}" -g0 -Qunused-arguments -Wno-everything
# GOT を除く (ld64 の -kext と同じ。カーネルの kxld は GOT を作らない)
python3 -I "$(dirname "$0")/kextgot.py" "${hide[@]}" "$W/$EXE"
mkdir -p "$OUT/Contents/MacOS"
cp "$W/$EXE" "$OUT/Contents/MacOS/$EXE"
python3 -I - "$PLIST" "$OUT/Contents/Info.plist" "$EXE" "$BID" "$VER" <<'PY'
import plistlib, sys
src, dst, exe, bid, ver = sys.argv[1:6]
with open(src, "rb") as f:
	raw = f.read()
# Xcode の変数を埋める (pthread-Info.plist など)
for k, v in (("${EXECUTABLE_NAME}", exe), ("$(PRODUCT_BUNDLE_IDENTIFIER)", bid), ("${PRODUCT_NAME}", exe),
             ("$(EXECUTABLE_NAME)", exe), ("${PRODUCT_BUNDLE_IDENTIFIER}", bid)):
	raw = raw.replace(k.encode(), v.encode())
pl = plistlib.loads(raw)
pl["CFBundleExecutable"] = exe
pl["CFBundleIdentifier"] = bid
# Xcode が前処理で埋める版 (hfs の HFS_KEXT_VERSION など、数字の無いもの) は -v の版にする
for k in ("CFBundleVersion", "CFBundleShortVersionString"):
	if k in pl and not any(ch.isdigit() for ch in str(pl[k])):
		pl[k] = ver
with open(dst, "wb") as f:
	plistlib.dump(pl, f)
PY
echo "kext: $OUT ($($LLVM/llvm-objdump --macho --private-header "$OUT/Contents/MacOS/$EXE" | awk '/MH_MAGIC/{print $5}'))"
