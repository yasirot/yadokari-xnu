#!/bin/bash
set -euo pipefail
cd "$(dirname "$0")/../.."
XNU_DYLIB_OUT="$PWD/build/ub-ios/xnu.dylib" bash tools/wsl/xnu-arch-build.sh
