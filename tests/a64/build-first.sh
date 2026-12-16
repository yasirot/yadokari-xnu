#!/bin/bash
# arm64 のプロセスの試験のバイナリを作る (MSYS2 の bash で)。出力は build/a64/bin。どれも dyld を使わない静的なもの
set -eu
cd "$(dirname "$0")/../.."
B=build/a64/bin; mkdir -p $B
for n in first second; do
	clang -target arm64-apple-macos11 -O1 -ffreestanding -fno-stack-protector -fno-builtin -Wall -Wno-misleading-indentation -c tests/a64/$n.c -o build/a64/$n.o
	ld64.lld -arch arm64 -platform_version macos 11.0 11.0 -e _start -headerpad 0x800 build/a64/$n.o -o build/a64/$n.lld 2>build/a64/$n.ldlog || { cat build/a64/$n.ldlog; exit 1; }
	python -I tools/mkstatic.py build/a64/$n.lld $B/a64$n
done
cp $B/a64first $B/a64other # 許していない名前の試験に
ls -l $B