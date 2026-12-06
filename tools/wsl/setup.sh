#!/bin/bash
# XNU をビルドする WSL2 のディストリ (Ubuntu 24.04) に、要るパッケージを入れる。root で動かす。
#   tools\wsl.ps1 setup.sh
# ディストリの作り方 (ビルドだけに使い、動かすときは使わない。名前は tools\wsl.ps1 が探す yadokari-xnu-build にするか、
# $env:YDK_WSL_DISTRO で指定する。置き場所は好きな所でよい):
#   wsl --install Ubuntu-24.04 --name yadokari-xnu-build --location <置き場所> --no-launch
# この後の準備は tools\wsl.ps1 bootstrap.sh がまとめて行う (このスクリプトもそこから呼ぶ)。
# LLVM は Windows 側 (MSYS2) と同じ 21 系を apt.llvm.org から入れる (xnulinux の scripts/vm-xnu-build.sh と同じ所)。
set -euo pipefail
export DEBIAN_FRONTEND=noninteractive
LLVM=21

apt-get update -qq
apt-get install -y -qq ca-certificates wget gnupg lsb-release >/dev/null
if [ ! -x /usr/lib/llvm-$LLVM/bin/clang ]; then
	install -d /etc/apt/keyrings
	wget -qO /etc/apt/keyrings/apt.llvm.org.asc https://apt.llvm.org/llvm-snapshot.gpg.key
	echo "deb [signed-by=/etc/apt/keyrings/apt.llvm.org.asc] http://apt.llvm.org/noble/ llvm-toolchain-noble-$LLVM main" \
		>/etc/apt/sources.list.d/llvm$LLVM.list
	apt-get update -qq
fi
apt-get install -y -qq \
	build-essential git python3 python3-yaml bison flex m4 unifdef tcsh pax cpio xz-utils zstd 7zip \
	cmake ninja-build uuid-dev libbsd-dev libssl-dev zlib1g-dev libmd-dev \
	clang-$LLVM lld-$LLVM llvm-$LLVM llvm-$LLVM-dev libclang-$LLVM-dev >/dev/null
for t in clang lld llvm-otool llvm-nm llvm-lipo llvm-strip llvm-objdump; do
	command -v /usr/lib/llvm-$LLVM/bin/$t >/dev/null || { echo "見つからない: $t" >&2; exit 1; }
done
/usr/lib/llvm-$LLVM/bin/clang --version | head -1
echo "setup done"
