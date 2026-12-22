#!/bin/bash
# 遊ぶための一式を build/play (か引数のディレクトリ) に作る。開発中の build を作り直しても変わらない、別の一式。
#   bash tools/mkplay.sh [出力のディレクトリ]
# 中身: ydkd-xnu.exe、ydkproc.exe、xnu.dylib (+ .poison)、rootfs.cpio (busybox のディストリ)、dyld-lib (本物の dyld。
# /usr/lib に見せる)、apple-bin (Apple のコマンド。/apple に見せる)、play.ps1 (起動)、README.txt、ネットワークの DLL
# (libslirp など。licenses/ にライセンスの文)。共有キャッシュ (4.7 GB) は写さず、play.ps1 の -HostDir で場所を
# 渡す (既定はこのリポジトリの mac_data)。フォルダーごと別の PC に写すときは mac_data/System/Library/dyld も写して
# -HostDir で指す。
set -eu
cd "$(dirname "$0")/.."
OUT=${1:-build/play}
B=build/xnu-boot
for f in build/ydkd-xnu.exe build/ydkproc.exe build/xnu.dylib "$B/busybox" "$B/busybox.links"; do
	[ -f "$f" ] || { echo "$f が無い" >&2; exit 1; }
done
rm -rf "$OUT" && mkdir -p "$OUT"
cp build/ydkd-xnu.exe build/ydkproc.exe build/xnu.dylib "$OUT/"
[ -f build/xnu.dylib.poison ] && cp build/xnu.dylib.poison "$OUT/"
# 起動時の kext (System.kext の KPI の仮の kext。ydkd-xnu は xnu.dylib の横の xnu-kexts を渡す)。Recovery の GUI
# (play.ps1 -RecoveryGui) には画面 (gfx-kexts) と入力 (hid-kexts)、SMC の装置 (smc-kexts。-SmcKeyFile)、
# AppleKeyStore の依存の代わり (aks-kexts。-InstallStage3) の kext も写す。
# Apple の kext の取り出し (download/work の hid26、kdk26-kc) は写さず、play.ps1 がリポジトリのものを指す (ディスクのイメージと同じ)
for k in xnu-kexts gfx-kexts hid-kexts net-kexts smc-kexts aks-kexts audio-kexts; do
	rm -rf "${OUT:?}/$k"
	[ -d "build/$k" ] && cp -r "build/$k" "$OUT/"
done
# ネットワーク (play.ps1 の Recovery で --net。internal/design/network.md): ydkd-xnu が実行時に読む libslirp と依存の DLL
# (make が MSYS2 の /ucrt64/bin から build/ に写したもの) と、そのライセンスの文 (glib、libintl、libiconv は LGPL)
NET_DLLS="libslirp-0.dll libglib-2.0-0.dll libintl-8.dll libiconv-2.dll libpcre2-8-0.dll"
for d in $NET_DLLS; do
	[ -f "build/$d" ] && cp "build/$d" "$OUT/"
done
if [ -f "$OUT/libslirp-0.dll" ]; then
	LIC=${SLIRP_PREFIX:-/ucrt64}/share/licenses
	mkdir -p "$OUT/licenses"
	for p in libslirp glib2 gettext-runtime libiconv pcre2; do
		[ -d "$LIC/$p" ] && cp -r "$LIC/$p" "$OUT/licenses/"
	done
	{
		echo "ネットワーク (play.ps1 の --net) のために ydkd-xnu.exe が実行時に読む DLL と、その出どころ (MSYS2 の UCRT64 の包み)。"
		echo "ydkd-xnu.exe はこれらを取り込まず、--net の時だけ読む。どの DLL も同じ名前の別の版に差し替えられる。"
		echo "  libslirp-0.dll     mingw-w64-ucrt-x86_64-libslirp     BSD-3-Clause      licenses/libslirp"
		echo "  libglib-2.0-0.dll  mingw-w64-ucrt-x86_64-glib2        LGPL-2.1-or-later licenses/glib2"
		echo "  libintl-8.dll      mingw-w64-ucrt-x86_64-gettext-runtime LGPL-2.1-or-later licenses/gettext-runtime/intl"
		echo "  libiconv-2.dll     mingw-w64-ucrt-x86_64-libiconv     LGPL-2.1-or-later licenses/libiconv/COPYING.LIB"
		echo "  libpcre2-8-0.dll   mingw-w64-ucrt-x86_64-pcre2        BSD-3-Clause      licenses/pcre2"
		echo "ソースは MSYS2 の包みのソース (https://packages.msys2.org/ の各包みの頁) から得られる。版:"
		command -v pacman >/dev/null && pacman -Q mingw-w64-ucrt-x86_64-libslirp mingw-w64-ucrt-x86_64-glib2 \
			mingw-w64-ucrt-x86_64-gettext-runtime mingw-w64-ucrt-x86_64-libiconv mingw-w64-ucrt-x86_64-pcre2 2>/dev/null |
			sed 's/^/  /'
	} >"$OUT/licenses/README-net.txt"
else
	echo "注意: build/libslirp-0.dll が無いので、この一式にはネットワークが無い (MSYS2 の mingw-w64-ucrt-x86_64-libslirp)" >&2
fi
T=$(mktemp -d)
cp -r tools/userland/rootfs/. "$T/"
# dyld と Apple のコマンドは RAM ディスクに入れず、--hostdir で渡す (hostfs が syscall と %gs の命令を書き換える。
# RAM ディスクの Mach-O は %gs を書き換えない)
if [ -f mac_data/usr/lib/dyld ]; then
	mkdir -p "$OUT/dyld-lib" "$OUT/apple-bin"
	cp -r mac_data/usr/lib/. "$OUT/dyld-lib/"  # dyld と zsh のモジュール (/usr/lib/zsh)
	for d in mac_data/bin mac_data/usr/bin mac_data/usr/sbin; do
		[ -d "$d" ] && cp "$d"/* "$OUT/apple-bin/"
	done
fi
if [ -d mac_data/usr/share/terminfo ]; then
	mkdir -p "$OUT/terminfo" && cp -r mac_data/usr/share/terminfo/. "$OUT/terminfo/"
fi
if [ -d mac_data/System/Library/CoreServices ]; then
	mkdir -p "$OUT/coreservices" && cp mac_data/System/Library/CoreServices/* "$OUT/coreservices/"
fi
python -I tools/userland/mkrootfs.py "$OUT/rootfs.cpio" "$B/busybox" "$B/busybox.links" "$T"
rm -rf "$T"
# 自前の道具 (kextls: 読み込まれている kext を並べる。macOS の IOKit を使う)。busybox の形では /apple、launchd の形では
# /usr/local/bin に見せる
if [ -f build/xnu-boot/kextls ]; then
	mkdir -p "$OUT/apple-bin" "$OUT/local-bin"
	cp build/xnu-boot/kextls "$OUT/apple-bin/" && cp build/xnu-boot/kextls "$OUT/local-bin/"
fi
# launchd で起動する形 (play.ps1 -Launchd): macOS と同じ並びの小さな RAM ディスクと、コンソールの zsh の LaunchDaemon
bash tools/userland/mkmacroot.sh "$OUT/macroot.cpio" >/dev/null
mkdir -p "$OUT/launchd" && cp tools/userland/launchd/*.plist "$OUT/launchd/"
cp tools/play/play.ps1 tools/play/README.txt "$OUT/"
echo "作った: $OUT (起動: powershell -ExecutionPolicy Bypass -File $OUT/play.ps1)"
