#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# 共有キャッシュの image の中の記号を名前の一部で探して一覧し、いちばん小さい番地から n バイトを書き出す (llvm-mc --disassemble で読むため)
#   python -I tools/dsc/dscfn.py <cache> <image の道の末尾> <記号の一部> <出力> [バイト数 (10 進)]
import struct, sys, glob
cache, imgname, symname, out = sys.argv[1:5]; n = int(sys.argv[5]) if len(sys.argv) > 5 else 0x600
files = [cache] + sorted(glob.glob(cache + '.[0-9][0-9]*'))
maps = []
for p in files:
    f = open(p, 'rb'); h = f.read(0x200); moff, mcnt = struct.unpack_from('<II', h, 0x10); f.seek(moff)
    for i in range(mcnt):
        a, sz, fo, mx, ini = struct.unpack_from('<QQQII', f.read(32)); maps.append((a, sz, fo, p))
def rd(addr, k):
    for a, sz, fo, p in maps:
        if a <= addr < a + sz:
            f = open(p, 'rb'); f.seek(fo + addr - a); return f.read(k)
    raise SystemExit('no map %x' % addr)
f = open(cache, 'rb'); h = f.read(0x200)
off, cnt = struct.unpack_from('<II', h, 0x1c0)
if cnt == 0: off, cnt = struct.unpack_from('<II', h, 0x18)
f.seek(off); data = f.read(cnt * 32); img = None
for i in range(cnt):
    a, mt, ino, po, pad = struct.unpack_from('<QQQII', data, i * 32)
    f.seek(po); path = f.read(256).split(b'\0')[0].decode()
    if path.endswith(imgname): img = a; print('image', path, hex(a)); break
if img is None: raise SystemExit('no image')
hdr = rd(img, 0x8000); ncmds = struct.unpack_from('<I', hdr, 16)[0]; o = 32; segs = {}; symtab = None
for i in range(ncmds):
    cmd, sz = struct.unpack_from('<II', hdr, o)
    if cmd == 0x19:
        name = hdr[o+8:o+24].split(b'\0')[0]; vm, vs, fo, fs = struct.unpack_from('<QQQQ', hdr, o+24); segs[name] = (vm, fo)
    if cmd == 0x2: symtab = struct.unpack_from('<IIII', hdr, o+8)
    o += sz
le_vm, le_fo = segs[b'__LINKEDIT']; symoff, nsyms, stroff, strsize = symtab
syms = rd(le_vm + symoff - le_fo, nsyms * 16); strs = rd(le_vm + stroff - le_fo, strsize)
hits = []
for i in range(nsyms):
    sx, ty, sect, desc, val = struct.unpack_from('<IBBHQ', syms, i * 16)
    nm = strs[sx:strs.index(b'\0', sx)].decode(errors='replace')
    if symname in nm and val: hits.append((val, nm))
for v, nm in sorted(set(hits)): print(hex(v), nm)
if hits:
    v = sorted(set(hits))[0][0]
    open(out, 'wb').write(rd(v, n)); print('wrote', out, 'from', hex(v))
