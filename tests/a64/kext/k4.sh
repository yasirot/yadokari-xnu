#!/bin/bash
# 段 K4: Apple の arm64e の IOMobileGraphicsFamily.kext (KDK 25G342 から取り出したもの) を外枠に包む (WSL で)。
#   tools\wsl.ps1 tests/a64/kext/k4.sh [出力のディレクトリ]      既定は build/a64/kexts
# 小さな環境に無い依存 (arm64 にしか無いもの、AMFI) は外す。その記号は解けないまま (呼ばれたら名前を言って止まる)。
# IOSurface は x86_64 の IOSurface.kext (build/play-a64/gfx-kexts。x86_64 だけにして kexts に置く) を先に読み込んで使う
set -euo pipefail
R=$(cd "$(dirname "$0")/../../.." && pwd)
OUT=${1:-$R/build/a64/kexts}
K=$R/download/work/kdk-armdisp/System/Library/Extensions/IOMobileGraphicsFamily.kext
[ -d "$K" ] || { echo "$K が無い (KDK から tools/kdkextract.py で取り出す)" >&2; exit 1; }
python3 -I "$R/tools/a64kext.py" --vt "$R/build/a64/vtables.json" -o "$OUT/IOMobileGraphicsFamily.kext" \
	--drop-lib com.apple.driver.AppleARMPlatform --drop-lib com.apple.driver.AppleM2ScalerCSCDriver \
	--drop-lib com.apple.iokit.IOAVFamily --drop-lib com.apple.driver.AppleMobileFileIntegrity "$K" |
	sed 's/)、/)\n  /g'
python3 - "$R/build/play-a64/gfx-kexts/IOSurface.kext" "$OUT/IOSurface.kext" <<'PY'
import os, shutil, struct, sys
src, dst = sys.argv[1:3]
shutil.rmtree(dst, ignore_errors=True)
shutil.copytree(src, dst)
p = os.path.join(dst, 'Contents', 'MacOS', 'IOSurface')
b = open(p, 'rb').read()
for i in range(struct.unpack_from('>I', b, 4)[0]):
    ct, cs, fo, sz, al = struct.unpack_from('>IIIII', b, 8 + i * 20)
    if ct == 0x01000007:
        open(p, 'wb').write(b[fo:fo + sz])
print('IOSurface.kext (x86_64 だけ) を', dst, 'に置いた')
PY

# reims の画面の本体の試し (ydkfb.cpp): family の IOMobileFramebuffer を継ぐ。仮の見出しと枠の名前の表は fbgen.py が作る
D=$R/download/work/kdk-armdisp/System/Library/Extensions/IOMobileGraphicsFamily-DCP.kext/Contents/MacOS/IOMobileGraphicsFamily-DCP
python3 -I "$R/tests/a64/kext/fbgen.py" "$K/Contents/MacOS/IOMobileGraphicsFamily" "$D" "$OUT/obj"
L=/usr/lib/llvm-21/bin
KF=/root/yx/build/xnu-dst/System/Library/Frameworks/Kernel.framework/Versions/A
X=/root/yx/xnu
"$L/clang" -xc++ -target arm64e-apple-macos26 -mkernel -fapple-kext -fptrauth-intrinsics -fptrauth-vtable-pointer-address-discrimination \
	-fno-rtti -fno-exceptions -std=gnu++17 -O2 -g0 -Wall -Werror -Wno-framework-include-private-from-public -Wno-overloaded-virtual \
	-DKERNEL -D__PTRAUTH_INTRINSICS__=1 -nostdinc -I"$OUT/obj" -I$KF/Headers -I$KF/PrivateHeaders -idirafter $X/osfmk -idirafter $X/bsd \
	-idirafter $X/libkern -idirafter $X/EXTERNAL_HEADERS -idirafter /root/yx/host-inc \
	-c "$R/tests/a64/kext/ydkfb.cpp" -o "$OUT/obj/ydkfb.o"
python3 -I "$R/tools/a64kext.py" -o "$OUT/YdkReimsFB.kext" -O "$OUT/obj/ydkfb.o" -p "$R/tests/a64/kext/ydkfb.plist" -s ydkfb_start -t ydkfb_stop \
	--vt "$R/build/a64/vtables.json" --arm-dep "$OUT/IOMobileGraphicsFamily.kext" | sed 's/)、/)\n  /g'