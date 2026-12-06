#!/bin/bash
# 利用者の Intel の Mac で、yadokari-xnu のゲストに見せる機種の情報 (SMBIOS とその周り) を集める。
# 作り物の値を書かずに、持っている本物の Mac の値をゲストに渡すため (internal/design/smbios.md)。
#
#   bash smbios-collect.sh [出力 (既定 ./yadokari-smbios.tar.gz)] [--with-mlb-rom]
#
# macOS に元からある命令 (ioreg、sysctl、system_profiler、nvram、tar) だけを使う。root は要らない。ここでは中身を
# 読み解かず、そのまま写して tar にする (読み解くのは Windows の側の tools/smbios-extract.py)。値は画面に出さない。
#
# 中に入るもの (どれも人に渡さないこと。Windows では git の外の download/ に置く):
#   sysctl.txt          機種の名前 (hw.model)、CPU の名前、macOS の版
#   platform.plist      ioreg の IOPlatformExpertDevice (model、board-id、シリアル番号、ハードウェアの UUID など)
#   efi.plist           ioreg の IODeviceTree の /efi と /efi/platform (system-id など、ファームウェアが置いた値)
#   smbios.plist        ioreg の AppleSMBIOS (SMBIOS の表そのもの。ロジックボードのシリアル番号 = MLB も入る)
#   hardware.plist      system_profiler SPHardwareDataType (Boot ROM と SMC の版など)
#   firmware-*.txt      NVRAM の FirmwareFeatures / FirmwareFeaturesMask (無い Mac もある)
#   mlb-rom.txt         --with-mlb-rom の時だけ: NVRAM の MLB と ROM (iMessage などの Apple のサービスが使う値。
#                       Apple ID を使わないなら要らない)
set -euo pipefail
OUT=./yadokari-smbios.tar.gz
MLBROM=0
for a in "$@"; do
	case "$a" in
	--with-mlb-rom) MLBROM=1 ;;
	-h | --help)
		sed -n '2,22p' "$0"
		exit 0
		;;
	-*)
		echo "知らない引数: $a" >&2
		exit 2
		;;
	*) OUT=$a ;;
	esac
done
case "$OUT" in /*) ;; *) OUT=$PWD/$OUT ;; esac
[ "$(uname -s)" = Darwin ] || {
	echo "Mac で動かす (uname が $(uname -s))" >&2
	exit 1
}
if [ "$(uname -m)" != x86_64 ]; then
	echo "注意: Intel の Mac ではない ($(uname -m))。Apple Silicon の Mac の値は x86 のゲストに合わない" >&2
fi

T=$(mktemp -d "${TMPDIR:-/tmp}/ydk-smbios.XXXXXX")
trap 'rm -rf "$T"' EXIT
D=$T/yadokari-smbios
mkdir -p "$D"

# 名前 命令...: 出力を $D/名前 に。失敗しても続ける (古い macOS や機種によって無いものがある)
run() {
	local name=$1
	shift
	if "$@" >"$D/$name" 2>/dev/null && [ -s "$D/$name" ]; then
		echo "  $name ($(wc -c <"$D/$name" | tr -d ' ') バイト)"
	else
		rm -f "$D/$name"
		echo "  $name (取れなかった)"
	fi
}

echo "集める:"
run sysctl.txt sysctl hw.model machdep.cpu.brand_string kern.osproductversion kern.osversion
run platform.plist ioreg -a -r -d 1 -c IOPlatformExpertDevice
run efi.plist ioreg -a -p IODeviceTree -r -d 2 -n efi
run smbios.plist ioreg -a -r -d 1 -c AppleSMBIOS
run hardware.plist system_profiler -xml SPHardwareDataType
G=4D1EDE05-38C7-4A6A-9CC6-4BCCA8B38C14 # Apple の NVRAM の GUID
run firmware-features.txt nvram "$G:FirmwareFeatures"
run firmware-features-mask.txt nvram "$G:FirmwareFeaturesMask"
if [ "$MLBROM" = 1 ]; then
	{
		nvram "$G:MLB" 2>/dev/null || true
		nvram "$G:ROM" 2>/dev/null || true
	} >"$D/mlb-rom.txt"
	[ -s "$D/mlb-rom.txt" ] && echo "  mlb-rom.txt" || {
		rm -f "$D/mlb-rom.txt"
		echo "  mlb-rom.txt (取れなかった)"
	}
fi
[ -f "$D/platform.plist" ] || {
	echo "IOPlatformExpertDevice が読めない。ioreg が動くか確かめる" >&2
	exit 1
}
tar -czf "$OUT" -C "$T" yadokari-smbios
echo "書いた: $OUT"
echo "中にシリアル番号やハードウェアの UUID が入る。人に渡さず、Windows の yadokari-xnu の download/ に置いて"
echo "  python -I tools\\smbios-extract.py download\\$(basename "$OUT")"
echo "を動かす (値は画面に出さない)"
