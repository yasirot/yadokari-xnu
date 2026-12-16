# 古い操作の数 (198) の Sandbox の決まりを新しい形 (200) に直す計算 (src/xnu-arch/user_ydk.c の a64_sbx_convert と同じ) の答え合わせ。
# sbxall.c が両方の CPU で組み立てた px.<番号> (x86_64) と pa.<番号> (arm64e) のフォルダを渡す: python -I sbconv.py <フォルダ>
import struct, glob, collections
import sys
d = sys.argv[1]
P = []
for f in glob.glob(d + r'\px.*'):
    k = f.rsplit('.', 1)[1]
    try: P.append((k, open(f, 'rb').read(), open(d + r'\pa.' + k, 'rb').read()))
    except FileNotFoundError: pass
def conv0(a):
    """198 個の形 → 200 個の形"""
    h = struct.unpack_from('<8H', a, 0); nr = sum(h[i] for i in (3, 4, 5, 6, 7)); t = 16 + 2 * nr
    o = struct.unpack_from('<198H', a, t); n = [o[i if i < 60 else i + 1 if i < 150 else 0 if i < 153 else i - 2] for i in range(200)]
    body = a[(t + 396 + 7) & ~7:]; r = a[:4] + struct.pack('<H', 200) + a[6:t] + struct.pack('<200H', *n)
    return r + bytes(-len(r) % 8) + body
def conv(a):
    c = bytearray(conv0(a)); h = struct.unpack_from('<8H', c, 0); b = (16 + 2 * sum(h[3:8]) + 400 + 7) & ~7
    for i in range(h[1]):
        p = b + 8 * i
        if c[p] == 1 and c[p + 3] & 0x80 and c[p + 4] == 0x15 and 199 <= c[p + 5] <= 202: c[p + 5] += 2
    p = b + 8 * h[1]
    while p + 4 <= len(c):
        if c[p] == 0x15 and 199 <= c[p + 1] <= 202: c[p + 1] += 2
        elif any(c[p:p + 4]): break
        p += 4
    return bytes(c)
same = [k for k, x, a in P if conv(a) == x]; sz = [k for k, x, a in P if conv(a) != x and len(conv(a)) == len(x)]; n63 = 0; rest = []
for k, x, a in P:
    if conv(a) == x: continue
    h = struct.unpack_from('<8H', x, 0); b = (16 + 2 * sum(h[3:8]) + 407) & ~7
    if any(x[b + 8 * i] == 0 and x[b + 8 * i + 1] == 63 for i in range(h[1])): n63 += 1
    else: rest.append(k)
print('組', len(P), '1 バイトも違わない', len(same), '大きさが同じで違う', sz, '新しい条件 63 が入る', n63, 'ほか', rest)