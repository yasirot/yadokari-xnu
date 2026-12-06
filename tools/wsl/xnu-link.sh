#!/bin/bash
# XNU を Mach-O の dylib にリンクする (internal/design/x1-plan.md の出力の形 (エ))。XNU の make のカーネルのリンクは ld64 にしか
# ない引数 (-kernel など) を使うので、make が書き出したオブジェクトの一覧だけを受け取り、ld64.lld で自分でリンクする。
#   tools\wsl.ps1 xnu-link.sh
# 先に xnu-make.sh で全部コンパイルしておく。できるもの:
# - $YX/build/<名前>.dylib (未定義の記号が無いとき)
# - $YX/build/<名前>-undefined.txt: 未定義の記号の一覧 (記号ごとに 1 行、参照しているオブジェクトの数)。arch 層の仕様の候補
set -uo pipefail
YX=${YX:-/root/yx}
LLVM=/usr/lib/llvm-21/bin
# 引数: [オブジェクトの一覧 [名前]]。一覧を与えないときは make の一覧 (全部) を使う。名前は出力の名前 (既定 xnu)
# UNDEF=dynamic_lookup なら、未定義の記号が残っていても dylib を作る (ローダーの側で結び付ける)
XNU_CONFIG=${XNU_CONFIG:-RELEASE}
T=$YX/build/xnu-obj/${XNU_CONFIG}_X86_64
NAME=${2:-xnu}
OUT=$YX/build/$NAME.dylib
LOG=$YX/build/$NAME-link.log
UNDEF_LIST=$YX/build/$NAME-undefined.txt
if [ -n "${1:-}" ]; then
	LIST=$1
else
	[ -s "$T/link.filelist" ] || { echo "オブジェクトの一覧が無い ($T/link.filelist)。先に xnu-make.sh" >&2; exit 1; }
	LIST=$YX/build/xnu-link.filelist
	{ cat "$T/link.filelist"; for o in nonlto.o version.o lastkerneldataconst.o lastkernelconstructor.o; do echo "$T/$o"; done; } >"$LIST"
fi
echo "オブジェクト $(wc -l <"$LIST") 個"
# -no_fixup_chains: macOS 12 からの既定の chained fixups ではなく、古典的な rebase と bind の表 (LC_DYLD_INFO_ONLY) に
# する。ydkd-xnu のローダー (src/ydkd-xnu/kload.c) はこちらだけを読む
# -segprot: 本物のカーネルのリンク (ld64 -kernel) では __HIB は rwx になる (memcpy、bcopy などのコードと、ページの表の
# データが同居する)。dylib にすると既定の rw- になり、memcpy を呼んだ所で落ちる。__KLD (kext の読み込みの起動用の
# コード) も rwx: 起動の終わりに x86 の OSKext::removeKextBootstrap がその場で 0 で埋める
# -alias: カーネルは自分の Mach-O のヘッダを _mh_execute_header で読む。dylib では __mh_dylib_header になる
# LINK_EXTRA: さらに足す引数 (xnu-arch-build.sh が kext の別名を渡す)
"$LLVM/ld64.lld" -arch x86_64 -platform_version macos 26.0 26.0 -dylib -no_fixup_chains -install_name /yadokari/xnu.dylib \
	-segprot __HIB rwx rwx -segprot __KLD rwx rwx \
	-alias __mh_dylib_header __mh_execute_header ${LINK_EXTRA:-} \
	-filelist "$LIST" -o "$OUT" -undefined "${UNDEF:-error}" --error-limit=0 >"$LOG" 2>&1
rc=$?
grep -o -E 'undefined symbol: .*' "$LOG" | sed 's/^undefined symbol: //' | sort | uniq -c | sort -rn >"$UNDEF_LIST"
echo "ld64.lld: 終了コード $rc、未定義の記号 $(wc -l <"$UNDEF_LIST") 個 ($UNDEF_LIST)、ログ $LOG"
grep -E 'error:' "$LOG" | grep -v 'undefined symbol' | sort | uniq -c | sort -rn | head -10
[ $rc = 0 ] && ls -la "$OUT"
exit $rc
