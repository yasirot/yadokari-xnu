#!/bin/bash
# XNU のビルドに使う小さな道具を置く (root で)。mig と migcom は build-mig.sh が作る。
#   tools\wsl.ps1 install-tools.sh
# - /usr/bin/xcrun: tools/wsl/xcrun (XNU の makedefs が決め打ちで呼ぶ)
# - $YX/tools/bin/darwin-clang, darwin-clang++: clang 21 に Darwin のターゲットを付けて呼ぶ。Linux の clang は
#   Darwin のターゲットでないと -arch を受けないため。OS の版は入れない (XNU の -mmacosx-version-min とぶつかる)
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
YX=${YX:-/root/yx}
LLVM=/usr/lib/llvm-21/bin
install -m 755 "$HERE/xcrun" /usr/bin/xcrun
install -D -m 755 "$HERE/iig" "$YX/tools/bin/iig"
install -D -m 755 "$HERE/plutil" "$YX/tools/bin/plutil"
# XNU は platform のパスの名前 (MacOSX.platform) から PLATFORM を決める
mkdir -p "$YX/tools/bin" "$YX/sdk" "$YX/platforms/MacOSX.platform"
for n in clang clang++; do
	# リンクのときは ld64.lld を使わせる (Linux の clang は既定で GNU ld を呼ぶ)
	cat >"$YX/tools/bin/darwin-$n" <<EOF
#!/bin/sh
for a in "\$@"; do
	case "\$a" in -c | -E | -S | -M | -MM) exec $LLVM/$n -target x86_64-apple-darwin "\$@" ;; esac
done
exec $LLVM/$n -target x86_64-apple-darwin -fuse-ld=lld "\$@"
EOF
	chmod 755 "$YX/tools/bin/darwin-$n"
done
# ホストの道具 (XNU の SETUP/) の include の道: tools/wsl/mig-compat と host-compat と、XNU のヘッダ
# (XNU の作業用のツリー $YX/xnu が要る)。mach/ は XNU の osfmk/mach の各ファイルへのリンクに、mach_init.h を足したもの
X=$YX/xnu
[ -d "$X/osfmk/mach" ] || { echo "XNU の作業用のツリーが無い ($X)。先に xnu-tree.sh" >&2; exit 1; }
HI=$YX/host-inc
rm -rf "$HI"
mkdir -p "$HI/mach" "$HI/mach-o" "$HI/sys"
cp -r "$HERE"/mig-compat/. "$HERE"/host-compat/. "$HI"/
rm -f "$HI/README.md"
for f in "$X"/osfmk/mach/*; do
	[ -e "$HI/mach/$(basename "$f")" ] || ln -s "$f" "$HI/mach/"
done
for f in "$X"/EXTERNAL_HEADERS/mach-o/*; do
	[ -e "$HI/mach-o/$(basename "$f")" ] || ln -s "$f" "$HI/mach-o/"
done
ln -s "$X/EXTERNAL_HEADERS/architecture" "$HI/architecture"
for f in "$X"/osfmk/i386/*.h; do
	[ -e "$HI/i386/$(basename "$f")" ] || ln -s "$f" "$HI/i386/"
done
ln -s "$X/libkern/libkern" "$HI/libkern"
ln -s "$X/bsd/sys/_types" "$HI/sys/_types"
cat >"$YX/tools/bin/host-cc" <<EOF
#!/bin/sh
# XNU のホストの道具を Linux 向けにコンパイルする (tools/wsl/install-tools.sh が作る)。
# リンクのときは libuuid と libbsd を足す (uuid_generate、getprogname などは macOS では libSystem にある)
for a in "\$@"; do
	case "\$a" in -c | -E | -S | -M | -MM) exec $LLVM/clang -I$HI -include $HI/host-prelude.h "\$@" ;; esac
done
exec $LLVM/clang -I$HI -include $HI/host-prelude.h "\$@" -luuid -lbsd
EOF
chmod 755 "$YX/tools/bin/host-cc"

for t in cc clang mig migcom ld lipo nm otool strip libtool unifdef cmake ninja m4; do
	printf '%-8s %s\n' "$t" "$(xcrun -find $t 2>&1)"
done
xcrun -find codesign_allocate >/dev/null 2>&1 && { echo "codesign_allocate が見つかってはいけない" >&2; exit 1; }
echo "install-tools done"
