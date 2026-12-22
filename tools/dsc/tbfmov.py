#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# 24 MHz の定数 (double の 24e6、1/24e6、125/3、0.024) を、定数の置き場ではなく命令 (movz / movk → fmov) で組み立てている所を探す
# (tbscan2.py は置き場の定数だけを見る。12-22 の 7)。最上位の movk と、近くの同じレジスタのもう 1 つの半端な即値の両方が合うものだけ出す
#   python -I tools/dsc/tbfmov.py <cache>      出力: 番地 (最初の命令) 定数 命令の数 image
import struct, sys, glob, bisect
c = sys.argv[1]
f = open(c, 'rb'); h = f.read(0x200); io, ic = struct.unpack_from('<II', h, 0x1c0)
if ic == 0: io, ic = struct.unpack_from('<II', h, 0x18)
f.seek(io); d = f.read(ic * 32); I = []
for i in range(ic):
    a, _, _, po, _ = struct.unpack_from('<QQQII', d, i * 32); f.seek(po); I.append((a, f.read(300).split(b'\0')[0].decode()))
I.sort(); K = [x[0] for x in I]
C = []
for n, x in (('24e6', 24e6), ('1/24e6', 1 / 24e6), ('125/3', 125 / 3), ('0.024', 0.024), ('125/3e9', 125 / 3 * 1e-9)):
    q = struct.unpack('<Q', struct.pack('<d', x))[0]; C.append((n, [q >> 16 * k & 0xffff for k in range(4)]))
out = set()
for p in [c] + sorted(glob.glob(c + '.[0-9][0-9]*')):
    f = open(p, 'rb'); h = f.read(0x200); mo, mc = struct.unpack_from('<II', h, 0x10); f.seek(mo)
    for a, sz, fo, mx, ini in [struct.unpack('<QQQII', f.read(32)) for _ in range(mc)]:
        if not ini & 4: continue
        f.seek(fo); b = f.read(sz)
        for n, H in C:
            top = 0xF2E00000 | H[3] << 5; pat = struct.pack('<I', top)[1:]; k = b.find(pat)  # 下の 1 バイトはレジスタを含むので、上の 3 バイトで探す
            while k >= 0:
                k -= 1
                if k >= 0 and k & 3 == 0:
                    x = struct.unpack_from('<I', b, k)[0]; r = x & 31
                    if x & ~31 & 0xffffffff == top:
                        j0 = max(0, k - 32); w = struct.unpack_from('<%dI' % ((k - j0) // 4 + 1), b, j0); got = {}
                        for j, y in enumerate(w):
                            if y & 31 == r and y & 0x9F800000 == 0x92800000: got[y >> 21 & 3] = (y >> 5 & 0xffff, a + j0 + 4 * j)
                        need = [q for q in range(3) if H[q]]
                        if all(q in got and got[q][0] == H[q] for q in need): out.add((min(got[q][1] for q in need + [3]), n, len(need) + 1))
                k = b.find(pat, k + 2)
for a, n, m in sorted(out): print('%#x %s %d %s' % (a, n, m, I[bisect.bisect_right(K, a) - 1][1].split('/')[-1]))
