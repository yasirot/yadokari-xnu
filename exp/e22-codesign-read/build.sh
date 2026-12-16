#!/bin/bash
# e22 を SDK なしで作る (tools/perf/ubench/build-jointest.sh と同じ形)。MSYS2 の bash で。出力は build/e22
set -eu
D=$(cd "$(dirname "$0")" && pwd)
O=build/e22
mkdir -p $O/bin $O/patch
for n in hello e22; do
	clang -target x86_64-apple-macos15 -O1 -fno-builtin -fno-stack-protector -Wall -c "$D/$n.c" -o "$O/$n.o"
	ld64.lld -arch x86_64 -platform_version macos 15.0 15.0 -adhoc_codesign -e _main "$O/$n.o" -o "$O/$n" "$D/libSystem-e22.tbd" -syslibroot /nonexistent
done
cp $O/e22 $O/bin/e22
cp $O/hello $O/patch/hello
python -I -c "import sys; open(sys.argv[2],'wb').write(bytes(x^0x5a for x in open(sys.argv[1],'rb').read()))" $O/hello $O/bin/hello.x5a
ls -l $O/hello $O/bin
