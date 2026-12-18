#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# arm64e の共有キャッシュの実行できる所から、mach の時刻を Apple Silicon の 24 MHz (timebase 125/3) と決め打ちしていそうな所
# (÷125 の掛け算の定数 movk xN, #0x624, lsl #48 と、24,000,000 の movk wN, #0x16e, lsl #16) を探し、見つかった所ごとに image、手前の記号、
# 前後の機械語 (llvm-mc) を出す。movk #0x624 は PAC の区別子でも出るので、手前に mov #0xbe77 (÷125) / mov #0x3600 (24e6) があるものが本物
#   python -I tools/dsc/tbscan.py <cache> <出力> [image の名前の一部]...  (環境変数 LLVM_MC で llvm-mc の場所。既定は MSYS2 の clang64)
import struct, sys, glob, re, bisect, subprocess, os
cache, out = sys.argv[1], sys.argv[2]; only = sys.argv[3:]
MC = os.environ.get('LLVM_MC', r'G:\MSYS2\clang64\bin\llvm-mc.exe')
files = [cache] + sorted(glob.glob(cache + '.[0-9][0-9]*'))
maps = []
for p in files:
    fh = open(p, 'rb'); hh = fh.read(0x200); moff, mcnt = struct.unpack_from('<II', hh, 0x10); fh.seek(moff)
    for _ in range(mcnt):
        a, sz, fo, mx, ini = struct.unpack_from('<QQQII', fh.read(32)); maps.append((a, sz, fo, ini, p))
def rd(addr, k):
    for a, sz, fo, ini, p in maps:
        if a <= addr < a + sz:
            f = open(p, 'rb'); f.seek(fo + addr - a); return f.read(k)
    return None
f = open(cache, 'rb'); h = f.read(0x200)
off, cnt = struct.unpack_from('<II', h, 0x1c0)
if cnt == 0: off, cnt = struct.unpack_from('<II', h, 0x18)
f.seek(off); data = f.read(cnt * 32); imgs = []
for i in range(cnt):
    a, mt, ino, po, pad = struct.unpack_from('<QQQII', data, i * 32)
    f.seek(po); imgs.append((a, f.read(256).split(b'\0')[0].decode()))
imgs.sort(); starts = [a for a, _ in imgs]
symcache = {}
def syms(img):
    if img in symcache: return symcache[img]
    hdr = rd(img, 0x8000); ncmds = struct.unpack_from('<I', hdr, 16)[0]; o = 32; segs = {}; st = None
    for i in range(ncmds):
        cmd, sz = struct.unpack_from('<II', hdr, o)
        if cmd == 0x19:
            name = hdr[o+8:o+24].split(b'\0')[0]; vm, vs, fo, fs = struct.unpack_from('<QQQQ', hdr, o+24); segs[name] = (vm, fo)
        if cmd == 0x2: st = struct.unpack_from('<IIII', hdr, o+8)
        o += sz
    lst = []
    if st and b'__LINKEDIT' in segs:
        le_vm, le_fo = segs[b'__LINKEDIT']; symoff, nsyms, stroff, strsize = st
        sy = rd(le_vm + symoff - le_fo, nsyms * 16); ss = rd(le_vm + stroff - le_fo, strsize)
        for i in range(nsyms):
            sx, ty, sect, desc, val = struct.unpack_from('<IBBHQ', sy, i * 16)
            if ty & 0x0e == 0x0e and val and sx < len(ss):
                e = ss.find(b'\0', sx); lst.append((val, ss[sx:e].decode(errors='replace')))
    lst.sort(); symcache[img] = lst; return lst
pats = {'div125': re.compile(rb'[\x80-\x9f]\xc4\xe0\xf2'), '24MHz': re.compile(rb'[\xc0-\xdf]\x2d\xa0\x72')}
hits = []
for a, sz, fo, ini, p in maps:
    if not (ini & 4): continue
    fh = open(p, 'rb'); fh.seek(fo); buf = fh.read(sz)
    for name, rx in pats.items():
        for m in rx.finditer(buf):
            if m.start() & 3: continue
            hits.append((a + m.start(), name))
o = open(out, 'w', encoding='utf-8')
tmp = os.path.join(os.path.dirname(out), 'hit.txt')
for va, name in sorted(hits):
    k = bisect.bisect_right(starts, va) - 1; img, path = imgs[k]
    if only and not any(s in path for s in only): continue
    sl = syms(img); j = bisect.bisect_right(sl, (va, '\uffff')) - 1
    sym = '%s+%#x' % (sl[j][1], va - sl[j][0]) if j >= 0 else '?'
    lo = va - 4 * 28; b = rd(lo, 4 * 44)
    with open(tmp, 'w') as t:
        for i in range(0, len(b), 4): t.write('0x%02x 0x%02x 0x%02x 0x%02x\n' % tuple(b[i:i+4]))
    r = subprocess.run([MC, '--disassemble', '-triple=arm64e-apple-macos', tmp], capture_output=True, text=True)
    lines = [l.strip() for l in r.stdout.splitlines() if l.startswith('\t') and not l.strip().startswith('.')]
    o.write('==== %s %#x %s %s\n' % (name, va, path.split('/')[-1], sym))
    for i, l in enumerate(lines):
        a = lo + 4 * i
        o.write('%s%x %s\n' % ('>' if a == va else ' ', a, l))
o.close(); print('hits', len(hits))
