#!/bin/bash
# yadokari-xnu のユーザーランド (静的な Mach-O の busybox と、その libc) を作る。WSL の中で動かす。
#   tools\wsl.ps1 userland-build.sh [musl|busybox|all]
# 元のソース ($YX/src/musl-1.2.5、busybox-1.37.0) には手を入れず、作業用のツリー ($YX/userland/) を毎回作る。
# - musl: tools/userland/musl/port.py が Darwin の x86_64 向けの arch (x86_64_xnu) を足す。libc.a と crt1.o を作る
#   (make -k で、コンパイルできないファイルは一覧に出して先へ進む。要るものはリンクのときに名指しされる)
# - busybox: tools/userland/busybox/ の設定で、musl の見出しに対してビルドし、ld64.lld で静的に結ぶ (後で)
# internal/design/x1-plan.md の「busybox までの道筋」の 8。
set -uo pipefail
REPO=$(cd "$(dirname "$0")/../.." && pwd)
YX=${YX:-/root/yx}
LLVM=/usr/lib/llvm-21/bin
TAG=$(tr -d ' \r\n' <"$REPO/XNU_TAG")
W=$YX/userland
MUSL_SRC=$YX/src/musl-1.2.5
MUSL=$W/musl
WHAT=${1:-all}
mkdir -p "$W"

# Darwin の x86_64 の Mach-O を作る clang の引数。-mno-red-zone: ydkproc ではトラップ (書き換えた syscall、
# ページフォルト) のたびに Windows が例外の記録をゲストの rsp のすぐ下に積むので、rsp の下 128 バイト (red zone) に
# 置いた値が壊れる。自分で作るものは red zone を使わせない (手を入れていない Darwin のバイナリへの対策は別。
# internal/design/x1-plan.md の「X2 の進み具合」)
TARGET="-target x86_64-apple-macos11 -mno-red-zone"

build_musl() {
	python3 -I "$REPO/tools/userland/musl/port.py" "$MUSL_SRC" "$MUSL" "$YX/src/$TAG" || return 1
	cat >"$MUSL/config.mak" <<EOF
AR = $LLVM/llvm-ar
RANLIB = $LLVM/llvm-ranlib
ARCH = x86_64_xnu
SUBARCH =
ASMSUBARCH =
srcdir = .
prefix = $W/sysroot
exec_prefix = \$(prefix)
bindir = \$(exec_prefix)/bin
libdir = \$(prefix)/lib
includedir = \$(prefix)/include
syslibdir = /lib
CC = $LLVM/clang $TARGET
CFLAGS =
CFLAGS_AUTO = -O2 -fno-align-functions -fomit-frame-pointer -fno-unwind-tables -fno-asynchronous-unwind-tables -w -Werror=implicit-function-declaration -Werror=implicit-int -Werror=int-conversion -Werror=incompatible-pointer-types -Qunused-arguments
CFLAGS_C99FSE = -std=c99 -nostdinc -ffreestanding -frounding-math -fno-strict-aliasing
CFLAGS_MEMOPS =
CFLAGS_NOSSP = -fno-stack-protector
CPPFLAGS =
LDFLAGS =
LDFLAGS_AUTO =
CROSS_COMPILE =
LIBCC =
OPTIMIZE_GLOBS = internal/*.c malloc/*.c string/*.c
ALL_TOOLS =
TOOL_LIBS =
ADD_CFI = no
MALLOC_DIR = mallocng
SHARED_LIBS =
AOBJS = \$(LOBJS)
EOF
	(cd "$MUSL" && make -k -j"$(nproc)" lib/libc.a obj/crt/crt1.o >"$W/musl-build.log" 2>&1)
	local rc=$?
	grep -E "error:" "$W/musl-build.log" | sed -E 's/:[0-9]+:[0-9]+: error:/: error:/' | sort | uniq -c | sort -rn | head -40
	echo "musl: make の終了コード $rc、失敗したファイル $(grep -cE '^make: \*\*\* .*Error' "$W/musl-build.log") 個 (ログ $W/musl-build.log)"
	# コンパイルできたものだけで libc.a を作る (make -k は失敗があると libc.a を作らない)
	(cd "$MUSL" && rm -f lib/libc.a && find obj/src -name '*.lo' | sort >"$W/musl-objs.txt" &&
		$LLVM/llvm-ar rcs lib/libc.a $(cat "$W/musl-objs.txt"))
	echo "libc.a: オブジェクト $(wc -l <"$W/musl-objs.txt") 個"
	# 入れる: 見出しと libc.a と crt1.o
	rm -rf "$W/sysroot" && mkdir -p "$W/sysroot/lib" "$W/sysroot/include"
	(cd "$MUSL" && cp -r include/* obj/include/* "$W/sysroot/include/" && cp -r arch/x86_64_xnu/bits/* "$W/sysroot/include/bits/" &&
		for f in arch/generic/bits/*.h; do b=$(basename "$f"); [ -e "$W/sysroot/include/bits/$b" ] || cp "$f" "$W/sysroot/include/bits/"; done &&
		cp lib/libc.a "$W/sysroot/lib/" && { [ -e obj/crt/crt1.o ] && cp obj/crt/crt1.o "$W/sysroot/lib/" || echo "crt1.o が無い"; })
}

# musl で静的な Mach-O を作る: link 出力 オブジェクト...
LDSTATIC="$LLVM/ld64.lld -arch x86_64 -platform_version macos 11.0 11.0 -e __start -no_pie -headerpad 0x400"
link_static() {
	local out=$1
	shift
	$LDSTATIC "$W/sysroot/lib/crt1.o" "$@" "$W/sysroot/lib/libc.a" -o "$out.lld" &&
		python3 -I "$REPO/tools/mkstatic.py" "$out.lld" "$out"
}

# C の試験のプログラム (tests/xnu-boot/user/*.c) を作り、build/xnu-boot に置く (tests/xnu-boot/run.sh が使う)
build_tests() {
	mkdir -p "$W/test" "$REPO/build/xnu-boot"
	for c in "$REPO"/tests/xnu-boot/user/*.c; do
		local n
		n=$(basename "$c" .c)
		$LLVM/clang $TARGET -nostdinc -isystem "$W/sysroot/include" -O2 -c "$c" -o "$W/test/$n.o" &&
			link_static "$W/test/$n" "$W/test/$n.o" && cp "$W/test/$n" "$REPO/build/xnu-boot/$n" &&
			echo "試験のプログラム: build/xnu-boot/$n" || { echo "試験のプログラムを作れない: $n" >&2; return 1; }
	done
}

# busybox: tools/userland/busybox/config の設定で、musl の見出しに対してコンパイルし、ld64.lld で静的に結ぶ。
# Kbuild の「ld -r」(built-in.o) は ld-r.sh で空にし、できたオブジェクトと lib.a を集めて自分でリンクする。
# clang の Darwin のターゲットが定義する __APPLE__ / __MACH__ は外す (busybox が Apple の libc 向けの分岐に入らない
# ように。libc は musl)
build_busybox() {
	local BB=$W/busybox
	rm -rf "$BB" && cp -r "$YX/src/busybox-1.37.0" "$BB" && cp "$REPO/tools/userland/busybox/config" "$BB/.config" &&
		python3 -I "$REPO/tools/userland/busybox/port.py" "$BB" || return 1
	local CCX="$LLVM/clang $TARGET -nostdinc -isystem $W/sysroot/include -U__APPLE__ -U__MACH__ -DYDK_XNU -fno-stack-protector -Wno-error"
	(cd "$BB" && { yes "" | make oldconfig >/dev/null 2>&1; true; } &&
		make -k -j"$(nproc)" CC="$CCX" HOSTCC=gcc LD="sh $REPO/tools/userland/busybox/ld-r.sh" AR="$LLVM/llvm-ar" 			STRIP=true SKIP_STRIP=y busybox >"$W/busybox-build.log" 2>&1)
	grep -E "error:" "$W/busybox-build.log" | sed -E 's/:[0-9]+:[0-9]+: error:/: error:/' | sort | uniq -c | sort -rn | head -30
	# オブジェクト (built-in.o と、ホストの道具は除く) と lib.a
	(cd "$BB" && find . -name '*.o' ! -name 'built-in.o' ! -path './scripts/*' ! -path './applets/usage*' 		! -path './applets/applet_tables*' -size +0 | sort >"$W/busybox-objs.txt" &&
		find . -name 'lib.a' | sort >"$W/busybox-libs.txt")
	echo "busybox: オブジェクト $(wc -l <"$W/busybox-objs.txt") 個、lib.a $(wc -l <"$W/busybox-libs.txt") 個"
	(cd "$BB" && link_static "$W/busybox-bin" $(cat "$W/busybox-objs.txt") $(cat "$W/busybox-libs.txt")) || return 1
	mkdir -p "$REPO/build/xnu-boot" && cp "$W/busybox-bin" "$REPO/build/xnu-boot/busybox" && ls -la "$REPO/build/xnu-boot/busybox"
	# 小さなディストリの RAM ディスク (tools/userland/mkrootfs.py): busybox とアプレットのリンク、/etc など
	(cd "$BB" && make busybox.links HOSTCC=gcc >/dev/null 2>&1) && cp "$BB/busybox.links" "$REPO/build/xnu-boot/busybox.links" &&
		python3 -I "$REPO/tools/userland/mkrootfs.py" "$REPO/build/xnu-boot/rootfs.cpio" "$REPO/build/xnu-boot/busybox" 			"$REPO/build/xnu-boot/busybox.links" "$REPO/tools/userland/rootfs"
}

case $WHAT in
musl) build_musl ;;
tests) build_tests ;;
busybox) build_busybox ;;
all) build_musl && build_tests && build_busybox ;;
*) echo "使い方: userland-build.sh [musl|tests|busybox|all]" >&2; exit 2 ;;
esac
