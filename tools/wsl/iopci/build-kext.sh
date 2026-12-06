#!/bin/bash
# IOPCIFamily (com.apple.iokit.IOPCIFamily。IOGraphics の kext が依存する) をソースから kext にする。
#   tools\wsl.ps1 iopci/build-kext.sh <出力のディレクトリ>
# yadokari-xnu に PCI の装置は無いが、IOGraphicsFamily と IONDRVSupport が IOPCIFamily に依存し、その記号を使う。
# ソースは $YX/src/IOPCIFamily-<版> (IOPCI_TAG。無ければ clone する。手を入れない)。Apple シリコンと DriverKit の
# ものは除く
set -euo pipefail
YX=${YX:-/root/yx}
REPO=$(cd "$(dirname "$0")/../../.." && pwd)
TAG=$(tr -d ' \r\n' <"$REPO/IOPCI_TAG")
SRC=$YX/src/$TAG
OUT=${1:?出力のディレクトリ}
if [ ! -d "$SRC/.git" ]; then
	git -c advice.detachedHead=false clone -q --depth 1 --branch "$TAG" https://github.com/apple-oss-distributions/IOPCIFamily "$SRC"
fi
# <IOKit/acpi/IOACPIPlatformDevice.h>: IOACPIFamily (公開されている最後の版) の見出し。yadokari-xnu に ACPI の装置は
# 無いので、その道は通らない (型と仮想関数の宣言だけ要る)
ACPI=$YX/src/IOACPIFamily-8
if [ ! -d "$ACPI/.git" ]; then
	git -c advice.detachedHead=false clone -q --depth 1 --branch IOACPIFamily-8 https://github.com/apple-oss-distributions/IOACPIFamily "$ACPI"
fi
W=$(mktemp -d)
trap 'rm -rf "$W"' EXIT
mkdir -p "$W/IOKit"
ln -s "$ACPI" "$W/IOKit/acpi"
# 作業用に写す。IOPCIBridge.cpp の isDescendant は bool を返す関数で return NULL とするが、Kernel.framework の
# C++ の NULL は nullptr で、bool にできない (C++ の規則どおりの誤り)。写しのその所だけ false にする
mkdir -p "$W/src"
cp "$SRC"/*.cpp "$SRC"/*.h "$W/src/" 2>/dev/null || true
sed -i '/^static bool isDescendant/,/^}/ s/return NULL;/return false;/' "$W/src/IOPCIBridge.cpp"
srcs=()
for f in IOPCIBridge IOPCIBridgeLegacy IOPCIConfigurator IOPCIDevice IOPCIDeviceI386 IOPCIDeviceMappedIO \
	IOPCIMessagedInterruptController IOPCIRange IOPCITraceEventBuffer AppleVTD; do
	srcs+=("$W/src/$f.cpp")
done
rm -rf "$OUT/IOPCIFamily.kext"
bash "$REPO/tools/wsl/mkkext.sh" -x -o "$OUT/IOPCIFamily.kext" -p "$SRC/Info-IOPCIFamily.plist" -n IOPCIFamily \
	-b com.apple.iokit.IOPCIFamily -v 2.9 -c "-I$SRC" -c "-I$W" -c -iquote"$SRC" -c "-idirafter$YX/xnu/iokit" -- "${srcs[@]}"
