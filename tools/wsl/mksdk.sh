#!/bin/bash
# 偽の SDK ($YX/sdk) を、Apple の公開ソースの部品だけで組む。Apple の SDK (Xcode) は使わない。
#   tools\wsl.ps1 mksdk.sh
# 先に fetch-deps.sh と install-tools.sh を動かしておく。今入れるもの:
# - AvailabilityVersions: Availability*.h、os/availability.h、usr/local/libexec/availability.pl
set -euo pipefail
YX=${YX:-/root/yx}
SDK=$YX/sdk
AV=$YX/src/AvailabilityVersions-157.2
mkdir -p "$SDK"

# AvailabilityVersions (cmake と ninja。xcrun --find で探す)
rm -rf "$YX/build/av"
make -s -C "$AV" install SRCROOT="$AV" OBJROOT="$YX/build/av/obj" SYMROOT="$YX/build/av/sym" DSTROOT="$SDK" \
	>"$YX/build/av.log" 2>&1 || { tail -30 "$YX/build/av.log"; exit 1; }
for f in usr/include/Availability.h usr/include/AvailabilityVersions.h usr/include/os/availability.h \
	usr/local/libexec/availability.pl; do
	[ -e "$SDK/$f" ] || { echo "AvailabilityVersions: $f ができていない" >&2; exit 1; }
done
echo "AvailabilityVersions: $(find "$SDK" -type f | wc -l) 個のファイル"
echo "macOS の版の一覧の最後: $("$SDK/usr/local/libexec/availability.pl" --macosx | tail -1)"

# XNU のカーネルのビルドが -I で読む SDK のディレクトリ (Apple の非公開ヘッダの置き場所)。今は空で作る。
# 中身が要るものは、コンパイルのエラーを見て、公開ソースの部品か互換ヘッダで埋める
for d in usr/local/include/kernel usr/local/include/iBoot \
	System/Library/Frameworks/Kernel.framework/Versions/A/PrivateHeaders/platform \
	System/Library/Frameworks/Kernel.framework/Versions/A/PrivateHeaders/AppleFeatures; do
	mkdir -p "$SDK/$d"
done
echo "カーネル用の非公開ヘッダの置き場所 (空) を作った"

# libdispatch の firehose のヘッダ (XNU の libkern/os/log.c と bsd/kern/subr_log.c が読む)。firehose/*_private.h は
# XNU 自身が持つので、外から要るのはこれだけ
# libdispatch の xcodeconfig/libfirehose_kernel.xcconfig と同じ unifdef をかけてから入れる (カーネル向けの定義は
# OS_FIREHOSE_SPI で囲まれている)。unifdef は中身を変えたら 1 を返す
LD=$YX/src/libdispatch-1542.100.32
FH=$SDK/usr/local/include/kernel/os/firehose_buffer_private.h
mkdir -p "$(dirname "$FH")"
unifdef -DKERNEL=1 -DOS_FIREHOSE_SPI=1 -DOS_VOUCHER_ACTIVITY_SPI_TYPES=1 -UOS_VOUCHER_ACTIVITY_SPI \
	-o "$FH" "$LD/os/firehose_buffer_private.h" || [ $? = 1 ]
grep -q 'FIREHOSE_BUFFER_KERNEL_DEFAULT_CHUNK_COUNT' "$FH" || { echo "firehose のカーネル向けの定義が無い" >&2; exit 1; }
echo "libdispatch: os/firehose_buffer_private.h (unifdef 済み)"
