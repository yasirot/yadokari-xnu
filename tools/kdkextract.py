#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
#
# KDK (Kernel Debug Kit) の pkg の Payload (pbzx、中は cpio) から、名前に指定の文字列を含むファイルだけを取り出す。
#   7z e -so <KDK.dmg> "Kernel Debug Kit/KernelDebugKit.pkg" > kdk.pkg
#   7z e -so kdk.pkg KDK.pkg/Payload | python3 -I tools/kdkextract.py <出力> "IOSurface.kext/,IOGraphicsFamily.kext/"
# 1 GB を超える Payload を全部は書き出さない (流しながら要るものだけ)
import lzma, struct, sys, os
out = sys.argv[1]
want = sys.argv[2].split(',')
inp = sys.stdin.buffer
assert inp.read(4) == b'pbzx'
inp.read(8)

def chunks():
    while True:
        h = inp.read(16)
        if len(h) < 16:
            return
        _flags, size = struct.unpack('>QQ', h)
        data = inp.read(size)
        yield lzma.decompress(data) if data[:6] == b'\xfd7zXZ\x00' else data

buf = bytearray()
gen = chunks()
def need(n):
    global buf
    while len(buf) < n:
        try:
            buf += next(gen)
        except StopIteration:
            return False
    return True

n = 0
while need(76):
    h = bytes(buf[:76])
    if h[:6] != b'070707':
        print('bad header', h[:16]); break
    mode = int(h[18:24], 8)
    namesize = int(h[59:65], 8)
    filesize = int(h[65:76], 8)
    need(76 + namesize + filesize)
    name = bytes(buf[76:76 + namesize - 1]).decode('utf-8', 'replace')
    if name == 'TRAILER!!!':
        break
    data = bytes(buf[76 + namesize:76 + namesize + filesize])
    del buf[:76 + namesize + filesize]
    if (mode & 0o170000) == 0o100000 and any(w in name for w in want):
        p = os.path.join(out, name.lstrip('./'))
        os.makedirs(os.path.dirname(p), exist_ok=True)
        open(p, 'wb').write(data)
        n += 1
print('extracted', n)
