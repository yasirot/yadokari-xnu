# SPDX-License-Identifier: MIT
"""x86_64 の Mach-O の syscall 命令を、全部、先に int3; nop (CC 90。ホストが syscall として扱う形) にしておく。

   python -I tools/ios/term/presys.py 入力 出力

生の syscall のまま走ると、Windows の別のサービスが動いて壊れる。.ipa で入って APFS の上に写された busybox は、ホストの書き換え
(src/ydkd-xnu/hostfs.c) を受けずに走り、起きてすぐ signal 11 で終わった。小さな環境 (sigprobe.ps1) の /ios から読むと、ホストが
書き換えた後の中身が写るので、この誤りは見えない。命令の境は llvm-objdump で決める。
"""
import re
import struct
import subprocess
import sys

src, dst = sys.argv[1:3]
b = bytearray(open(src, "rb").read())
off, base = 32, None
for _ in range(struct.unpack_from("<I", b, 16)[0]):
    cmd, size = struct.unpack_from("<II", b, off)
    if cmd == 0x19 and b[off + 8 : off + 24].rstrip(b"\0") == b"__TEXT":
        va, _, fo = struct.unpack_from("<QQQ", b, off + 24)
        base = va - fo
    off += size
text = subprocess.run(["llvm-objdump", "-d", "--no-show-raw-insn", src], check=True, capture_output=True, text=True).stdout
sites = [int(m[1], 16) - base for m in re.finditer(r"^\s*([0-9a-f]+):\s+syscall\s*$", text, re.M)]
if not sites:
    sys.exit("syscall 命令が見つからない")
for o in sites:
    assert b[o : o + 2] == b"\x0f\x05", hex(o)
    b[o : o + 2] = b"\xcc\x90"
# 逆アセンブルが見落とした口 (mov %rcx,%r10; syscall) が残っていれば、作らない
if b"\x49\x89\xca\x0f\x05" in b:
    sys.exit("書き換えていない syscall が残っている")
open(dst, "wb").write(b)
print(f"syscall {len(sites)} 個を int3; nop にした")
