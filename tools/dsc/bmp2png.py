#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# YDK_FB_DUMP の BMP を半分の大きさの PNG にする (依存なし): bmp2png.py <bmp>...
import struct, zlib, sys
def conv(src, dst, scale=2):
    b = open(src, 'rb').read()
    off = struct.unpack_from('<I', b, 10)[0]; w, h = struct.unpack_from('<ii', b, 18); bpp = struct.unpack_from('<H', b, 28)[0]
    bypp = bpp // 8; stride = (w * bypp + 3) & ~3
    rows = []
    hh = abs(h)
    for y in range(0, hh, scale):
        sy = (hh - 1 - y) if h > 0 else y
        r = b[off + sy * stride: off + sy * stride + w * bypp]
        row = bytearray([0])
        for x in range(0, w, scale):
            px = r[x*bypp:x*bypp+3]; row += bytes((px[2], px[1], px[0]))
        rows.append(bytes(row))
    ow = (w + scale - 1) // scale; oh = len(rows)
    def chunk(t, d): return struct.pack('>I', len(d)) + t + d + struct.pack('>I', zlib.crc32(t + d) & 0xffffffff)
    png = b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>IIBBBBB', ow, oh, 8, 2, 0, 0, 0)) + chunk(b'IDAT', zlib.compress(b''.join(rows), 6)) + chunk(b'IEND', b'')
    open(dst, 'wb').write(png)
for s in sys.argv[1:]: conv(s, s[:-4] + '.png')
