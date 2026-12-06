#!/bin/bash
# XNU 自身の make を、Linux の上で偽の SDK と xcrun の代わりを使って動かす。
#   tools\wsl.ps1 xnu-make.sh [make のターゲット...]
# 既定のターゲットは installhdrs。ログは $YX/build/xnu-<ターゲット>.log。
# macOS にしかない命令 (/usr/sbin/sysctl -n hw.*、sw_vers) の結果は make の変数に入るだけなので、コマンド行で値を与えて
# 上書きする (makedefs は変えない)。
# BSD の install の -S (安全に写す) は、GNU の install では接尾辞をとる別の意味になるので、*_INSTALL_FLAGS から外す。
# -Werror は既定で外す (BUILD_WERROR=0)。XNU は Apple の clang に合わせた警告の設定で、上流の clang 21 にしかない警告
# (-Wreserved-identifier、-Wunsafe-buffer-usage など) が何十万件も出るため。本当のエラーを追い終えたら警告を整理する。
set -uo pipefail
YX=${YX:-/root/yx}
REPO=$(cd "$(dirname "$0")/../.." && pwd)
# ビルドの種類 (XNU_CONFIG。既定 RELEASE で、本物の Mac と同じ。DEVELOPMENT は assert と錠の確かめが入り、fork や
# フォルトが 3〜4 割遅い。internal/design/perf-3.md の 15。XNU_CONFIG=DEVELOPMENT と WSLENV=XNU_CONFIG/u で作れ、
# オブジェクトは xnu-obj/<種類>_X86_64 に別に置かれる) と LTO (既定は外す。LTO=1 で入れる。外すとリンクが
# 速く、記号が外に見え、オブジェクトがそのまま逆アセンブルできる)
XNU_CONFIG=${XNU_CONFIG:-RELEASE}
BUILD_LTO=${LTO:-0}
TARGETS=${*:-installhdrs}
# 案 A (internal/design/x1-plan.md の「案 A の実装」): すべてのコンパイルに LLVM のパス tools/wsl/winpass を入れる
# (-fplugin でオプションを読ませ、-fpass-plugin で掛ける)。パスのソースが新しければ作り直す。パスを変えても make は
# オブジェクトを作り直さないので、そのときは $YX/build/xnu-obj を消してから作る。見張り (YDKWIN_CHECK=1) は既定で入れる。
# WINPASS=0 で外す (窓の定数のパッチ 0003 / 0004 はもう無いので、外した XNU は起動しない。比べるときだけ)。
# XNU_EXTRA_FLAGS: さらに足す引数
WINPASS=${WINPASS:-1}
if [ "$WINPASS" = 1 ]; then
	WP=$YX/winpass/WinPass.so
	if [ ! -f "$WP" ] || [ "$REPO/tools/wsl/winpass/WinPass.cpp" -nt "$WP" ]; then
		bash "$REPO/tools/wsl/winpass/build.sh" || exit 1
	fi
	XNU_EXTRA_FLAGS="-fplugin=$WP -fpass-plugin=$WP ${XNU_EXTRA_FLAGS:-}"
	export YDKWIN_CHECK=${YDKWIN_CHECK:-1}
fi
# arch 層のヘッダ (src/xnu-arch/include) を読ませ、YDK_XNU_USER を定義する。ARCH_FLAGS_X86_64 は XNU の C と C++ の
# コンパイル、リンク、mig のすべてに付くので、makedefs を変えずに足せる (patches/xnu/0002 がこれを見る)。
# NO_NESTED_PMAP (XNU のソースにある設定。internal/design/x1-plan.md の「X3」): 共有領域と commpage の submap を pmap の
# 入れ子にしない。入れ子だと、そのフォルトは submap の pmap に入り、ydkproc に写す pmap (タスクの pmap) を通らない。
# 入れ子にしなければ、タスクの pmap に直に入る。フラグを変えても make は作り直さないので、$YX/build/xnu-obj を消してから作る
# ヘッダは WSL の中に写してから読ませる。/mnt/d (Windows のドライブ) を -I に置くと、すべての #include がまずそこを
# 探しに行き、全体のビルドが 10 倍ほど遅くなった (227 秒 → 2514 秒)
ARCHINC=$YX/xnu-arch-include
rm -rf "$ARCHINC"
cp -a "$REPO/src/xnu-arch/include" "$ARCHINC"
export PATH=$YX/tools/bin:$PATH
# XNU の版は、本来は SDK の System.kext の Info.plist (CFBundleVersion) から読む。偽の SDK には無いので与える。
# xnu-12377 は macOS 26 の世代で Darwin 25。副版はこちらで決めた値 (Apple の出荷物とは合わない)
export RC_DARWIN_KERNEL_VERSION=${RC_DARWIN_KERNEL_VERSION:-25.0.0}
LOG=$YX/build/xnu-${TARGETS// /_}.log
mkdir -p "$YX/build/xnu-obj" "$YX/build/xnu-sym" "$YX/build/xnu-dst"
start=$(date +%s)
# 並列の数は既定で CPU の数の半分 (WSL2 のほかのディストリのビルドと VM のメモリを分け合うため)。JOBS で変えられる
JOBS=${JOBS:-$(($(nproc) / 2 > 0 ? $(nproc) / 2 : 1))}
make -C "$YX/xnu" $TARGETS -j"$JOBS" \
	SDKROOT="$YX/sdk" HOST_SDKROOT=/ \
	ARCH_CONFIGS=X86_64 KERNEL_CONFIGS="$XNU_CONFIG" BUILD_LTO="$BUILD_LTO" \
	SYSCTL_HW_PHYSICALCPU="$(nproc)" SYSCTL_HW_LOGICALCPU="$(nproc)" \
	MEMORY_SIZE="$(awk '/MemTotal/ {print $2 * 1024}' /proc/meminfo)" HOST_OS_VERSION=26.0 \
	HOST_CC="$YX/tools/bin/host-cc" HOST_FLEX=/usr/bin/flex HOST_BISON=/usr/bin/bison HOST_GM4=/usr/bin/m4 \
	HOST_CODESIGN=/bin/true HOST_CODESIGN_ALLOCATE=/bin/true \
	INSTALL_FLAGS="-c -m 0444" DATA_INSTALL_FLAGS="-c -m 0644" EXEC_INSTALL_FLAGS="-c -m 0755" \
	BUILD_WERROR="${BUILD_WERROR:-0}" PLUTIL="$YX/tools/bin/plutil" \
	ARCH_FLAGS_X86_64="-arch x86_64 -DYDK_XNU_USER=1 -DNO_NESTED_PMAP=1 -I$ARCHINC ${XNU_EXTRA_FLAGS:-}" \
	SRCROOT="$YX/xnu" OBJROOT="$YX/build/xnu-obj" SYMROOT="$YX/build/xnu-sym" DSTROOT="$YX/build/xnu-dst" \
	>"$LOG" 2>&1
rc=$?
echo "make $TARGETS: 終了コード $rc、$(($(date +%s) - start)) 秒、ログ $LOG"
exit $rc
