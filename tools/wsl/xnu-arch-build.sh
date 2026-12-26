#!/bin/bash
# arch 層 (src/xnu-arch/*.c) を XNU と同じフラグでコンパイルし、XNU の全体 (1089 個) から置き換える分を抜いて足し、
# dylib にリンクして、リポジトリの build/xnu.dylib に写す。
#   tools\wsl.ps1 xnu-arch-build.sh
# 先に xnu-make.sh で XNU を全部コンパイルしておく。
#
# 置き換えの表 (REPLACES): arch 層のファイル → 置き換える XNU のオブジェクト。フラグはそのオブジェクトのコンパイルの記録
# (.o.json) から取る (pexpert と osfmk ではマクロの定義が違う)。置き換えるものが無い新しいファイルは、osfmk の
# sched_prim.o のフラグを使う。
set -euo pipefail
YX=${YX:-/root/yx}
REPO=$(cd "$(dirname "$0")/../.." && pwd)
XNU_CONFIG=${XNU_CONFIG:-RELEASE}
T=$YX/build/xnu-obj/${XNU_CONFIG}_X86_64
OUT=$YX/build/xnu-arch-obj
# arch 層も XNU と同じフラグ (コンパイルの記録) で作るので、案 A のパスが入る。見張りは環境変数で読む
export YDKWIN_CHECK=${YDKWIN_CHECK:-1}
declare -A REPLACES=(
	[pe_kprintf.c]=pexpert/$XNU_CONFIG/pe_kprintf.o
	[machine_routines.c]=osfmk/$XNU_CONFIG/machine_routines.o
	[rtclock_ydk.c]=osfmk/$XNU_CONFIG/rtclock_native.o
	[cswitch_ydk.s]=osfmk/$XNU_CONFIG/cswitch.o
	[copyio_ydk.c]=osfmk/$XNU_CONFIG/copyio.o
	[serial_ydk.c]=pexpert/$XNU_CONFIG/pe_serial.o
	[mp_ydk.c]=osfmk/$XNU_CONFIG/mp_native.o
)
DEFAULT_FLAGS_FROM=osfmk/$XNU_CONFIG/sched_prim.o
# 置き換えないが、osfmk ではなくほかの所 (bsd など) のフラグでコンパイルするもの
declare -A FLAGS_FROM=(
	[pthread_ydk.c]=bsd/$XNU_CONFIG/pthread_shims.o
	[amfi_ydk.c]=libkern/$XNU_CONFIG/amfi.o
	[ramfs_ydk.c]=bsd/$XNU_CONFIG/devfs_vnops.o
	[hostfs_ydk.c]=bsd/$XNU_CONFIG/devfs_vnops.o
	[macf_ydk.c]=bsd/$XNU_CONFIG/ubc_subr.o
	[ingest_ydk.c]=bsd/$XNU_CONFIG/ubc_subr.o
	[dscfill_ydk.c]=bsd/$XNU_CONFIG/ubc_subr.o
	[threadname_ydk.c]=bsd/$XNU_CONFIG/ubc_subr.o
	[clip_ydk.c]=bsd/$XNU_CONFIG/ubc_subr.o
	[a64k_sysctl_ydk.c]=bsd/$XNU_CONFIG/ubc_subr.o
	[nvram_ydk.cpp]=iokit/$XNU_CONFIG/IOPlatformExpert.cpo
	[sep_ydk.cpp]=iokit/$XNU_CONFIG/IOPlatformExpert.cpo
	[aesaccel_ydk.cpp]=iokit/$XNU_CONFIG/IOPlatformExpert.cpo
)

[ -s "$T/link.filelist" ] || { echo "XNU のオブジェクトの一覧が無い。先に xnu-make.sh" >&2; exit 1; }
# arch 層のヘッダを WSL の中に写す (xnu-make.sh と同じ置き場所)
rm -rf "$YX/xnu-arch-include"
cp -a "$REPO/src/xnu-arch/include" "$YX/xnu-arch-include"
rm -rf "$OUT"
mkdir -p "$OUT"

# コンパイルの記録から、ソースと出力と依存の出力を除いたフラグを取り出す (1 行に 1 つ)
flags_of() {
	python3 -I - "$T/$1.json" <<'PY'
import json, sys
text = open(sys.argv[1]).read().strip().rstrip(",")
d = json.loads(text)
args = d["arguments"][1:]
src = d["file"]
out, skip = [], 0
for a in args:
	if skip:
		skip -= 1
		continue
	if a in ("-o", "-MF", "-MT", "-MQ"):
		skip = 1
		continue
	if a in ("-c", "-MD", "-MMD", src) or a.startswith("-x"):
		continue
	out.append(a)
print(d["directory"])
print("\n".join(out))
PY
}

# pthread: 既定は本物の kext (com.apple.kec.pthread。起動時の kext として xnu-kexts に置く)。YDK_PTHREAD=static で
# 以前のように libpthread の kern/ を dylib に静的にリンクする (kext の読み込みを使わずに比べるとき)
YDK_PTHREAD=${YDK_PTHREAD:-kext}
archdefs=()
[ "$YDK_PTHREAD" = static ] && archdefs+=(-DYDK_PTHREAD_STATIC=1)
objs=()
for src in "$REPO"/src/xnu-arch/*.c; do
	name=$(basename "$src")
	from=${REPLACES[$name]:-${FLAGS_FROM[$name]:-$DEFAULT_FLAGS_FROM}}
	mapfile -t fl < <(flags_of "$from")
	dir=${fl[0]}
	o=$OUT/${name%.c}.o
	(cd "$dir" && /usr/lib/llvm-21/bin/clang -xc "$src" -c -o "$o" "${fl[@]:1}" "${archdefs[@]}" -Wno-everything) ||
		{ echo "arch 層のコンパイルに失敗: $name" >&2; exit 1; }
	objs+=("$o")
done
# C++ (.cpp): libkern の OSDictionary.cpo のフラグ (-fapple-kext ではない、カーネルの中の C++)
for src in "$REPO"/src/xnu-arch/*.cpp; do
	[ -e "$src" ] || continue
	name=$(basename "$src")
	mapfile -t fl < <(flags_of "${FLAGS_FROM[$name]:-libkern/$XNU_CONFIG/OSDictionary.cpo}")
	dir=${fl[0]}
	o=$OUT/${name%.cpp}.o
	(cd "$dir" && /usr/lib/llvm-21/bin/clang -xc++ "$src" -c -o "$o" "${fl[@]:1}" "${archdefs[@]}" -Wno-everything) ||
		{ echo "arch 層のコンパイルに失敗: $name" >&2; exit 1; }
	objs+=("$o")
done
# アセンブリ (.s): XNU の .s と同じく C の前処理を通す。フラグは置き換えるオブジェクトが .s なので記録が無く、
# 既定 (sched_prim.o) のものを使う。assym.s (genassym の出力) は osfmk のビルドのディレクトリにある
for src in "$REPO"/src/xnu-arch/*.s; do
	[ -e "$src" ] || continue
	name=$(basename "$src")
	mapfile -t fl < <(flags_of "$DEFAULT_FLAGS_FROM")
	dir=${fl[0]}
	o=$OUT/${name%.s}.o
	(cd "$dir" && /usr/lib/llvm-21/bin/clang -x assembler-with-cpp -DASSEMBLER -D__ASSEMBLER__ "$src" -c -o "$o" "${fl[@]:1}" -I"$T/osfmk/$XNU_CONFIG" -Wno-everything) ||
		{ echo "arch 層のアセンブルに失敗: $name" >&2; exit 1; }
	objs+=("$o")
done

# pthread を静的にリンクするとき (YDK_PTHREAD=static): libpthread の kern/ (tools/wsl/libpthread/build.sh)
if [ "$YDK_PTHREAD" = static ]; then
	bash "$REPO/tools/wsl/libpthread/build.sh" "$OUT/libpthread" | tail -1
	objs+=("$OUT"/libpthread/kern_init.o "$OUT"/libpthread/kern_support.o "$OUT"/libpthread/kern_synch.o)
fi

# リンクの一覧: XNU の全体から置き換える分を抜き、arch 層を足す
LIST=$YX/build/xnu-arch.filelist
{
	cat "$T/link.filelist"
	for o in nonlto.o version.o lastkerneldataconst.o lastkernelconstructor.o; do echo "$T/$o"; done
} | grep -v -F -x -f <(for k in "${!REPLACES[@]}"; do echo "$T/${REPLACES[$k]}"; done) >"$LIST"
printf '%s\n' "${objs[@]}" >>"$LIST"
echo "arch 層 ${#objs[@]} 個をコンパイルし、置き換え ${#REPLACES[@]} 個を抜いた"
# kext の名前 (config/*.exports の「名前:本体」の別名) で呼ぶ所: 静的にリンクした libpthread が使うもの。kext なら
# kxld が KPI の symbol set から解決する
# XNU 自身も呼ぶ別名 (本物のカーネルのリンクと同じ): IOKit の IOMemoryDescriptor::doUnmap などが mach_vm_deallocate を
# 呼ぶが、vm_user.c が定義するのは mach_vm_deallocate_external など。無いと ydkd-xnu の「まだ無い記号」で止まった
# (Recovery の通常の起動で WindowServer が動き出した後)
KEXT_ALIASES="-alias _mach_vm_allocate_external _mach_vm_allocate -alias _mach_vm_deallocate_external _mach_vm_deallocate
	-alias _vm_allocate_external _vm_allocate"
[ "$YDK_PTHREAD" = static ] && KEXT_ALIASES="$KEXT_ALIASES -alias _kalloc_type_impl_external _kalloc_type_impl
	-alias _kfree_type_impl_external _kfree_type_impl -alias _vm_fault_external _vm_fault"
LINK_EXTRA="$KEXT_ALIASES" UNDEF=dynamic_lookup bash "$REPO/tools/wsl/xnu-link.sh" "$LIST" xnu
# ユーザーモードで誤動作する命令を含む関数の一覧 (ydkd-xnu が塞ぐ)
bash "$REPO/tools/wsl/xnu-insnscan.sh" "$LIST" | tail -1
# 写す先は XNU_DYLIB_OUT で変えられる (別の作業場所 YX=... で試すときに、動く版を壊さないように)
DYLIB_OUT=${XNU_DYLIB_OUT:-$REPO/build/xnu.dylib}
mkdir -p "$(dirname "$DYLIB_OUT")"
cp "$YX/build/xnu.dylib" "$DYLIB_OUT"
cp "$YX/build/xnu.dylib.poison" "$DYLIB_OUT.poison"
echo "写した: $DYLIB_OUT、$DYLIB_OUT.poison"
# 起動時の kext (System.kext の KPI の仮の kext)。ydkd-xnu は xnu.dylib の横の xnu-kexts を既定で渡す
python3 -I "$REPO/tools/wsl/mkkexts.py" "$YX/xnu" "$T/config" "$YX/build/xnu.dylib" \
	"$YX/build/xnu-obj/SETUP/kextsymboltool/kextsymboltool" "$(dirname "$DYLIB_OUT")/xnu-kexts"
# pthread の kext (既定)
if [ "$YDK_PTHREAD" != static ]; then
	bash "$REPO/tools/wsl/libpthread/build-kext.sh" "$(dirname "$DYLIB_OUT")/xnu-kexts" | tail -1
fi
# ディスク: IOStorageFamily (ソースから) と yadokari-xnu のディスクの kext (--disk のファイルを見せる)
bash "$REPO/tools/wsl/iostorage/build-kext.sh" "$(dirname "$DYLIB_OUT")/xnu-kexts" | grep "^kext:"
# HFS+ (ソースから。macOS の Recovery の BaseSystem は HFS+)
bash "$REPO/tools/wsl/hfs/build-kext.sh" "$(dirname "$DYLIB_OUT")/xnu-kexts" | grep "^kext:"
# 試験の kext (C++、kext から kext への継承。tests/kexts。起動時には渡さず、kextload で読み込む)
bash "$REPO/tests/kexts/build.sh" "$(dirname "$DYLIB_OUT")/test-kexts" | grep "^kext:"
# 入力: yadokari-xnu の入力の kext (--fb のウィンドウのキーボードとマウス)。IOHIDFamily (KDK の出来合いのもの。
# tools/mkhidkexts.sh) に依存するので、既定の置き場 (xnu-kexts) ではなく hid-kexts に置く (--kextdir で足す)。
# 最後に作る (失敗しても、それより前の起動に要る kext は揃っている)
bash "$REPO/tools/wsl/hid/build-kext.sh" "$(dirname "$DYLIB_OUT")/hid-kexts" | grep "^kext:"
# ネットワーク: yadokari-xnu の Ethernet の kext (--net の en0)。IONetworkingFamily (KDK の出来合いのもの。tools/mkwork.sh
# の kdk26-net) に依存するので net-kexts に置く (--kextdir で足す)
bash "$REPO/tools/wsl/net/build-kext.sh" "$(dirname "$DYLIB_OUT")/net-kexts" | grep "^kext:"
# オーディオ: yadokari-xnu のオーディオの kext (--audio)。IOAudioFamily (KDK の出来合いのもの。tools/mkwork.sh の kdk26-audio) に依存するので
# audio-kexts に置く (--kextdir で足す)
bash "$REPO/tools/wsl/audio/build-kext.sh" "$(dirname "$DYLIB_OUT")/audio-kexts" | grep -E "^(kext|vtable):"
# SMC: yadokari-xnu の SMC の装置の kext (--smc-keys。本物の AppleSMC.kext をその上に載せる)。IOACPIFamily (KDK の
# 出来合いのもの。kdk26-kc) に依存するので smc-kexts に置く (play.ps1 の -SmcKeyFile の時に --kextdir で足す)
bash "$REPO/tools/wsl/smc/build-kext.sh" "$(dirname "$DYLIB_OUT")/smc-kexts" | grep -E "^(kext|vtable):"
# AppleKeyStore の依存のうち、ここに無い AMFI と AppleUSBTDM の bundle の代わり (play.ps1 の -InstallStage3 の時に足す)
bash "$REPO/tools/wsl/aksdeps/build-kext.sh" "$(dirname "$DYLIB_OUT")/aks-kexts" | grep -E "^(kext|記号):"
