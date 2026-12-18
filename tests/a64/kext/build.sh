#!/bin/bash
# arm64e の kext の試験 (K1〜K3) を作り、x86_64 の外枠に包む (WSL で)。
#   tools\wsl.ps1 tests/a64/kext/build.sh [出力のディレクトリ]      既定は build/a64/kexts
set -euo pipefail
R=$(cd "$(dirname "$0")/../../.." && pwd)
OUT=${1:-$R/build/a64/kexts}
L=/usr/lib/llvm-21/bin
mkdir -p "$OUT/obj"
CF=(-target arm64e-apple-macos26 -mkernel -O2 -Wall -Werror -fno-builtin)
"$L/clang" "${CF[@]}" -c "$R/tests/a64/kext/k1.c" -o "$OUT/obj/k1.o"
python3 -I "$R/tools/a64kext.py" -o "$OUT/YdkA64K1.kext" -O "$OUT/obj/k1.o" -p "$R/tests/a64/kext/k1.plist" -s k1_start -t k1_stop
"$L/clang" "${CF[@]}" -c "$R/tests/a64/kext/k2.c" -o "$OUT/obj/k2.o"
python3 -I "$R/tools/a64kext.py" -o "$OUT/YdkA64K2.kext" -O "$OUT/obj/k2.o" -p "$R/tests/a64/kext/k2.plist" -s k2_start -t k2_stop

# K3 (C++、IOService の子クラス): x86_64 の XNU の見出し (installhdrs) に、arm64 の機種の見出しを XNU のソースから足す。
# 上流の clang の arm64e は PAC の組み込み関数を自分では宣言しない (__PTRAUTH_INTRINSICS__) ので、それも渡す。vtable の
# ポインタは Apple の kext と同じく、番地と 0xcda1 で署名される
KF=/root/yx/build/xnu-dst/System/Library/Frameworks/Kernel.framework/Versions/A
X=/root/yx/xnu
cxx() { "$L/clang" -xc++ -target arm64e-apple-macos26 -mkernel -fapple-kext -fptrauth-intrinsics -fptrauth-vtable-pointer-address-discrimination \
	-fno-rtti -fno-exceptions -std=gnu++17 -O2 -g0 -Wall -Werror -Wno-framework-include-private-from-public \
	-DKERNEL -D__PTRAUTH_INTRINSICS__=1 -nostdinc -I$KF/Headers -I$KF/PrivateHeaders -idirafter $X/osfmk -idirafter $X/bsd \
	-idirafter $X/libkern -idirafter $X/EXTERNAL_HEADERS -idirafter /root/yx/host-inc \
	-c "$1" -o "$2"; }
cxx "$R/tests/a64/kext/k3.cpp" "$OUT/obj/k3.o"
cxx "$R/tests/a64/kext/k3b.cpp" "$OUT/obj/k3b.o"
VT=$R/build/a64/vtables.json
if [ ! -s "$VT" ]; then
	K=$R/download/work/kdk-kernels/System/Library/Kernels
	python3 -I "$R/tools/a64vtables.py" "$K/kernel.release.t8103" "$K/kernel.release.t8103.dSYM/Contents/Resources/DWARF/kernel.release.t8103" \
		/root/yx/build/xnu.dylib --kext "$R/build/play-a64/gfx-kexts/IOSurface.kext/Contents/MacOS/IOSurface" \
		--kext "$R/build/play-a64/gfx-kexts/IOGraphicsFamily.kext/IOGraphicsFamily" \
		--kext "$R/download/work/kdk-armdisp/System/Library/Extensions/IOPCIFamily.kext/Contents/MacOS/IOPCIFamily" \
		--kext "$R/download/work/kdk-armdisp/System/Library/Extensions/IOHIDFamily.kext/Contents/MacOS/IOHIDFamily" -o "$VT"
fi
python3 -I "$R/tools/a64kext.py" -o "$OUT/YdkA64K3.kext" -O "$OUT/obj/k3.o" -p "$R/tests/a64/kext/k3.plist" -s k3_start -t k3_stop --vt "$VT"
# K3b: K3 (別の arm64 の kext) のクラスを継ぐ
python3 -I "$R/tools/a64kext.py" -o "$OUT/YdkA64K3B.kext" -O "$OUT/obj/k3b.o" -p "$R/tests/a64/kext/k3b.plist" -s k3b_start -t k3b_stop --vt "$VT" \
	--arm-dep "$OUT/YdkA64K3.kext"
