#!/bin/bash
# X0 の試験: 偽のカーネルで、x86_64 の静的な Mach-O を動かす。正常な系とエラーの系の両方。
#   bash tools/build.sh test   (PATH に clang、ld64.lld、python、timeout が要る。tools/build.sh が整える)
# 試験のバイナリは clang と ld64.lld で作り、tools/mkstatic.py で LC_UNIXTHREAD の静的なバイナリに直す。
set -u
cd "$(dirname "$0")/../.."
B=build/x0
X=build/ydkxrun.exe
mkdir -p "$B"
pass=0
fail=0

build() {
	clang -target x86_64-apple-macos11 -c "tests/x0/$1.s" -o "$B/$1.o" &&
		ld64.lld -arch x86_64 -platform_version macos 11.0 11.0 -e _start -headerpad 0x400 \
			"$B/$1.o" -o "$B/$1.lld" 2>"$B/$1.ldlog" &&
		python -I tools/mkstatic.py "$B/$1.lld" "$B/$1"
}

# check 名前 期待する終了コード 期待する標準出力 標準エラーに含まれるべき文字列 (空なら見ない) -- コマンド...
check() {
	local name=$1 want_rc=$2 want_out=$3 want_err=$4
	shift 5
	local out rc
	out=$(timeout 10 "$@" 2>"$B/$name.err")
	rc=$?
	if [ "$rc" = "$want_rc" ] && [ "$out" = "$want_out" ] &&
		{ [ -z "$want_err" ] || grep -qF -- "$want_err" "$B/$name.err"; }; then
		pass=$((pass + 1))
		echo "PASS $name"
	else
		fail=$((fail + 1))
		echo "FAIL $name: 終了コード $rc (期待 $want_rc)、出力 [$out] (期待 [$want_out])、標準エラーに [$want_err]"
		sed 's/^/    /' "$B/$name.err"
	fi
}

for t in hello abi argv exit42 segv badclass mach99 machfff diag; do
	build $t || { echo "ビルドに失敗: $t"; exit 1; }
done

# 正常な系
check hello 0 "hello from darwin" "" -- $X "$B/hello"
check abi 0 "ok" "" -- $X "$B/abi"
check argv 0 "arg-one" "" -- $X "$B/argv" arg-one
check exit42 42 "" "" -- $X "$B/exit42"
check verbose 0 "hello from darwin" "syscall 2 個を書き換えた" -- $X -v "$B/hello"
check kernel-env 0 "hello from darwin" "" -- env YDKX_KERNEL=fake $X "$B/hello"

# fat: x86_64 の部分を選ぶ
python -I tests/x0/mkfat.py "$B/hello.fat" "$B/hello"
python -I tests/x0/mkfat.py "$B/arm64only.fat" -
check fat 0 "hello from darwin" "" -- $X "$B/hello.fat"

# LC_MAIN (ld64.lld の出力そのまま): 既定では断り、--allow-lc-main なら dyld なしで動かす
check lcmain-refused 126 "" "LC_MAIN" -- $X "$B/hello.lld"
check lcmain-allowed 0 "hello from darwin" "" -- $X --allow-lc-main "$B/hello.lld"

# ゲストの異常
check segv 139 "" "シグナル 11" -- $X "$B/segv"
check badclass 140 "" "シグナル 12" -- $X "$B/badclass"

check mach99 140 "" "シグナル 12" -- $X "$B/mach99"
check machfff 140 "" "シグナル 12" -- $X "$B/machfff"
check diag 140 "" "シグナル 12" -- $X "$B/diag"

# 番地: main が予約した窓 (0x100000000 から 4GB) の外にも置ける。Windows が使っている番地 (KUSER_SHARED_DATA) には置けない
# ld64.lld は -image_base を実装していない (警告だけ)。__TEXT は __PAGEZERO のすぐ後ろに置かれるので、-pagezero_size で決める
link_at() {
	ld64.lld -arch x86_64 -platform_version macos 11.0 11.0 -e _start -headerpad 0x400 -pagezero_size "$2" 		"$B/hello.o" -o "$B/$1.lld" 2>"$B/$1.ldlog" && python -I tools/mkstatic.py "$B/$1.lld" "$B/$1"
}
link_at hello-high 0x300000000 || { echo "ビルドに失敗: hello-high"; exit 1; }
link_at hello-kuser 0x7ffe0000 || { echo "ビルドに失敗: hello-kuser"; exit 1; }
check outside-window 0 "hello from darwin" "" -- $X "$B/hello-high"
check reserve-fails 126 "" "予約できない" -- $X "$B/hello-kuser"

# 読み込めないもの
head -c 100 "$B/hello" >"$B/trunc"
check truncated 126 "" "ロードコマンド" -- $X "$B/trunc"
check not-macho 126 "" "64 ビットの Mach-O ではない" -- $X "$X"
check missing 127 "" "開けない" -- $X "$B/no-such-file"
check fat-arm64only 126 "" "x86_64 の部分が無い" -- $X "$B/arm64only.fat"

# カーネルの選択 (機能フラグ)
check kernel-xnu 2 "" "まだ無い" -- $X --kernel=xnu "$B/hello"
check kernel-bogus 2 "" "カーネル \"bogus\" は無い" -- env YDKX_KERNEL=bogus $X "$B/hello"
check kernel-flag-wins 0 "hello from darwin" "" -- env YDKX_KERNEL=bogus $X --kernel=fake "$B/hello"
check usage 2 "" "使い方" -- $X

echo "PASS $pass、FAIL $fail"
[ "$fail" = 0 ]
