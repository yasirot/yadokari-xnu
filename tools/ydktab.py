# .ydktab (src/ydkd-xnu/hostfs.c の表) を読んで、書き換えのあるページと、ページの中の書き換えの位置と長さを出す
#   python -I ydktab.py <表>
import struct, sys

b = open(sys.argv[1], 'rb').read()
magic, gen, teb, gs, sc, si, pad, pad2, size, key, npages, blen = struct.unpack_from('<8sIIBBBBIQQII', b, 0)
print('gen %d teb %#x gs %d sc %d si %d size %d npages %d blen %d' % (gen, teb, gs, sc, si, size, npages, blen))
hl = struct.calcsize('<8sIIBBBBIQQII')
recs = []
for i in range(npages):
    off, h1, h2, runs, nruns = struct.unpack_from('<QQQII', b, hl + i * 32)
    recs.append((off, runs, nruns))
blob = b[hl + npages * 32:]
for off, runs, nruns in recs:
    p = runs
    end = runs + nruns
    items = []
    while p + 4 <= end:
        o, l = struct.unpack_from('<HH', blob, p)
        data = blob[p + 4:p + 4 + l]
        items.append('%#x+%d %s' % (off + o, l, data[:8].hex()))
        p += 4 + l
    print('page %#x: %s' % (off, '; '.join(items)))
