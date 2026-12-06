#!/usr/bin/env python3
# decmpfs type 8 (LZVN, resource fork) extractor using apfsr.py internals.
# usage: decmpfs8.py IMG VOL PATH OUT
import sys, struct, runpy
img, vol, path, outp = sys.argv[1:5]
sys.argv = ['apfsr.py', img, 'none']
G = runpy.run_path(__file__.replace('decmpfs8.py', 'apfsr.py'), run_name='lib')
V = G['getvol'](vol)
ino = V.lookup(path)
xa = V.xattrs(ino)
hdr = xa['com.apple.decmpfs'][1]
magic, ctype, usize = struct.unpack_from('<4sIQ', hdr, 0)
assert magic == b'fpmc' and ctype == 8, (magic, ctype)
_, oid, dstream = xa['com.apple.ResourceFork']
# xattr dstream: oid is the xattr object id (private id of the stream); size from j_dstream (first u64)
rsize = dstream
rs = bytes(V.read_stream(oid, rsize))

def lzvn(src, dst_len):
    out = bytearray()
    i = 0; D = 0
    n = len(src)
    while i < n:
        op = src[i]
        L = M = 0
        if op in (0x06,):
            break
        if op in (0x0e, 0x16):
            i += 1; continue
        if op == 0xe0:
            L = src[i + 1] + 16; i += 2
            out += src[i:i + L]; i += L; continue
        if 0xe1 <= op <= 0xef:
            L = op & 0xf; i += 1
            out += src[i:i + L]; i += L; continue
        if op == 0xf0:
            M = src[i + 1] + 16; i += 2
        elif 0xf1 <= op <= 0xff:
            M = op & 0xf; i += 1
        elif (op & 0xe0) == 0xa0:
            b1, b2 = src[i + 1], src[i + 2]
            L = (op >> 3) & 3
            M = (((op & 7) << 2) | (b1 & 3)) + 3
            D = (b2 << 6) | (b1 >> 2)
            i += 3
            out += src[i:i + L]; i += L
        elif (op & 7) == 7:
            L = op >> 6; M = ((op >> 3) & 7) + 3
            D = src[i + 1] | (src[i + 2] << 8)
            i += 3
            out += src[i:i + L]; i += L
        elif (op & 7) == 6:
            L = op >> 6; M = ((op >> 3) & 7) + 3
            if L == 0:
                raise ValueError('udef %#x at %d' % (op, i))
            i += 1
            out += src[i:i + L]; i += L
        elif 0x70 <= op <= 0x7f or 0xd0 <= op <= 0xdf:
            raise ValueError('udef %#x at %d' % (op, i))
        else:
            L = op >> 6; M = ((op >> 3) & 7) + 3
            D = ((op & 7) << 8) | src[i + 1]
            i += 2
            out += src[i:i + L]; i += L
        for _ in range(M):
            out.append(out[-D])
        if len(out) >= dst_len:
            break
    return bytes(out[:dst_len])

nchunks = (usize + 0xffff) // 0x10000
offs = struct.unpack_from('<%dI' % (nchunks + 1), rs, 0)
res = bytearray()
for c in range(nchunks):
    chunk = rs[offs[c]:offs[c + 1]]
    want = min(0x10000, usize - c * 0x10000)
    if chunk[0] == 0x06:
        res += chunk[1:1 + want]
    else:
        res += lzvn(chunk, want)
assert len(res) == usize, (len(res), usize)
open(outp, 'wb').write(res)
print('wrote', outp, usize)
