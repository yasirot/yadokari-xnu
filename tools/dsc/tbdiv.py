#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# 24 MHz (timebase 125/3) の換算を 128 ビットの割り算 (__udivti3) でしている所を、キャッシュ全体から探す (tbscan.py、tbscan2.py の続き):
#   A: ×125 ÷3   mov rN, #125 … mul/umulh … mov w2, #3 … mov x3, #0 … bl    B: ×3 ÷125   mov w2, #125 … mov x3, #0 … bl
# どちらも「mov r, #125」を「mov r, #3」に替えれば ×3÷3 になる。その #125 が掛け算 (A) か w2 (B) にだけ使われることを確かめたものに ok を付ける
#   python -I tools/dsc/tbdiv.py <cache>      出力: ok/?? 形 番地 元の語 image
import struct, sys, glob, bisect
c = sys.argv[1]
f = open(c, 'rb'); h = f.read(0x200); io, ic = struct.unpack_from('<II', h, 0x1c0)
if ic == 0: io, ic = struct.unpack_from('<II', h, 0x18)
f.seek(io); d = f.read(ic * 32); I = []
for i in range(ic):
    a, _, _, po, _ = struct.unpack_from('<QQQII', d, i * 32); f.seek(po); I.append((a, f.read(300).split(b'\0')[0].decode()))
I.sort(); K = [x[0] for x in I]
W2_3, W2_125, X3_0 = 0x52800062, 0x52800FA2, 0xD2800003
out = {}
def isbl(x): return x & 0xFC000000 == 0x94000000
def writes(x, r):  # おおまかに: 下の 5 ビットが行き先 (store と cmp、分岐を除く)
    if x & 31 != r: return False
    if x & 0x3B000000 == 0x39000000 and not x >> 22 & 3: return False
    if x & 0x7C000000 == 0x14000000 or x & 0x7E000000 in (0x34000000, 0x36000000): return False
    return True
for p in [c] + sorted(glob.glob(c + '.[0-9][0-9]*')):
    f = open(p, 'rb'); h = f.read(0x200); mo, mc = struct.unpack_from('<II', h, 0x10); f.seek(mo)
    for a, sz, fo, mx, ini in [struct.unpack('<QQQII', f.read(32)) for _ in range(mc)]:
        if not ini & 4: continue
        f.seek(fo); b = f.read(sz)
        def W(k, n):
            k = max(0, k); n = min(n, (sz - k) // 4); return struct.unpack_from('<%dI' % n, b, k)
        for word, kind in ((W2_3, 'A'), (W2_125, 'B')):
            pat = struct.pack('<I', word); k = b.find(pat)
            while k >= 0:
                if k & 3 == 0:
                    w = W(k - 24, 13)
                    if X3_0 in w and any(isbl(x) for x in w[7:]):
                        if kind == 'B':
                            n = W(k - 60, 24)
                            m3 = any((x & 0xFFE0FC00) == 0x8B000400 and (x >> 5 & 31) == (x >> 16 & 31) for x in n) or any((x & 0x7FFFFFE0) == 0x52800060 for x in n)
                            out[a + k] = ('ok' if m3 else '??', 'B', word)
                        else:  # 前 (大きく見て 600 命令) の mov r, #125 で、近くの umulh が使うもの
                            n = W(k - 40, 18); regs = {r for x in n if x & 0xFFE0FC00 == 0x9BC07C00 for r in (x >> 5 & 31, x >> 16 & 31)}
                            back = W(k - 2400, min(k, 2400) // 4 + 4); hit = False
                            for q in range(len(back) - 1, -1, -1):
                                x = back[q]
                                if x & 0x7FFFFFE0 == 0x52800FA0 and x & 31 in regs:
                                    va = a + max(0, k - 2400) + 4 * q; r = x & 31; good = True; use = 0
                                    for y in W(k - 2400 + 4 * (q + 1) if k >= 2400 else 4 * (q + 1), 700):
                                        rn, rm = y >> 5 & 31, y >> 16 & 31
                                        mul = y & 0xFFE0FC00 in (0x9BC07C00, 0x9B007C00, 0x9BA07C00) 
                                        if mul and r in (rn, rm): use += 1
                                        if y & 0x7FFFFFE0 == 0x52800FA0 and y & 31 == r: break
                                        if writes(y, r): break
                                        if y == 0xD65F0FFF or y == 0xD65F03C0 or (r < 19 and isbl(y)): break
                                    out[va] = ('ok' if use else '??', 'A', x); hit = True; break
                            if not hit and regs: out.setdefault(a + k, ('??', 'A3', word))
                k = b.find(pat, k + 1)
for v in sorted(out):
    i = bisect.bisect_right(K, v) - 1
    print('%s %s %#x %08x %s' % (out[v][0], out[v][1], v, out[v][2], I[i][1].split('/')[-1]))
