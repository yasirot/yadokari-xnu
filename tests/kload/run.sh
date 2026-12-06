#!/bin/bash
# kload (ydkd-xnu の XNU の dylib のローダー) の試験。tools/build.sh test-kload から動かす (PATH に MSYS2 の clang、
# ld64.lld、x86_64-w64-mingw32-gcc が要る)。試験用の dylib は Darwin 向けの clang と ld64.lld で作る。
set -u
cd "$(dirname "$0")/../.."
B=build/kload
mkdir -p "$B"
CC=x86_64-w64-mingw32-gcc
pass=0
fail=0
check() {
	local name=$1
	shift
	if out=$("$@" 2>&1); then
		pass=$((pass + 1))
		echo "PASS $name: $out"
	else
		fail=$((fail + 1))
		echo "FAIL $name: $out"
	fi
}
clang -target x86_64-apple-darwin -O1 -mkernel -c tests/kload/toy.c -o "$B/toy.o" || exit 1
LD="ld64.lld -arch x86_64 -platform_version macos 26.0 26.0 -dylib -undefined dynamic_lookup"
$LD -no_fixup_chains "$B/toy.o" -o "$B/toy.dylib" || exit 1
$LD "$B/toy.o" -o "$B/toy-chained.dylib" || exit 1
ld64.lld -arch x86_64 -platform_version macos 26.0 26.0 -undefined dynamic_lookup -e _toy_hooks "$B/toy.o" \
	-o "$B/toy-exe" 2>/dev/null || exit 1
$CC -D__USE_MINGW_ANSI_STDIO=1 -O2 -g -Wall -Wextra -o "$B/kload-test.exe" tests/kload/kload-test.c src/ydkd-xnu/kload.c || exit 1

check 読み込んで呼ぶ "$B/kload-test.exe" ok "$B/toy.dylib"
check 足りない記号 "$B/kload-test.exe" nocounter "$B/toy.dylib"
check chained-fixups "$B/kload-test.exe" fail "$B/toy-chained.dylib" chained
check dylibでない "$B/kload-test.exe" fail "$B/toy-exe" notdylib
check 壊れたファイル "$B/kload-test.exe" fail tests/kload/toy.c notdylib
check 無いファイル "$B/kload-test.exe" fail "$B/no-such.dylib" nofile
echo "PASS $pass、FAIL $fail"
[ "$fail" = 0 ]
