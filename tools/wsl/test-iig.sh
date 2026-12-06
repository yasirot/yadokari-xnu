#!/bin/bash
# iig の出力を Mac で作る流れの試験 (Mac を使わず、iig を偽物に替えて WSL の上で通す)。
#   tools\wsl.ps1 test-iig.sh
# 先に `xnu-make.sh -k installhdrs` で iig の要求を記録しておく。本物の出力 ($YX/iig-out) には触らない。
set -uo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
REPO=$(cd "$HERE/../.." && pwd)
YX=${YX:-/root/yx}
T=$(mktemp -d)
trap 'rm -rf "$T"' EXIT
pass=0; fail=0
ok() { pass=$((pass + 1)); echo "PASS $1"; }
ng() { fail=$((fail + 1)); echo "FAIL $1"; }

bash "$HERE/iig-pack.sh" >"$T/pack.log" 2>&1 && ok "pack ($(tail -1 "$T/pack.log"))" || { ng "pack"; cat "$T/pack.log"; exit 1; }
n=$(sort -u "$YX/build/iig-requests.txt" | wc -l)

# 偽の iig: 引数に WSL のパスが残っていないこと、-isysroot が与えた SDK であることを確かめ、印だけの出力を書く
mkdir -p "$T/sdk"
cat >"$T/fake-iig" <<EOS
#!/bin/bash
case "\$*" in *"/root/yx/"*) echo "WSL のパスが残っている: \$*" >&2; exit 1 ;; esac
case "\$*" in *"-isysroot $T/sdk "*) ;; *) echo "-isysroot が違う" >&2; exit 1 ;; esac
while [ \$# -gt 0 ]; do case "\$1" in --def) d=\$2; shift 2 ;; --header) h=\$2; shift 2 ;; --impl) c=\$2; shift 2 ;; *) shift ;; esac; done
[ -f "\$d" ] || { echo "\$d が無い" >&2; exit 1; }
echo "// fake header \$(basename "\$d")" >"\$h"; echo "// fake impl \$(basename "\$d")" >"\$c"
EOS
chmod 755 "$T/fake-iig"
if IIG="$T/fake-iig" SDK="$T/sdk" bash "$REPO/tools/mac/iig-gen.sh" "$REPO/build/iig-pack.tar.gz" "$T/iig-out.tar.gz" >"$T/gen.log" 2>&1; then
	got=$(tar -tzf "$T/iig-out.tar.gz" | grep -c '\.iig\.sha256$')
	[ "$got" = "$n" ] && ok "iig-gen.sh (偽の iig で $got 個)" || ng "iig-gen.sh の出力が $got 個 (期待 $n)"
else
	ng "iig-gen.sh"; tail -5 "$T/gen.log"
fi

IIG_OUT="$T/out" bash "$HERE/iig-import.sh" "$T/iig-out.tar.gz" >"$T/imp.log" 2>&1 && ok "import ($(tail -1 "$T/imp.log"))" || { ng import; cat "$T/imp.log"; }

# 代わりの iig: 出力を写す / sha256 が違えば断る / 出力が無ければ記録して失敗する
def=$(find "$YX/xnu/iokit/DriverKit" -name IOService.iig)
mkdir -p "$T/w" && cd "$T/w"
if IIG_OUT="$T/out" "$YX/tools/bin/iig" --def "$def" --header IOService.h --impl IOService.iig.cpp -- -x c++ &&
	grep -q "fake header IOService.iig" IOService.h; then ok "代わりの iig が出力を写す"; else ng "代わりの iig が出力を写す"; fi
echo "0000  IOService.iig" >"$T/out/IOService.iig.sha256"
if IIG_OUT="$T/out" "$YX/tools/bin/iig" --def "$def" --header x.h --impl x.cpp -- 2>"$T/e1"; then ng "古い出力を断る"; else
	grep -q "別の" "$T/e1" && ok "sha256 の違う古い出力を断る" || ng "古い出力を断る理由が違う"; fi
before=$(wc -l <"$YX/build/iig-requests.txt")
if IIG_OUT="$T/none" "$YX/tools/bin/iig" --def "$def" --header y.h --impl y.cpp -- 2>/dev/null; then ng "出力が無いのに通る"; else
	[ "$(wc -l <"$YX/build/iig-requests.txt")" = $((before + 1)) ] && ok "出力が無ければ記録して失敗する" || ng "記録されない"; fi
# 試験で足した記録の行を消す
sed -i '$ d' "$YX/build/iig-requests.txt"
echo "PASS $pass、FAIL $fail"
[ "$fail" = 0 ]
