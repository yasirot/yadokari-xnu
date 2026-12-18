#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# 共有キャッシュの image の記号 (外に見えるもの) で番地を引く: dscsym.py <cache> <image の番地(16進)> <番地(16進、slide を引いたもの)>...
import struct, sys, glob
cache = sys.argv[1]; img = int(sys.argv[2], 16); targets = [int(x, 16) for x in sys.argv[3:]]
files = [cache] + sorted(glob.glob(cache + '.[0-9][0-9]*'))  # .04.dyldlinkedit なども (記号の表はそこにある)
maps = []
for p in files:
    f = open(p, 'rb'); h = f.read(0x200); moff, mcnt = struct.unpack_from('<II', h, 0x10); f.seek(moff)
    for i in range(mcnt):
        a, sz, fo, mx, ini = struct.unpack_from('<QQQII', f.read(32)); maps.append((a, sz, fo, p))
def rd(addr, n):
    for a, sz, fo, p in maps:
        if a <= addr < a + sz:
            f = open(p, 'rb'); f.seek(fo + addr - a); return f.read(n)
    return None
hdr = rd(img, 0x8000)
ncmds = struct.unpack_from('<I', hdr, 16)[0]; off = 32
segs = {}; symtab = None
for i in range(ncmds):
    cmd, sz = struct.unpack_from('<II', hdr, off)
    if cmd == 0x19:
        name = hdr[off+8:off+24].split(b'\0')[0]; vm, vs, fo, fs = struct.unpack_from('<QQQQ', hdr, off+24); segs[name] = (vm, fo)
    if cmd == 0x2:
        symtab = struct.unpack_from('<IIII', hdr, off+8)
    off += sz
le_vm, le_fo = segs[b'__LINKEDIT']
symoff, nsyms, stroff, strsize = symtab
syms = rd(le_vm + symoff - le_fo, nsyms * 16); strs = rd(le_vm + stroff - le_fo, strsize)
lst = []
for i in range(nsyms):
    sx, ty, sect, desc, val = struct.unpack_from('<IBBHQ', syms, i * 16)
    if ty & 0x0e == 0x0e and val:
        lst.append((val, strs[sx:strs.index(b'\0', sx)].decode()))
lst.sort()
print('symbols', len(lst))
import bisect
for t in targets:
    k = bisect.bisect_right(lst, (t, '\uffff')) - 1
    print(hex(t), lst[k][1] if k >= 0 else '?', '+', hex(t - lst[k][0]) if k >= 0 else '')
