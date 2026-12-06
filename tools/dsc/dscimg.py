#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# 共有キャッシュの番地 (slide を引いたもの) がどの image かを出す: dscimg.py <cache> <番地(16進)>
import struct, sys
p = sys.argv[1]; target = int(sys.argv[2], 16)
f = open(p, 'rb'); h = f.read(0x200)
off, cnt = struct.unpack_from('<II', h, 0x1c0)
if cnt == 0:
    off, cnt = struct.unpack_from('<II', h, 0x18)
f.seek(off); data = f.read(cnt * 32)
best = None
for i in range(cnt):
    addr, mt, ino, po, pad = struct.unpack_from('<QQQII', data, i * 32)
    if addr <= target and (best is None or addr > best[0]):
        best = (addr, po)
f.seek(best[1]); name = f.read(256).split(b'\0')[0].decode()
print(hex(best[0]), name, 'off', hex(target - best[0]))
