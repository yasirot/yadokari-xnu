#!/usr/bin/env python3
# 1 つの Mach-O (x86_64 の thin) の命令のセクションの一覧を、exp/e10-gs-scan/gscount.c の index の形で書く。1 行目は
# ファイルの名前、続く行は: ファイルの番号 (0) ファイルの中の位置 大きさ 番地 image の番号 (0)。
#   python3 -I dyldindex.py mac_data/usr/lib/dyld > dyld-index.txt
import struct, sys

f = sys.argv[1]
d = open(f, "rb").read()
magic, cpu, sub, ft, ncmds, sz, fl, _ = struct.unpack_from("<IiiIIIII", d, 0)
if magic != 0xFEEDFACF or cpu != 0x01000007:
    sys.exit("x86_64 の thin な Mach-O でない: " + f)
print(f)
o = 32
for _ in range(ncmds):
    cmd, csz = struct.unpack_from("<II", d, o)
    if cmd == 0x19:  # LC_SEGMENT_64
        nsects = struct.unpack_from("<I", d, o + 64)[0]
        for k in range(nsects):
            s = o + 72 + 80 * k
            addr, size, off, align, reloff, nreloc, flags = struct.unpack_from("<QQIIIII", d, s + 32)
            if flags & 0x80000400:  # S_ATTR_PURE_INSTRUCTIONS / S_ATTR_SOME_INSTRUCTIONS
                print(0, off, size, addr, 0)
    o += csz
