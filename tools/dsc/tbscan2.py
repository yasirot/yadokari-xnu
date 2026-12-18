#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# 24 MHz の決め打ちの別の形を探す (tbscan.py の続き): (1) ×125÷3 (movk xN, #0xaaab の ÷3 の定数の近くに mov #125)、
# (2) 浮動小数点の定数 (41.666…, 0.024, 1/24e6, 24e6)。image ごとの数と頭の番地を出す。読んでいる命令は dscxref.py で
#   python -I tools/dsc/tbscan2.py <cache>
import struct, sys, glob, re, bisect
cache = sys.argv[1]
files = [cache] + sorted(glob.glob(cache + '.[0-9][0-9]*'))
f = open(cache, 'rb'); h = f.read(0x200)
off, cnt = struct.unpack_from('<II', h, 0x1c0)
if cnt == 0: off, cnt = struct.unpack_from('<II', h, 0x18)
f.seek(off); data = f.read(cnt * 32); imgs = []
for i in range(cnt):
    a, mt, ino, po, pad = struct.unpack_from('<QQQII', data, i * 32)
    f.seek(po); imgs.append((a, f.read(256).split(b'\0')[0].decode().split('/')[-1]))
imgs.sort(); starts = [a for a, _ in imgs]
def img(va):
    k = bisect.bisect_right(starts, va) - 1; return imgs[k][1] if k >= 0 else '?'
consts = {
    'f64 41.666': [struct.pack('<d', 125 / 3), struct.pack('<d', 41.666666666666664), struct.pack('<d', 41.66666666666667)],
    'f64 0.024': [struct.pack('<d', 0.024), struct.pack('<d', 3 / 125)],
    'f64 1/24e6': [struct.pack('<d', 1 / 24e6)],
    'f64 24e6': [struct.pack('<d', 24e6)],
    'f32 41.666': [struct.pack('<f', 125 / 3)],
    'f32 24e6': [struct.pack('<f', 24e6)],
}
hits = {}
div3 = re.compile(rb'[\x60-\x7f]\x55\x95\xf2')  # movk xN, #0xaaab (hw 0)
for p in files:
    fh = open(p, 'rb'); hh = fh.read(0x200); moff, mcnt = struct.unpack_from('<II', hh, 0x10); fh.seek(moff)
    maps = [struct.unpack_from('<QQQII', fh.read(32)) for _ in range(mcnt)]
    for a, sz, fo, mx, ini in maps:
        fh.seek(fo); buf = fh.read(sz)
        if ini & 4:
            for m in div3.finditer(buf):
                s = m.start()
                if s & 3: continue
                win = buf[max(0, s - 32): s + 32]
                ok = False
                for j in range(0, len(win) - 3, 4):
                    w = struct.unpack_from('<I', win, j)[0]
                    if (w & 0x7fffffe0) == 0x52800fa0 or (w & 0x7fffffe0) == 0x12800f80:  # movz w/x #125 (と movn)
                        ok = True
                    if (w & 0xffc003e0) == 0xd101f400 - 0:  # (使わない)
                        pass
                if ok: hits.setdefault(('×125÷3', img(a + s)), []).append(a + s)
        for name, pats in consts.items():
            for pat in pats:
                st = 0
                while True:
                    k = buf.find(pat, st)
                    if k < 0: break
                    st = k + 1
                    if k % len(pat): continue
                    hits.setdefault((name, img(a + k)), []).append(a + k)
for (name, im), v in sorted(hits.items(), key=lambda x: (x[0][0], -len(x[1]))):
    print('%-12s %3d %s %s' % (name, len(set(v)), im, ' '.join(hex(x) for x in sorted(set(v))[:3])))
