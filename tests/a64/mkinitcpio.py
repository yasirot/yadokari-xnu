#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# 小さな環境の RAM ディスク (newc の cpio) の sbin/launchd を、渡したファイルに替えた写しを作る (arm64 の pid 1 の試し。tests/a64/init.ps1)
#   python3 -I tests/a64/mkinitcpio.py <元の cpio> <launchd にするファイル> <出力>
import struct, sys

src, init, out = sys.argv[1:4]
b = open(src, 'rb').read()
data = open(init, 'rb').read()
o = bytearray()
i = 0
done = False


def pad4(n):
    return (4 - n % 4) % 4


while True:
    h = b[i:i + 110]
    assert h[:6] == b'070701', 'newc ではない'
    f = [int(h[6 + 8 * k:14 + 8 * k], 16) for k in range(13)]
    namesize, filesize = f[11], f[6]
    name = b[i + 110:i + 110 + namesize - 1].decode()
    p = i + 110 + namesize
    p += pad4(110 + namesize)
    body = b[p:p + filesize]
    q = p + filesize + pad4(filesize)
    if name == 'sbin/launchd':
        f[1] = 0o100755  # 普通のファイル (元は busybox へのリンク)
        f[6] = len(data)
        body = data
        done = True
    hdr = b'070701' + b''.join(b'%08X' % v for v in f)
    nm = name.encode() + b'\0'
    o += hdr + nm + b'\0' * pad4(110 + len(nm)) + body + b'\0' * pad4(len(body))
    i = q
    if name == 'TRAILER!!!':
        break
assert done, 'sbin/launchd が無い'
open(out, 'wb').write(o)
print('mkinitcpio: %s の sbin/launchd を %s (%d バイト) にした' % (out, init, len(data)))
