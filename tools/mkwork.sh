#!/bin/bash
# SPDX-License-Identifier: MIT
#
# 起動に使う Apple のファイルの取り出し (download/work) を一通り作る (MSYS2 か Git Bash の bash で。7-Zip と python3 が要る)。
#   bash tools/mkwork.sh [KDK の .dmg] [BaseSystem.dmg] [出力のディレクトリ]
# 既定は download/Kernel_Debug_Kit_26.7.3_build_25G342.dmg、download/recovery-26/BaseSystem.dmg、download/work。
# 作るもの (internal/design/handoff-2026-11-30.md の起動の命令が読む名前):
#   kdkpkg/kdk.pkg、kdk26b/ (IOGraphicsFamily、IOSurface、IOPCIFamily)、hid26/、kdk26-apfs/、
#   kdk26-kc/ (lifs、AppleGPUWrangler、AppleGraphicsDeviceControl)、kdk26-net/ (IONetworkingFamily。--net の時に渡す)、
#   kdk26-di/ (AppleDiskImages2、IOHDIXController。ディスクイメージ)、kdk26-fsc/ (APFS の透過圧縮)、kdk26-ts/ (TimeSync。macOS 27)、basesystem26.img、bs26/
# できているものは作り直さない (作り直すときは消してから)。BaseSystem からの取り出しは数十分かかる。
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
REPO=$(dirname "$HERE")
KDK=${1:-$REPO/download/Kernel_Debug_Kit_26.7.3_build_25G342.dmg}
BS=${2:-$REPO/download/recovery-26/BaseSystem.dmg}
OUT=${3:-$REPO/download/work}
SEVENZ=$(bash "$HERE/find-7z.sh")
for f in "$KDK" "$BS"; do
	[ -f "$f" ] || { echo "無い: $f" >&2; exit 1; }
done
mkdir -p "$OUT/kdkpkg"
PKG=$OUT/kdkpkg/kdk.pkg
if [ ! -s "$PKG" ]; then
	echo "== kdk.pkg"
	"$SEVENZ" e -so "$KDK" "Kernel Debug Kit/KernelDebugKit.pkg" >"$PKG.part"
	mv "$PKG.part" "$PKG"
fi
if [ ! -d "$OUT/kdk26b" ]; then
	echo "== kdk26b"
	"$SEVENZ" e -so "$PKG" KDK.pkg/Payload | python3 -I "$HERE/kdkextract.py" "$OUT/kdk26b" \
		"IOGraphicsFamily.kext/,IOSurface.kext/,IOPCIFamily.kext/"
fi
[ -d "$OUT/hid26" ] || { echo "== hid26"; bash "$HERE/mkhidkexts.sh" "$PKG" "$OUT/hid26"; }
[ -d "$OUT/kdk26-apfs" ] || { echo "== kdk26-apfs"; bash "$HERE/mkapfskexts.sh" "$PKG" "$OUT/kdk26-apfs"; }
# 本物の Mac ではカーネルコレクションにだけ入っていて、BaseSystem の .kext には実行ファイルが無いもの。kdk26-kc に平らに置く
# - lifs: fskitd が起動の時に AppleLIFSUserClient を開く (無いと exit(1) を繰り返す)
# - AppleGPUWrangler (と、それが使う AppleGraphicsDeviceControl。どちらも AppleGraphicsControl の PlugIns):
#   WindowServer の CoreDisplay が GPUWranglerOpenWithTimeout で AppleGPUWrangler のサービスを待ち、無いと初期化を終えない
KC=$OUT/kdk26-kc
want_kc() { # <取り出す .kext/> <置く名前>...
	local src=$1
	shift
	local miss=0
	for n in "$@"; do [ -d "$KC/$n" ] || miss=1; done
	[ "$miss" = 1 ] || return 0
	echo "== kdk26-kc: $*"
	local T=$OUT/kdk26-kc.tmp
	rm -rf "$T"
	"$SEVENZ" e -so "$PKG" KDK.pkg/Payload | python3 -I "$HERE/kdkextract.py" "$T" "$src"
	mkdir -p "$KC"
	for n in "$@"; do
		local p
		p=$(find "$T" -type d -name "$n" | head -1)
		[ -n "$p" ] || { echo "KDK に $n が無い" >&2; exit 1; }
		rm -rf "${KC:?}/$n"
		mv "$p" "$KC/"
	done
	rm -rf "$T"
}
want_kc "lifs.kext/" lifs.kext
want_kc "AppleGraphicsControl.kext/" AppleGPUWrangler.kext AppleGraphicsDeviceControl.kext
# IOBluetoothFamily: IOResources の上に IOBluetoothHCIController を出す。無いと bluetoothd が起動の途中 (HIDShim) で
# それを待ち続けて XPC の受け口を登録せず、Language Chooser の systemHasBluetooth が止まった。x86_64 の依存は
# IOACPIFamily (KPI だけに依存)、IOReportFamily (hid26)、IOUSBHostFamily。USB の記号は使っていないので、
# IOUSBHostFamily は名前と版だけの kext (実行ファイル無し) で依存を満たす (本物は AMFI などに依存する)
want_kc "IOBluetoothFamily.kext/,IOACPIFamily.kext/" IOBluetoothFamily.kext IOACPIFamily.kext
# (OSBundleLibraries の欄は、実行ファイルの無い kext でも無いと依存の解決で断られる。小さいので毎回書く)
if true; then
	mkdir -p "$KC/IOUSBHostFamily.kext/Contents"
	cat >"$KC/IOUSBHostFamily.kext/Contents/Info.plist" <<'EOF'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
	<key>CFBundleIdentifier</key>
	<string>com.apple.iokit.IOUSBHostFamily</string>
	<key>CFBundleInfoDictionaryVersion</key>
	<string>6.0</string>
	<key>CFBundleName</key>
	<string>IOUSBHostFamily (yadokari-xnu: 名前と版だけ)</string>
	<key>CFBundlePackageType</key>
	<string>KEXT</string>
	<key>CFBundleVersion</key>
	<string>1.2</string>
	<key>OSBundleCompatibleVersion</key>
	<string>1.0</string>
	<key>OSBundleRequired</key>
	<string>Root</string>
	<key>OSBundleLibraries</key>
	<dict>
		<key>com.apple.kpi.libkern</key>
		<string>8.0.0</string>
	</dict>
</dict>
</plist>
EOF
fi
# ネットワーク (ydkd-xnu --net。internal/design/network.md): IONetworkingFamily (依存は KPI だけ)。yadokari-xnu の Ethernet の
# kext (build/net-kexts) が使う。PlugIns (実機の Ethernet のドライバーなど) と KASAN の実行ファイルは要らないので外す。
# ほかの起動に混ぜないよう kdk26-kc ではなく kdk26-net に置く
NETK=$OUT/kdk26-net
if [ ! -d "$NETK/IONetworkingFamily.kext" ]; then
	echo "== kdk26-net"
	T=$OUT/kdk26-net.tmp
	rm -rf "$T"
	"$SEVENZ" e -so "$PKG" KDK.pkg/Payload | python3 -I "$HERE/kdkextract.py" "$T" "IONetworkingFamily.kext/"
	K=$T/System/Library/Extensions/IONetworkingFamily.kext
	[ -d "$K" ] || { echo "KDK に IONetworkingFamily.kext が無い" >&2; exit 1; }
	rm -rf "$K/Contents/PlugIns" "$K/Contents/MacOS/IONetworkingFamily_kasan"
	mkdir -p "$NETK"
	mv "$K" "$NETK/"
	rm -rf "$T"
fi
# オーディオ (ydkd-xnu --audio): IOAudioFamily (依存は KPI だけ)。yadokari-xnu のオーディオの kext (build/audio-kexts) が使う
AUDK=$OUT/kdk26-audio
if [ ! -d "$AUDK/IOAudioFamily.kext" ]; then
	echo "== kdk26-audio"
	T=$OUT/kdk26-audio.tmp
	rm -rf "$T"
	"$SEVENZ" e -so "$PKG" KDK.pkg/Payload | python3 -I "$HERE/kdkextract.py" "$T" "IOAudioFamily.kext/"
	K=$T/System/Library/Extensions/IOAudioFamily.kext
	[ -d "$K" ] || { echo "KDK に IOAudioFamily.kext が無い" >&2; exit 1; }
	rm -f "$K/Contents/MacOS/IOAudioFamily_kasan"
	mkdir -p "$AUDK"
	mv "$K" "$AUDK/"
	rm -rf "$T"
fi
# ディスクイメージ (AppleDiskImages2 と、古い形の IOHDIXController とその PlugIns)。インストーラーが落とした
# InstallAssistant.pkg を付ける (hdiutil、diskimages-helper)。依存は IOStorageFamily と KPI だけ
DIK=$OUT/kdk26-di
if [ ! -d "$DIK/AppleDiskImages2.kext" ] || [ ! -d "$DIK/IOHDIXController.kext" ]; then
	echo "== kdk26-di"
	T=$OUT/kdk26-di.tmp
	rm -rf "$T"
	"$SEVENZ" e -so "$PKG" KDK.pkg/Payload | python3 -I "$HERE/kdkextract.py" "$T" "AppleDiskImages2.kext/,IOHDIXController.kext/"
	mkdir -p "$DIK"
	for k in AppleDiskImages2.kext IOHDIXController.kext; do
		[ -d "$T/System/Library/Extensions/$k" ] || { echo "KDK に $k が無い" >&2; exit 1; }
		rm -rf "${DIK:?}/$k"
		mv "$T/System/Library/Extensions/$k" "$DIK/"
	done
	rm -rf "$T"
fi
# SMC (play.ps1 の -SmcKeyFile。internal/design/install-stage3.md の 7.3): AppleSMC (SMC の装置 APP0001 の上に載る。
# yadokari-xnu の SMC の kext が装置を出す)、それが依存する watchdog、DSMOS (Dont Steal Mac OS X。AppleSMC から鍵を
# 読み、loginwindow などの暗号化された __TEXT を開くフックを XNU に入れる)。どれも手を入れずに使う。依存は KPI と
# IOACPIFamily (kdk26-kc) と corecrypto (kdk26-apfs)。鍵が無いと DSMOS は panic するので、ほかの起動に混ぜないよう
# kdk26-smc に分けて置く
SMCK=$OUT/kdk26-smc
if [ ! -d "$SMCK/AppleSMC.kext" ] || [ ! -d "$SMCK/watchdog.kext" ] || [ ! -d "$SMCK/Dont Steal Mac OS X.kext" ]; then
	echo "== kdk26-smc"
	T=$OUT/kdk26-smc.tmp
	rm -rf "$T"
	"$SEVENZ" e -so "$PKG" KDK.pkg/Payload | python3 -I "$HERE/kdkextract.py" "$T" "AppleSMC.kext/,watchdog.kext/,Dont Steal Mac OS X.kext/"
	mkdir -p "$SMCK"
	for k in AppleSMC.kext watchdog.kext "Dont Steal Mac OS X.kext"; do
		[ -d "$T/System/Library/Extensions/$k" ] || { echo "KDK に $k が無い" >&2; exit 1; }
		rm -rf "${SMCK:?}/$k"
		mv "$T/System/Library/Extensions/$k" "$SMCK/"
	done
	rm -rf "$T"
fi
# SMBIOS (play.ps1 の -SmbiosFile。internal/design/smbios.md): AppleSMBIOS (EFI の configuration-table から SMBIOS の表を読み、
# シリアル番号やプロセッサの種類を IOKit に出す)。手を入れずに使う。表は利用者の Mac の値 (download/smbios.txt) で
# yadokari-xnu が置く
SMBK=$OUT/kdk26-smbios
if [ ! -d "$SMBK/AppleSMBIOS.kext" ]; then
	echo "== kdk26-smbios"
	T=$OUT/kdk26-smbios.tmp
	rm -rf "$T"
	"$SEVENZ" e -so "$PKG" KDK.pkg/Payload | python3 -I "$HERE/kdkextract.py" "$T" "AppleSMBIOS.kext/"
	mkdir -p "$SMBK"
	[ -d "$T/System/Library/Extensions/AppleSMBIOS.kext" ] || { echo "KDK に AppleSMBIOS.kext が無い" >&2; exit 1; }
	rm -rf "${SMBK:?}/AppleSMBIOS.kext"
	mv "$T/System/Library/Extensions/AppleSMBIOS.kext" "$SMBK/"
	rm -rf "$T"
fi
# AppleKeyStore の依存 (play.ps1 の -InstallStage3。internal/design/install-stage3.md の 7.4): AppleCredentialManager と
# AppleKeyStore (kdk26-apfs にある) が x86_64 で要る AppleSEPManager と IOSlaveProcessor。どちらも手を入れずに使う。
# AppleSEPManager の personality は SEP の機器 (PCI の SEPM、SEP の nub) にだけ付くので、ここでは起動せず library として
# だけ読み込まれる (/efi/platform に apple-coprocessor-version を置かないこと。置くと SEP を待ち続ける)。AMFI と
# AppleUSBTDM の bundle は yadokari-xnu の代わりの kext (build/aks-kexts。tools/wsl/aksdeps/build-kext.sh)
AKSK=$OUT/kdk26-aks
if [ ! -d "$AKSK/AppleSEPManager.kext" ] || [ ! -d "$AKSK/IOSlaveProcessor.kext" ]; then
	echo "== kdk26-aks"
	T=$OUT/kdk26-aks.tmp
	rm -rf "$T"
	"$SEVENZ" e -so "$PKG" KDK.pkg/Payload | python3 -I "$HERE/kdkextract.py" "$T" "AppleSEPManager.kext/,IOSlaveProcessor.kext/"
	mkdir -p "$AKSK"
	for k in AppleSEPManager.kext IOSlaveProcessor.kext; do
		[ -d "$T/System/Library/Extensions/$k" ] || { echo "KDK に $k が無い" >&2; exit 1; }
		rm -rf "${AKSK:?}/$k"
		mv "$T/System/Library/Extensions/$k" "$AKSK/"
	done
	rm -rf "$T"
fi
# macOS 27 の起動 (start-macos.ps1 -Ipsw): WindowServer が待つ clocksyncd が IOTimeSyncFamily を要る。無いと画面が出る前に止まる。
# IOTimeSyncFamily (PlugIns の IOgPTPPlugin と TSNCaptureInterface ごと) と、それが依存する IOSkywalkFamily、Libm、
# mDNSOffloadUserClient (IONetworkingFamily の PlugIns)。26 の起動には渡さない
TSK=$OUT/kdk26-ts
if [ ! -d "$TSK/IOTimeSyncFamily.kext" ] || [ ! -d "$TSK/IOSkywalkFamily.kext" ] || [ ! -d "$TSK/Libm.kext" ] || [ ! -d "$TSK/mDNSOffloadUserClient.kext" ]; then
	echo "== kdk26-ts"
	T=$OUT/kdk26-ts.tmp
	rm -rf "$T"
	"$SEVENZ" e -so "$PKG" KDK.pkg/Payload | python3 -I "$HERE/kdkextract.py" "$T" "IOTimeSyncFamily.kext/,IOSkywalkFamily.kext/,Libm.kext/,mDNSOffloadUserClient.kext/"
	mkdir -p "$TSK"
	for k in IOTimeSyncFamily.kext IOSkywalkFamily.kext Libm.kext IONetworkingFamily.kext/Contents/PlugIns/mDNSOffloadUserClient.kext; do
		[ -d "$T/System/Library/Extensions/$k" ] || { echo "KDK に $k が無い" >&2; exit 1; }
		rm -rf "${TSK:?}/$(basename "$k")"
		mv "$T/System/Library/Extensions/$k" "$TSK/"
	done
	rm -rf "$T"
fi
# APFS の透過圧縮 (decmpfs) を開く kext。製品の BaseSystem (APFS) のファイルは圧縮されていて、無いと exec が ENOTSUP
# (45) になる。com.apple.kpi.dsep に依存する (自前の System.kext の Dsep.kext。tools/wsl/mkkexts.py)
FSC=$OUT/kdk26-fsc
if [ ! -d "$FSC/AppleFSCompressionTypeZlib.kext" ]; then
	echo "== kdk26-fsc"
	T=$OUT/kdk26-fsc.tmp
	rm -rf "$T"
	"$SEVENZ" e -so "$PKG" KDK.pkg/Payload | python3 -I "$HERE/kdkextract.py" "$T" "AppleFSCompressionTypeZlib.kext/,AppleFSCompressionTypeDataless.kext/"
	mkdir -p "$FSC"
	for k in AppleFSCompressionTypeZlib.kext AppleFSCompressionTypeDataless.kext; do
		[ -d "$T/System/Library/Extensions/$k" ] || { echo "KDK に $k が無い" >&2; exit 1; }
		rm -rf "${FSC:?}/$k"
		mv "$T/System/Library/Extensions/$k" "$FSC/"
	done
	rm -rf "$T"
fi
if [ ! -f "$OUT/basesystem26.img" ] || [ ! -d "$OUT/bs26" ]; then
	echo "== BaseSystem"
	T=$OUT/rec26
	bash "$HERE/mkrecovery.sh" "$BS" "$T"
	mv "$T/basesystem.img" "$OUT/basesystem26.img"
	rm -rf "$OUT/bs26"
	mv "$T/patch" "$OUT/bs26"
	mv "$T/patch-extract.log" "$OUT/bs26-extract.log"
	rmdir "$T"
fi
echo "mkwork done: $OUT"
