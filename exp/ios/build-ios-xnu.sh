#!/bin/bash
set -euo pipefail
cd "$(dirname "$0")/../.."
bash tools/wsl/xnu-tree.sh
bash tools/wsl/xnu-make.sh -k || true
XNU_DYLIB_OUT="$PWD/build/ub-ios/xnu.dylib" bash tools/wsl/xnu-arch-build.sh
