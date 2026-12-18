#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# x86_64 の共有キャッシュの影 (download\work\shadow\dsc-<UUID>.ydkshadow。キャッシュの頭、image の一覧、記号の表も入っている) を共有キャッシュとして読み、image の記号を名前の一部で探して一覧し、
# いちばん小さい番地の関数を x86_64 で逆アセンブルする: shadfn.py <影> <image の道の末尾> <記号の一部> [バイト数]
import struct, sys, subprocess, os
p, imgname, symname = sys.argv[1:4]; nbytes = int(sys.argv[4]) if len(sys.argv) > 4 else 256
f = open(p, 'rb'); h = f.read(0x10000); nmaps = struct.unpack_from('<I', h, 12)[0]
maps = [struct.unpack_from('<QQQQII', h, 56 + i * 40) for i in range(nmaps)]
def rd(addr, n):
    for a, sz, fo, co, fi, pr in maps:
        if a <= addr < a + sz: f.seek(fo + addr - a); return f.read(n)
    raise SystemExit('影に無い番地 %#x' % addr)
base = maps[0][0]
ch = rd(base, 0x200)
off, cnt = struct.unpack_from('<II', ch, 0x1c0)
if cnt == 0: off, cnt = struct.unpack_from('<II', ch, 0x18)
data = rd(base + off, cnt * 32); img = None
for i in range(cnt):
    a, mt, ino, po, pad = struct.unpack_from('<QQQII', data, i * 32)
    if rd(base + po, 256).split(b'\0')[0].decode().endswith(imgname): img = a; break
if img is None: raise SystemExit('image が無い')
hdr = rd(img, 0x8000); ncmds = struct.unpack_from('<I', hdr, 16)[0]; o = 32; segs = {}; st = None
for i in range(ncmds):
    cmd, sz = struct.unpack_from('<II', hdr, o)
    if cmd == 0x19:
        name = hdr[o+8:o+24].split(b'\0')[0]; vm, vs, fo, fsz = struct.unpack_from('<QQQQ', hdr, o+24); segs[name] = (vm, fo)
    if cmd == 0x2: st = struct.unpack_from('<IIII', hdr, o+8)
    o += sz
le_vm, le_fo = segs[b'__LINKEDIT']; symoff, nsyms, stroff, strsize = st
sy = rd(le_vm + symoff - le_fo, nsyms * 16); ss = rd(le_vm + stroff - le_fo, strsize); hits = []
for i in range(nsyms):
    sx, ty, sect, desc, val = struct.unpack_from('<IBBHQ', sy, i * 16)
    if ty & 0x0e == 0x0e and val and sx < len(ss):
        nm = ss[sx:ss.find(b'\0', sx)].decode(errors='replace')
        if symname in nm: hits.append((val, nm))
for v, nm in sorted(set(hits)): print(hex(v), nm)
if hits and nbytes:
    v = sorted(set(hits))[0][0]; b = rd(v, nbytes)
    tmp = os.path.join(os.path.dirname(os.path.abspath(__file__)), 'shadfn.txt')
    open(tmp, 'w').write(' '.join('0x%02x' % x for x in b) + '\n')
    r = subprocess.run([r'G:\MSYS2\clang64\bin\llvm-mc.exe', '--disassemble', '-triple=x86_64-apple-macos', '--output-asm-variant=1', '--show-encoding', tmp], capture_output=True, text=True)
    at = v
    for l in r.stdout.splitlines():
        if not l.startswith('\t') or l.strip().startswith('.'): continue
        enc = l.split('encoding: [')[-1].rstrip(']') if 'encoding:' in l else ''
        n = len(enc.split(',')) if enc else 0
        print('%x %s' % (at, l.split('#')[0].strip())); at += n

