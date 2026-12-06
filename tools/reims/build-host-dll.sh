#!/bin/bash
# SPDX-License-Identifier: MIT
#
# reims-vgpu のホストのライブラリ (crates/reims-vgpu-c の cdylib、reims_vgpu_c.dll) を Windows で作る
# (internal/design/metal-stage0.md の 3.4 と 5 の 1)。reims-vgpu は GPL-2.0-or-later OR LGPL-3.0-or-later で、
# LGPL-3.0-or-later を選び、yadokari-xnu は別の DLL として LoadLibrary で読む (internal/research/licenses-and-tools.md)。
# この台本はソースを取って作るだけで、reims のコードを含まない。
#
# MSYS2 の CLANG64 の bash で動かす (PowerShell からは):
#   $env:MSYSTEM='CLANG64'; D:\MSYS2\usr\bin\bash.exe -lc "bash /d/projects/yadokari-xnu/tools/reims/build-host-dll.sh [<reims-vgpu のソース>]"
# ソースの既定は ref/reims-vgpu (git の外。ゲストの kext と bundle と同じ commit にする。tools/mac/reims-guest-build.sh)。
#
# 前もって入れておくもの (どれも D: に置く。C: に置かない):
#   - MSYS2 (このマシンは D:\MSYS2) の包み: make diffutils と CLANG64 の clang lld pkgconf ninja cmake python egl-headers
#       pacman -S --needed make diffutils mingw-w64-clang-x86_64-{clang,lld,pkgconf,ninja,cmake,python,egl-headers}
#     (egl-headers: reims が静的に入れる SDL3 をソースから作る時に EGL/egl.h が要る。reims の install の台本は
#     代わりに Mesa を丸ごと入れる)
#   - Rust: reims の rust-toolchain.toml の nightly を gnullvm の host で。RUSTUP_HOME と CARGO_HOME を D: にして
#       rustup toolchain install nightly-2026-11-03-x86_64-pc-windows-gnullvm --profile minimal
#   - reims の install の台本 (scripts/install.ps1、install-ctl.sh) は使わない (WHPX を有効にするなど、要らないことをする)
# 出来るもの: <ソース>/target/release/reims_vgpu_c.dll (Windows の標準の DLL だけに依存。Vulkan は実行時に読む)
set -o pipefail
REPO=$(cd "$(dirname "$0")/../.." && pwd)
SRC=${1:-$REPO/ref/reims-vgpu}
# Rust の置き場は D: に固定する (REIMS_RUSTUP_HOME / REIMS_CARGO_HOME で変える)。scoop などが RUSTUP_HOME と
# CARGO_HOME を環境に入れているので、「無ければ D:」の既定にすると C: のものが使われ、ツールチェインとクレートが C: に
# 入った (12-03)。見つからないツールチェインを勝手に入れない (RUSTUP_AUTO_INSTALL=0)
export RUSTUP_HOME=${REIMS_RUSTUP_HOME:-/d/tools/reims-rust/rustup}
export CARGO_HOME=${REIMS_CARGO_HOME:-/d/tools/reims-rust/cargo}
export RUSTUP_AUTO_INSTALL=0
# rustup の代理 (cargo、rustc) の置き場。このマシンでは scoop の rustup
RUSTUP_BIN=${RUSTUP_BIN:-/c/Users/$USERNAME/scoop/apps/rustup/current/.cargo/bin}
export PATH="$RUSTUP_BIN:$PATH"
CHANNEL=$(sed -n 's/^channel *= *"\([^"]*\)".*/\1/p' "$SRC/rust-toolchain.toml")
[ -n "$CHANNEL" ] || { echo "rust-toolchain.toml に channel が無い: $SRC" >&2; exit 1; }
export RUSTUP_TOOLCHAIN=$CHANNEL-x86_64-pc-windows-gnullvm
# C と C++ は CLANG64 の clang (cl.exe を拾うと SDL3 の CMake が落ちる)
export CC=clang CXX=clang++ AR=llvm-ar CMAKE_GENERATOR="MSYS Makefiles"
export CC_x86_64_pc_windows_gnullvm=clang CXX_x86_64_pc_windows_gnullvm=clang++
export AR_x86_64_pc_windows_gnullvm=llvm-ar CMAKE_GENERATOR_x86_64_pc_windows_gnullvm="MSYS Makefiles"
[ -f /clang64/include/EGL/egl.h ] || { echo "EGL の見出しが無い (mingw-w64-clang-x86_64-egl-headers を入れる)" >&2; exit 1; }
cd "$SRC" || exit 1
echo "reims-vgpu: $(git log -1 --format='%h %ad %s' --date=short 2>/dev/null)"
echo "rustc: $(rustc --version)"
echo "clang: $(clang --version | head -1)"
cargo build --release -p reims-vgpu-c -j "${JOBS:-8}" 2>&1 | grep -v '^\s*Compiling '
rc=${PIPESTATUS[0]}
ls -la target/release/reims_vgpu_c.dll 2>/dev/null
exit "$rc"
