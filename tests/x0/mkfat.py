#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""試験用の fat (universal) のファイルを作る。

mkfat.py 出力 x86_64の中身|- [arm64]
  2 つ目の引数が - なら x86_64 の部分を入れない。arm64 の部分は中身の無いダミー (読まれないことを確かめる)。
"""
import struct
import sys

CPU_X86_64 = 0x01000007
CPU_ARM64 = 0x0100000C
ALIGN = 14  # 16KB

out, x86 = sys.argv[1], sys.argv[2]
slices = [(CPU_ARM64, 0, b"\0" * 64)]
if x86 != "-":
    slices.append((CPU_X86_64, 3, open(x86, "rb").read()))
hdr = struct.pack(">II", 0xCAFEBABE, len(slices))
off = 1 << ALIGN
body = b""
ents = b""
for cpu, sub, data in slices:
    ents += struct.pack(">iiIII", cpu, sub, off + len(body), len(data), ALIGN)
    body += data
    body += b"\0" * (-len(body) % (1 << ALIGN))
blob = hdr + ents
blob += b"\0" * (off - len(blob)) + body
open(out, "wb").write(blob)
