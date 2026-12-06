#!/bin/bash
# IOGraphicsFamily (com.apple.iokit.IOGraphicsFamily。IOFramebuffer、IODisplay、IODisplayWrangler、IOBootFramebuffer) を
# ソースから kext にする。
#   tools\wsl.ps1 iographics/build-kext.sh <出力のディレクトリ>
# 画面: GPU の無い yadokari-xnu では、起動の画面 (ydkd-xnu の --fb。arch 層が boot_args の Video に載せる) を
# IOBootFramebuffer (IOGraphicsFamily の中にある、getConsoleInfo の framebuffer を使う IOFramebuffer) で見せる。
# 本物の Info.plist にはそれを起こす personality が無いので、IOResources に合わせるものを 1 つ足す (起動の画面が
# 無ければ probe で断る)。IONDRVSupport (PCI の display の口) は使わない。
# ソースは $YX/src/IOGraphics-<版> (IOGRAPHICS_TAG。無ければ clone する。手を入れない)
set -euo pipefail
YX=${YX:-/root/yx}
REPO=$(cd "$(dirname "$0")/../../.." && pwd)
TAG=$(tr -d ' \r\n' <"$REPO/IOGRAPHICS_TAG")
SRC=$YX/src/$TAG
OUT=${1:?出力のディレクトリ}
if [ ! -d "$SRC/.git" ]; then
	git -c advice.detachedHead=false clone -q --depth 1 --branch "$TAG" https://github.com/apple-oss-distributions/IOGraphics "$SRC"
fi
# <IOKit/hidsystem/...> (IOFramebufferShared.h が読む): IOHIDFamily の見出し (本物では Kernel.framework に入る)
HID=$YX/src/IOHIDFamily-2238.120.5
if [ ! -d "$HID/.git" ]; then
	git -c advice.detachedHead=false clone -q --depth 1 --branch IOHIDFamily-2238.120.5 \
		https://github.com/apple-oss-distributions/IOHIDFamily "$HID"
fi
W=$(mktemp -d)
trap 'rm -rf "$W"' EXIT
python3 -I - "$SRC/Info-IOGraphicsFamily.plist" "$W/Info.plist" <<'PY'
import plistlib, sys
with open(sys.argv[1], "rb") as f:
	raw = f.read()
pl = plistlib.loads(raw)
pl.setdefault("IOKitPersonalities", {})["IOBootFramebuffer"] = {
	"CFBundleIdentifier": "com.apple.iokit.IOGraphicsFamily",
	"IOClass": "IOBootFramebuffer",
	"IOProviderClass": "IOResources",
	"IOResourceMatch": "IOKit",
	"IOMatchCategory": "IOFramebuffer",
	"IOProbeScore": 0,
}
with open(sys.argv[2], "wb") as f:
	plistlib.dump(pl, f)
PY
G=$SRC/IOGraphicsFamily
srcs=("$G/IOBacklightDisplay.cpp" "$G/IOBootFramebuffer.cpp" "$SRC/GTrace/Kernel/GTrace.cpp" "$G/IODisplay.cpp"
	"$G/IODisplayWrangler.cpp" "$G/IOFramebuffer.cpp" "$G/IOFramebufferUserClient.cpp" "$G/IOGraphicsDevice.cpp"
	"$G/IOKit/graphics/tl/osmemory.cpp" "$G/IODisplayWranglerUserClients.cpp" "$G/IOI2CInterface.cpp"
	"$SRC/GMetric/GMetric.cpp")
# 公開されたソースに無い定義: IODisplay.cpp の明るさの記録 (GTrace) の「どこから」の番号 ABL_SOURCE_IOD_* と、
# 記録の口 ABL_GT_* (記録にだけ使うので、番号は互いに違えばよく、口は何もしない)
cat >"$W/ydk-iog.h" <<'H'
#define ABL_SOURCE_IOD_SETPARAMETER 1
#define ABL_SOURCE_IOD_DOINTEGERSET 2
#define ABL_SOURCE_IOD_DOUPDATE 3
#define ABL_SOURCE_IOD_ADDPARAMETERHANDLER 4
#define ABL_GT_SET_BRIGHTNESS(...) do { } while (0)
#define ABL_GT_SET_BRIGHTNESS_PROBE(...) do { } while (0)
#define ABL_GT_COMMITTED(...) do { } while (0)
#define ABL_GT_SET_DISPLAY_POWER(...) do { } while (0)
#define ABL_GT_DO_UPDATE(...) do { } while (0)
#define ABL_SET_BRIGHTNESS 1
#define ABL_SET_BRIGHTNESS_PROBE 2
#define ABL_COMMIT 3
#define ABL_SET_DISPLAY_POWER 4
#define ABLTRACE_RAW(...) do { } while (0)
H
PCI=$YX/src/$(tr -d ' \r\n' <"$REPO/IOPCI_TAG")
rm -rf "$OUT/IOGraphicsFamily.kext"
bash "$REPO/tools/wsl/mkkext.sh" -x -o "$OUT/IOGraphicsFamily.kext" -p "$W/Info.plist" -n IOGraphicsFamily \
	-b com.apple.iokit.IOGraphicsFamily -v 600 -c "-include$W/ydk-iog.h" -c "-I$G" -c -iquote"$G" -c -iquote"$SRC" \
	-c "-I$SRC" -c "-I$G/IOKit/graphics" -c "-I$G/IOKit/graphics/tl" -c -iquote"$SRC/GTrace/Kernel" \
	-c -iquote"$SRC/GMetric" -c -DGTRACE_IMPL=1 -c "-idirafter$YX/xnu/iokit" -c "-idirafter$HID/IOHIDSystem" \
	-c "-idirafter$SRC/IONDRVSupport" -c "-idirafter$PCI" -- "${srcs[@]}"
