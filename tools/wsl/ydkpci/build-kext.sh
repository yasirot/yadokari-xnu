#!/bin/bash
# SPDX-License-Identifier: MIT
#
# yadokari-xnu の PCI の kext (src/kexts/ydkpci。Metal の段 1、internal/design/metal-stage1.md) を作る。
#   tools\wsl.ps1 ydkpci/build-kext.sh <出力のディレクトリ>
# IOPCIFamily の見出しは、起動の時に読み込む IOPCIFamily (tools/wsl/iopci/build-kext.sh、同じソース) のもの
# ($YX/src/IOPCIFamily-<版>、IOPCI_TAG)。IOPCIBridge / IOPCIDevice の子の vtable の形がそれと合う
set -euo pipefail
YX=${YX:-/root/yx}
REPO=$(cd "$(dirname "$0")/../../.." && pwd)
OUT=${1:?出力のディレクトリ}
PCI=$YX/src/$(tr -d ' \r\n' <"$REPO/IOPCI_TAG")
[ -d "$PCI/IOKit/pci" ] || { echo "IOPCIFamily のソースが無い: $PCI (先に tools/wsl/iopci/build-kext.sh)" >&2; exit 1; }
rm -rf "$OUT/YdkPCI.kext"
bash "$REPO/tools/wsl/mkkext.sh" -x -o "$OUT/YdkPCI.kext" -p "$REPO/src/kexts/ydkpci/Info.plist" -n YdkPCI \
	-b com.yadokari.driver.YdkPCI -v 1.0.0 -c "-I$PCI" -c "-idirafter$YX/xnu/iokit" -- "$REPO/src/kexts/ydkpci/YdkPCI.cpp"
