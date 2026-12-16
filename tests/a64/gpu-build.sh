#!/bin/bash
# ARM のアプリに見せる Metal の bundle (reims-graphics.bundle の arm64e と arm64) を、ふだんの macOS の中の Xcode で作る (本物の Mac は要らない)。
#   共有フォルダの reims に、ref/reims-vgpu の guest と crates/reims-vgpu-graphics/include、この台本と patches/reims-vgpu/sdk-compat.h を置いておく:
#   pwsh -File tests\a64\full.ps1 -X86 -App '' -Put <そのフォルダ> -Stay 1 -Limit 1500 -After 'bash /Volumes/ydk/reims/gpu-build.sh'
# 作る場所はゲストの /private/tmp。出来たものは共有フォルダの out に置く (ホストで download\arm64 に写す)。入れてある x86_64 の bundle は触らない
# 出来たものは仮の署名。Apple のアプリ (本物の AMFI の library validation) に読ませるには、続けて tools/mac/sign-bundle.sh で署名する (ゲストの中でよい。
# 鍵は download\amfi-key。共有フォルダを通して渡し、終わったらゲストからも共有フォルダからも消す)
# reims-vgpu は GPL-2.0-or-later OR LGPL-3.0-or-later (LGPL-3.0-or-later を選ぶ)
S=/Volumes/ydk/reims; W=/private/tmp/reims-a64; O=/Volumes/ydk/out
export DEVELOPER_DIR=/Applications/Xcode.app/Contents/Developer
mkdir -p $O; exec >$O/build.log 2>&1; set -x
rm -rf $W; mkdir -p $W; cp -R $S/guest $S/crates $S/sdk-compat.h $W/ || exit 1
date; xcodebuild -version; xcrun --sdk macosx --show-sdk-version
CXX="xcrun clang++"
printf '#import <Metal/Metal.h>\nMTLTensorPlaneType ydk_probe;\n' >$W/probe.mm
xcrun clang++ -x objective-c++ -fsyntax-only -isysroot "$(xcrun --sdk macosx --show-sdk-path)" $W/probe.mm 2>/dev/null || CXX="xcrun clang++ -Wno-unused-command-line-argument -include $W/sdk-compat.h"
make -j 10 -C $W/guest/bundle BUILD=$W/b CXX="$CXX" PACKAGE_ARCHS="arm64e arm64" package; echo "make rc $?"
lipo -archs $W/b/package/reims-graphics.bundle/Contents/MacOS/reims-graphics
cp $W/b/reims-graphics.bundle.tgz $O/ && echo copied; date
