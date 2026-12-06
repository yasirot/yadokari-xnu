#!/bin/bash
# SPDX-License-Identifier: MIT
# reims-vgpu のゲストの部品を Mac で作る (internal/design/metal-plan.md の道 R)。
#   - ReimsGraphics.kext: Graft を通さない「ふつうの kext」として結ぶ。reims の組み立て済みのもの
#     (guest/prebuilt) は Graft が後から結ぶ形 (親クラスの参照が __DATA,__graft の仮の記号) で、yadokari の
#     kxld では結べない。コンパイルは reims の guest/kext/Makefile の規則のまま、最後の結びだけを
#     ふつうの kext の結び (-nostdlib -Xlinker -kext ... -lcc_kext) にし、src/Info.plist (gate の印の無い元の
#     personality と、IOGraphicsFamily などへの依存) を付ける。
#   - reims-graphics.bundle: reims の guest/bundle の package をそのまま (ad-hoc の署名付き)。
# RgfxGate と Graft は作らない (yadokari のカーネルは自前なので要らない見込み)。
#
# reims-vgpu は GPL-2.0-or-later OR LGPL-3.0-or-later (LGPL-3.0-or-later を選ぶ)。この台本はその
# ソースを取って作るだけで、reims のコードを含まない。
#
#   bash reims-guest-build.sh WORK COMMIT
#     WORK    作業の場所 (例 /Volumes/ext_hdd/yadokari-xnu/reims-build)
#     COMMIT  reims-vgpu の commit の 40 桁の hash (短い形では fetch できない。ホストの DLL と同じものにする)
#   DEVELOPER_DIR を渡すと、その Xcode で作る。出来たものは WORK/out/<COMMIT>/ に置く。
set -euo pipefail
WORK=${1:?WORK}
COMMIT=${2:?COMMIT}
SRC=$WORK/reims-vgpu
OUT=$WORK/out/$COMMIT
mkdir -p "$WORK" "$OUT"

if [ ! -d "$SRC/.git" ]; then
	git init -q "$SRC"
	git -C "$SRC" remote add origin https://github.com/steelbrain/reims-vgpu
fi
if ! git -C "$SRC" cat-file -e "$COMMIT^{commit}" 2>/dev/null; then
	git -C "$SRC" fetch -q --depth 1 origin "$COMMIT"
fi
git -C "$SRC" checkout -q --detach "$COMMIT"
git -C "$SRC" clean -qfdx guest
echo "reims-vgpu: $(git -C "$SRC" log -1 --format='%h %ad %s' --date=short)"
echo "xcode: $(xcodebuild -version | head -1), sdk $(xcrun --sdk macosx --show-sdk-version)"

# --- ReimsGraphics.kext (ふつうの kext) ---
B=$WORK/build/$COMMIT/kext
cat > "$WORK/plain-link.mk" <<'EOF'
# reims-guest-build.sh が guest/kext/Makefile に足す規則: Graft を通さない、ふつうの kext の結び
PLAIN = $(BUILD)/plain/$(NAME).kext
.PHONY: plain
plain: $(OBJECTS)
	rm -rf $(PLAIN)
	mkdir -p $(PLAIN)/Contents/MacOS
	xcrun clang++ $(ARCH) -nostdlib -Xlinker -kext $(OBJECTS) -lcc_kext -o $(PLAIN)/Contents/MacOS/$(NAME)
	sed 's/@VERSION@/$(VERSION)/g' src/Info.plist > $(PLAIN)/Contents/Info.plist
	plutil -lint $(PLAIN)/Contents/Info.plist
EOF
make -C "$SRC/guest/kext" -f Makefile -f "$WORK/plain-link.mk" BUILD="$B" plain
rm -rf "$OUT/ReimsGraphics.kext"
cp -R "$B/plain/ReimsGraphics.kext" "$OUT/"

# --- reims-graphics.bundle ---
# reims は新しい SDK (Xcode 27 系) で作っている。SDK に MTLTensorPlaneType が無ければ (Xcode 26.3 の
# 26.2 の SDK など)、patches/reims-vgpu/sdk-compat.h (LGPL のパッチ。この台本の隣の sdk-compat.h に置く)
# を ObjC++ のコンパイルに読ませる。
BB=$WORK/build/$COMMIT/bundle
BCXX="xcrun clang++"
PROBE=$WORK/sdk-probe.mm
printf '#import <Metal/Metal.h>\nMTLTensorPlaneType ydk_probe;\n' > "$PROBE"
if ! xcrun clang++ -x objective-c++ -fsyntax-only -isysroot "$(xcrun --sdk macosx --show-sdk-path)" "$PROBE" 2>/dev/null; then
	COMPAT=$(cd "$(dirname "$0")" && pwd)/sdk-compat.h
	[ -f "$COMPAT" ] || { echo "SDK が古いのに $COMPAT が無い" >&2; exit 1; }
	echo "SDK が古いので互換の見出しを読ませる: $COMPAT"
	BCXX="xcrun clang++ -Wno-unused-command-line-argument -include $COMPAT"
fi
make -C "$SRC/guest/bundle" BUILD="$BB" CXX="$BCXX" package
rm -rf "$OUT/reims-graphics.bundle"
cp -R "$BB/package/reims-graphics.bundle" "$OUT/"

# --- 記録 ---
{
	echo "reims-vgpu $COMMIT"
	echo "built $(date -u +%Y-%m-%dT%H:%M:%SZ) on $(sw_vers -productVersion) with $(xcodebuild -version | head -1)," \
		"sdk $(xcrun --sdk macosx --show-sdk-version), bundle compiler: $BCXX"
	(cd "$OUT" && find ReimsGraphics.kext reims-graphics.bundle -type f -exec shasum -a 256 {} \;)
} > "$OUT/build-info.txt"
cat "$OUT/build-info.txt"
