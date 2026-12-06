#!/bin/sh
# デバッガーの確かめ (todo の dbgstep、dbgbp)。sudo で動かす (デバッグの許可の窓を出さない)
#  1. その場で組んだ小さなプログラム (共有キャッシュの外) の関数のブレークポイント
#  2. /bin/ls の 1 命令ずつ (si) と malloc (共有キャッシュの中) のブレークポイント
o=/Volumes/AP/out/lldb.txt
d=$(xcode-select -p 2>/dev/null)
if [ ! -x "$d/usr/bin/lldb" ]; then
	for x in /Applications/Xcode*.app /Users/*/Applications/Xcode*.app /Users/*/Downloads/Xcode*.app /Users/*/Desktop/Xcode*.app; do
		[ -x "$x/Contents/Developer/usr/bin/lldb" ] && { d="$x/Contents/Developer"; break; }
	done
fi
echo "DEVELOPER_DIR: $d" > "$o"
cat > /tmp/ydkbp.c <<'EOF'
#include <stdio.h>
int ydk_target(int x) { return x * 2 + 1; }
int main(void) { int s = 0; for (int i = 0; i < 3; i++) s += ydk_target(i); printf("sum %d\n", s); return 0; }
EOF
DEVELOPER_DIR="$d" xcrun clang -g -O0 -o /tmp/ydkbp /tmp/ydkbp.c >> "$o" 2>&1
echo "=== 1. ydkbp (共有キャッシュの外)" >> "$o"
DEVELOPER_DIR="$d" "$d/usr/bin/lldb" --batch -o 'breakpoint set -n ydk_target' -o 'run' -o 'bt 2' -o 'continue' -o 'continue' -o 'continue' /tmp/ydkbp >> "$o" 2>&1
echo "lldb の終了コード $?" >> "$o"
echo "=== 2. /bin/ls (si と malloc)" >> "$o"
DEVELOPER_DIR="$d" "$d/usr/bin/lldb" --batch -s /Volumes/AP/lldb-cmds.txt /bin/ls >> "$o" 2>&1
echo "lldb の終了コード $?" >> "$o"