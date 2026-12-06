#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# 共有キャッシュの文字列を読む: rdstr.py <cache> <slide(16進)> <番地(16進)>... (ログの shared cache slide)
import struct, sys, glob, os
base = sys.argv[1]; slide = int(sys.argv[2], 16)
files = [base] + sorted(glob.glob(base + '.[0-9][0-9]'))
for a in sys.argv[3:]:
    t = int(a, 16) - slide
    for p in files:
        f = open(p, 'rb'); h = f.read(0x200)
        moff, mcnt = struct.unpack_from('<II', h, 0x10)
        f.seek(moff); found = False
        for i in range(mcnt):
            ad, sz, fo, mx, ini = struct.unpack_from('<QQQII', f.read(32))
            if ad <= t < ad + sz:
                f.seek(fo + t - ad); s = f.read(64).split(b'\0')[0]
                print(a, os.path.basename(p), s); found = True; break
        if found: break
