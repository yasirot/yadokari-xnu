# SPDX-License-Identifier: MIT
# 空の HFS+ (journal なし、区画表なし) のイメージを作る。試験用。書式は Apple の Technical Note TN1150
#   python -I exp/e22-codesign-read/mkhfs.py <出力> [MB]
import struct, sys
BS = 4096
out, mb = sys.argv[1], int(sys.argv[2]) if len(sys.argv) > 2 else 64
total = mb * 1048576 // BS
NAME = 'YDKTEST'
DATE = 3840000000  # 1904 年からの秒

def node(kind, height, recs):
    b = bytearray(BS)
    struct.pack_into('>IIbBHH', b, 0, 0, 0, kind, height, len(recs), 0)
    o, offs = 14, []
    for r in recs:
        offs.append(o)
        b[o:o + len(r)] = r
        o += len(r) + (len(r) & 1)
    offs.append(o)
    for i, x in enumerate(offs):
        struct.pack_into('>H', b, BS - 2 * (i + 1), x)
    return b

def btree(nnodes, leafs, maxkey, attrs):
    """頭のノードと葉 1 つ (無ければ空) の B-tree"""
    used = 1 + (1 if leafs else 0)
    hdr = struct.pack('>HIIIIHHIIHIBBI64x', 1 if leafs else 0, 1 if leafs else 0, len(leafs), 1 if leafs else 0,
                      1 if leafs else 0, BS, maxkey, nnodes, nnodes - used, 0, nnodes * BS, 0, 0, attrs)
    assert len(hdr) == 106
    m = bytearray(BS - 8 - 248)
    m[0] = 0xc0 if leafs else 0x80
    b = node(1, 0, [hdr, bytes(128), bytes(m)])
    if leafs:
        b += node(-1, 1, leafs)
    return bytes(b) + bytes((nnodes - used) * BS)

def key(parent, name):
    u = name.encode('utf-16-be')
    return struct.pack('>HIH', 6 + len(u), parent, len(u) // 2) + u

folder = struct.pack('>hHII5I', 1, 0, 0, 2, *([DATE] * 5)) + struct.pack('>IIBBHI', 0, 0, 0, 0, 0o40755, 0) + bytes(32) + bytes(8)
assert len(folder) == 88
u = NAME.encode('utf-16-be')
thread = struct.pack('>hhIH', 3, 0, 1, len(NAME)) + u
catalog = btree(256, [key(1, NAME) + folder, key(2, '') + thread], 516, 6)
extents = btree(16, [], 10, 2)
abl = (total + 7) // 8
ablk = (abl + BS - 1) // BS
a0, e0 = 1, 1 + ablk
c0 = e0 + len(extents) // BS
end = c0 + len(catalog) // BS
bm = bytearray(ablk * BS)
for i in list(range(end)) + [total - 1]:
    bm[i // 8] |= 0x80 >> (i % 8)

def fork(size, start):
    return struct.pack('>QII', size, size or BS, size // BS) + struct.pack('>II', start if size else 0, size // BS) + bytes(56)

vh = struct.pack('>2sHI4sI4I2I', b'H+', 4, 0x100, b'10.0', 0, DATE, DATE, 0, DATE, 0, 0)
vh += struct.pack('>6I', BS, total, total - end - 1, end, BS * 16, BS * 16)
vh += struct.pack('>IIQ', 16, 1, 1) + bytes(32)
vh += fork(len(bm), a0) + fork(len(extents), e0) + fork(len(catalog), c0) + fork(0, 0) + fork(0, 0)
assert len(vh) == 512
img = bytearray(total * BS)
img[1024:1536] = vh
img[a0 * BS:a0 * BS + len(bm)] = bm
img[e0 * BS:e0 * BS + len(extents)] = extents
img[c0 * BS:c0 * BS + len(catalog)] = catalog
img[-1024:-512] = vh
open(out, 'wb').write(img)
print(f'{out}: {mb} MB、{total} ブロック、使用 {end + 1}')
