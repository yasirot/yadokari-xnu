#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
#
# ramdisk (cpio newc) の中の x86_64 の実行ファイルに ad-hoc 署名を付ける (本物の AMFI は未署名の init を止めるため。sbx27.sh が使う)
#   python3 -I adhoc-cpio.py <元の cpio> <出力の cpio>
import sys, struct, hashlib
def sign(b, ident):
    b = bytearray(b)
    magic, ct, cs, ft, n, sz, fl = struct.unpack_from('<IIIIIII', b, 0)
    assert magic == 0xFEEDFACF
    o, link, text, first = 32, None, None, 1 << 40
    for _ in range(n):
        c, l = struct.unpack_from('<II', b, o)
        if c == 0x1d: raise SystemExit('もう署名がある')
        if c == 0x19:
            nm = bytes(b[o+8:o+24]).split(b'\0')[0]
            vm, vs, fo, fs = struct.unpack_from('<QQQQ', b, o+24)
            print('  seg', nm, hex(vm), hex(vs), hex(fo), hex(fs))
            if nm == b'__LINKEDIT': link = o
            if nm == b'__TEXT': text = (fo, fs)
            for k in range(struct.unpack_from('<I', b, o+64)[0]):
                so = o + 72 + 80*k; f = struct.unpack_from('<I', b, so+48)[0]
                if f: first = min(first, f)
        o += l
    assert o == 32 + sz and first - o >= 16, ('見出しに空きが無い', first, o)
    if link is None:
        raise SystemExit('__LINKEDIT が無い')
    while len(b) % 16: b.append(0)
    limit = len(b)
    idb = ident.encode() + b'\0'
    npg = (limit + 4095)//4096
    ho = 88 + len(idb)
    cdlen = ho + 32*npg
    req = struct.pack('>III', 0xfade0c01, 12, 0)
    total = 12 + 8*2 + cdlen + len(req)
    pad = (total + 15) & ~15
    struct.pack_into('<IIII', b, o, 0x1d, 16, limit, pad)
    struct.pack_into('<II', b, 16, n+1, sz+16)
    vm, vs, fo, fs = struct.unpack_from('<QQQQ', b, link+24)
    nfs = limit + pad - fo
    struct.pack_into('<QQQQ', b, link+24, vm, (nfs + 4095) & ~4095, fo, nfs)
    hs = b''.join(hashlib.sha256(bytes(b[i:min(i+4096, limit)])).digest() for i in range(0, limit, 4096))
    cd = struct.pack('>IIIIIIIIIBBBBIIIIQQQQ', 0xfade0c02, cdlen, 0x20400, 2, ho, 88, 0, npg, limit, 32, 2, 0, 12, 0, 0, 0, 0, 0, text[0], text[1], 1)
    assert len(cd) == 88, len(cd)
    sb = struct.pack('>III', 0xfade0cc0, total, 2) + struct.pack('>II', 0, 28) + struct.pack('>II', 2, 28 + cdlen) + cd + idb + hs + req
    return bytes(b) + sb + bytes(pad - len(sb))
src, dst = sys.argv[1:3]
c = open(src, 'rb').read(); out = bytearray(); p = 0
while p < len(c):
    if c[p:p+6] != b'070701': out += c[p:]; break
    h = [int(c[p+6+8*i:p+14+8*i], 16) for i in range(13)]
    ns = h[11]; name = c[p+110:p+110+ns-1].decode()
    d0 = (p + 110 + ns + 3) & ~3; data = c[d0:d0+h[6]]; p = (d0 + h[6] + 3) & ~3
    if data[:4] == b'\xcf\xfa\xed\xfe' and (h[1] & 0o170000) == 0o100000:
        print(name, len(data))
        try: data = sign(data, name.split('/')[-1])
        except SystemExit as e: print('  飛ばす:', e)
        h[6] = len(data)
    e = b'070701' + b''.join(b'%08X' % v for v in h) + name.encode() + b'\0'
    e += bytes(-len(e) % 4); out += e + data; out += bytes(-len(out) % 4)
    if name == 'TRAILER!!!': break
open(dst, 'wb').write(out)