#!/bin/bash
# macOS の Recovery を yadokari-xnu で起動する用意をする (BaseSystem.dmg から)。
#   bash tools/mkrecovery.sh <BaseSystem.dmg> <作業のディレクトリ>
# 作るもの (作業のディレクトリの中):
#   basesystem.img   生のディスクのイメージ (tools/mkbaseimg.sh。ydkd-xnu の --disk=… になる)
#   patch/           イメージの中の Mach-O と共有キャッシュの写し (7-Zip で取り出す。ydkd-xnu の --patchdir=…。
#                    syscall と %gs の書き換えの表を作るのに使う。初めての起動で隣に .ydkpatch の表を作る)
# 起動 (single-user のシェル):
#   ydkd-xnu --boot --boot-args="rd=disk0s1 -s ydk_recovery=1" --disk=<作業>/basesystem.img:ro \
#            --patchdir=<作業>/patch build/xnu.dylib
# 取り出しは、資源のファイル (.lproj、画像、フォントなど) と、Mach-O の無い大きなディレクトリを除く (ファイルごとの
# 手間が重いので。それでも数十分かかる)。シンボリックリンクは取り出さない (表には要らない)
set -euo pipefail
DMG=${1:?BaseSystem.dmg}
W=${2:?作業のディレクトリ}
D=$(cd "$(dirname "$0")" && pwd)
Z=$(bash "$D/find-7z.sh")
mkdir -p "$W"
[ -f "$W/basesystem.img" ] || bash "$D/mkbaseimg.sh" "$DMG" "$W/basesystem.img"
X=()
for e in lproj png tiff tif icns car nib storyboardc strings plist pdf html htm mlmodelc ttf ttc otf heic jpg jpeg gif \
	wav caf aiff aif mp3 m4a json txt xml loctable metallib css js svg rtf rtfd pak dat db sqlite gz zip bom pkg dmg mov \
	mp4 mom omo momd sb cer pem der bin kext dext; do
	X+=("-xr!*.$e")
done
for d in usr/share System/Library/Extensions System/Library/DriverExtensions System/Library/Displays \
	System/Library/ScreenReader System/Library/Templates System/DriverKit System/Library/Audio System/Library/Fonts \
	System/Library/Speech System/Library/LinguisticData; do
	X+=("-x!macOS?Base?System/$d")
done
echo "取り出す (Mach-O の候補): $W/patch"
"$Z" x -y -aos -snl "${X[@]}" -o"$W/patch" "$W/basesystem.img" >"$W/patch-extract.log" 2>&1 || true
echo "取り出した: $(find "$W/patch" -type f | wc -l) 個 (シンボリックリンクの誤りは無視してよい: $W/patch-extract.log)"
