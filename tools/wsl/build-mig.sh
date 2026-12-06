#!/bin/bash
# mig と migcom (Apple の bootstrap_cmds。APSL-2.0) を Linux 向けにビルドする。XNU のビルドが .defs から
# ヘッダと C を作るのに使う。Mach のヘッダは、XNU の作業用のツリー ($YX/xnu。tools/wsl/xnu-tree.sh) のものを使う。
#   tools\wsl.ps1 build-mig.sh
# できるもの: $YX/tools/bin/mig、$YX/tools/libexec/migcom
set -euo pipefail
YX=${YX:-/root/yx}
TAG=bootstrap_cmds-138
SRC=$YX/src/$TAG
OUT=$YX/tools
B=$YX/build/mig
if [ ! -d "$SRC/.git" ]; then
	git -c advice.detachedHead=false clone -q --depth 1 --branch "$TAG" https://github.com/apple-oss-distributions/bootstrap_cmds "$SRC"
fi
[ -d "$YX/xnu/osfmk/mach" ] || { echo "XNU の作業用のツリーが無い ($YX/xnu)。先に xnu-tree.sh" >&2; exit 1; }

rm -rf "$B"
mkdir -p "$B/inc" "$OUT/bin" "$OUT/libexec"
# Mach のヘッダだけを XNU から見せる (sys/ などは glibc のものを使う)
ln -s "$YX/xnu/osfmk/mach" "$B/inc/mach"
cd "$B"
cp "$SRC"/migcom.tproj/*.c "$SRC"/migcom.tproj/*.h "$SRC"/migcom.tproj/parser.y "$SRC"/migcom.tproj/lexxer.l .
bison -y -d parser.y -o y.tab.c
flex -o lex.yy.c lexxer.l
CC=/usr/lib/llvm-21/bin/clang
# Mach のヘッダは __has_feature を使うので clang でビルドする (Ubuntu 24.04 の gcc 13 には無い)
CFLAGS="-O2 -g -std=gnu99 -w -I. -I$B/inc -include $B/compat.h -DMIG_VERSION=\"$TAG\""
cat >compat.h <<'EOF'
/* migcom を Linux でビルドするための足りない定義 (Apple の sys/cdefs.h などにあるもの) */
#pragma once
#include <sys/cdefs.h>
#include <sys/types.h>
#include <stdint.h>
#include <apple-cdefs.h>
#ifndef __DARWIN_ALIAS
#define __DARWIN_ALIAS(x)
#endif
EOF
# Mach のヘッダが読む Apple のヘッダのうち、glibc に無いもの (tools/wsl/mig-compat)
cp -r "$(dirname "$0")"/mig-compat/. inc/
rm -f inc/README.md
ln -s "$YX/xnu/bsd/sys/_types" inc/sys/_types
ln -s "$YX/xnu/libkern/libkern" inc/libkern
# Xcode のプロジェクト (mig.xcodeproj) が migcom にコンパイルするファイル。handler.c は使われていない古いもの
SRCS="error.c global.c header.c mig.c routine.c server.c statement.c string.c type.c user.c utils.c y.tab.c lex.yy.c"
$CC $CFLAGS -o "$OUT/libexec/migcom" $SRCS 2>"$B/build.log" || { tail -40 "$B/build.log"; exit 1; }
install -m 755 "$SRC/migcom.tproj/mig.sh" "$OUT/bin/mig"
# mig は MIGCC (実行ファイル 1 つ) で .defs をプリプロセスする。clang に Darwin のターゲットを付けて呼ぶラッパー
printf '#!/bin/sh
exec /usr/lib/llvm-21/bin/clang -target x86_64-apple-macos11 "$@"
' >"$OUT/bin/mig-cc"
chmod 755 "$OUT/bin/mig-cc"
echo "migcom: $OUT/libexec/migcom"
"$OUT/libexec/migcom" -version 2>&1 | head -1 || true
