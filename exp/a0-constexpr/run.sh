set -e
cd "$(dirname "$0")"
L=/usr/lib/llvm-21/bin
$L/clang -target x86_64-apple-macos11 -O1 -S -emit-llvm a0.c -o a0.ll
grep -n "ptrtoint" a0.ll
python3 - <<'PY'
import re
s = open("a0.ll").read()
# 大域の初期値の中の「i64 ptrtoint (...)」を add で包む (括弧の対応を数える)
out, i = [], 0
key = "ptrtoint ("
while True:
    j = s.find(key, i)
    if j < 0:
        out.append(s[i:]); break
    line_start = s.rfind("\n", 0, j) + 1
    if not s.startswith("@", line_start):
        out.append(s[i:j + len(key)]); i = j + len(key); continue
    depth, k = 0, j + len("ptrtoint ")
    while True:
        if s[k] == "(": depth += 1
        elif s[k] == ")":
            depth -= 1
            if depth == 0: break
        k += 1
    expr = s[j:k + 1]
    # 直前の型 "i64 " を含めて置き換える
    assert s[j - 4:j] == "i64 ", s[j-10:j]
    out.append(s[i:j - 4] + "i64 add (i64 " + expr + ", i64 -17592186044416)")
    i = k + 1
open("a0x.ll", "w").write("".join(out))
PY
grep -n "add (" a0x.ll
$L/llc -mtriple=x86_64-apple-macos11 -filetype=obj a0x.ll -o a0.o
$L/llvm-objdump -r a0.o | head
$L/ld64.lld -arch x86_64 -platform_version macos 26.0 26.0 -dylib -no_fixup_chains a0.o -o a0.dylib
$L/llvm-objdump --macho --rebase a0.dylib | head
$L/llvm-objdump -s -j __data a0.dylib | head
