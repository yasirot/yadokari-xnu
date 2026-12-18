#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# arm64e の共有キャッシュの image の __text から、指定の番地を ADRP + ADD / LDR (x, d, s, q) で参照する命令を探し、手前の記号を出す
#   python -I tools/dsc/dscxref.py <cache> <image の道の末尾> <番地(16進)>...
import struct, sys, glob, bisect
cache, imgname = sys.argv[1], sys.argv[2]; targets = set(int(x, 16) for x in sys.argv[3:])
files = [cache] + sorted(glob.glob(cache + '.[0-9][0-9]*'))
maps = []
for p in files:
    fh = open(p, 'rb'); hh = fh.read(0x200); moff, mcnt = struct.unpack_from('<II', hh, 0x10); fh.seek(moff)
    for _ in range(mcnt):
        a, sz, fo, mx, ini = struct.unpack_from('<QQQII', fh.read(32)); maps.append((a, sz, fo, p))
def rd(addr, k):
    for a, sz, fo, p in maps:
        if a <= addr < a + sz:
            f = open(p, 'rb'); f.seek(fo + addr - a); return f.read(k)
f = open(cache, 'rb'); h = f.read(0x200)
off, cnt = struct.unpack_from('<II', h, 0x1c0)
if cnt == 0: off, cnt = struct.unpack_from('<II', h, 0x18)
f.seek(off); data = f.read(cnt * 32); img = None
for i in range(cnt):
    a, mt, ino, po, pad = struct.unpack_from('<QQQII', data, i * 32)
    f.seek(po); path = f.read(256).split(b'\0')[0].decode()
    if path.endswith(imgname): img = a; break
hdr = rd(img, 0x8000); ncmds = struct.unpack_from('<I', hdr, 16)[0]; o = 32; segs = {}; st = None; text = None
for i in range(ncmds):
    cmd, sz = struct.unpack_from('<II', hdr, o)
    if cmd == 0x19:
        name = hdr[o+8:o+24].split(b'\0')[0]; vm, vs, fo, fs = struct.unpack_from('<QQQQ', hdr, o+24); segs[name] = (vm, fo, vs)
        nsect = struct.unpack_from('<I', hdr, o + 64)[0]
        for j in range(nsect):
            s = o + 72 + j * 80
            if hdr[s:s+16].rstrip(b'\0') == b'__text': text = struct.unpack_from('<QQ', hdr, s + 32)
    if cmd == 0x2: st = struct.unpack_from('<IIII', hdr, o+8)
    o += sz
le_vm, le_fo, _ = segs[b'__LINKEDIT']; symoff, nsyms, stroff, strsize = st
sy = rd(le_vm + symoff - le_fo, nsyms * 16); ss = rd(le_vm + stroff - le_fo, strsize); sl = []
for i in range(nsyms):
    sx, ty, sect, desc, val = struct.unpack_from('<IBBHQ', sy, i * 16)
    if ty & 0x0e == 0x0e and val and sx < len(ss): sl.append((val, ss[sx:ss.find(b'\0', sx)].decode(errors='replace')))
sl.sort()
ta, tsz = text; code = rd(ta, tsz); regs = {}
for i in range(0, tsz, 4):
    ins = struct.unpack_from('<I', code, i)[0]; pc = ta + i
    if ins & 0x9f000000 == 0x90000000:
        rdn = ins & 31; imm = ((((ins >> 5) & 0x7ffff) << 2) | ((ins >> 29) & 3)) << 12
        if imm & (1 << 32): imm -= 1 << 33
        regs[rdn] = ((pc & ~0xfff) + imm, pc); continue
    rn = (ins >> 5) & 31
    if rn not in regs or pc - regs[rn][1] > 64: continue
    base = regs[rn][0]; v = None
    if ins & 0xff800000 == 0x91000000: v = base + (((ins >> 10) & 0xfff) << (12 if (ins >> 22) & 1 else 0))
    elif ins & 0xffc00000 == 0xfd400000: v = base + ((ins >> 10) & 0xfff) * 8   # ldr d
    elif ins & 0xffc00000 == 0xf9400000: v = base + ((ins >> 10) & 0xfff) * 8   # ldr x
    elif ins & 0xffc00000 == 0xbd400000: v = base + ((ins >> 10) & 0xfff) * 4   # ldr s
    elif ins & 0xffc00000 == 0x3dc00000: v = base + ((ins >> 10) & 0xfff) * 16  # ldr q
    if v is not None and any(t <= v < t + 8 for t in targets):
        j = bisect.bisect_right(sl, (pc, '￿')) - 1
        print('%#x %s+%#x -> %#x' % (pc, sl[j][1] if j >= 0 else '?', pc - sl[j][0] if j >= 0 else 0, v))
