#!/usr/bin/env python3
# E10: 共有キャッシュの命令のセクションの一覧 (gscount.exe に渡す)。1 行に: ファイルの番号 ファイルの中の位置 大きさ 番地
# image の番号。先頭の行はファイルの名前 (空白で区切る)。
#   python3 -I index.py <キャッシュの本体> > index.txt
import os, struct, sys

main = sys.argv[1]
files = [main] + ["%s.%02d" % (main, i) for i in range(1, 64) if os.path.exists("%s.%02d" % (main, i))]
fh, maps = {}, []
for fi, f in enumerate(files):
    h = open(f, "rb")
    fh[fi] = h
    hd = h.read(0x200)
    mo, mc = struct.unpack_from("<II", hd, 16)
    h.seek(mo)
    for _ in range(mc):
        a, s, fo, mx, ip = struct.unpack("<QQQII", h.read(32))
        maps.append((a, s, fo, fi))


def where(va, n):
    for a, s, fo, fi in maps:
        if a <= va and va + n <= a + s:
            return fi, fo + va - a
    return None


def vm(va, n):
    w = where(va, n)
    if not w:
        return None
    fh[w[0]].seek(w[1])
    return fh[w[0]].read(n)


print(" ".join(files))
m = fh[0]
m.seek(0)
hd = m.read(0x200)
imgoff, imgcnt = struct.unpack_from("<II", hd, 448)
for i in range(imgcnt):
    m.seek(imgoff + i * 32)
    addr = struct.unpack("<Q", m.read(8))[0]
    mh = vm(addr, 32)
    if not mh:
        continue
    ncmds, szc = struct.unpack_from("<II", mh, 16)
    lc = vm(addr + 32, szc)
    off = 0
    for _ in range(ncmds):
        cmd, sz = struct.unpack_from("<II", lc, off)
        if cmd == 0x19:
            ns = struct.unpack_from("<I", lc, off + 64)[0]
            for k in range(ns):
                so = off + 72 + k * 80
                sa, ss = struct.unpack_from("<QQ", lc, so + 32)
                fl = struct.unpack_from("<I", lc, so + 64)[0]
                if fl & 0x80000400 and ss:
                    w = where(sa, ss)
                    if w:
                        print(w[0], w[1], ss, sa, i)
        off += sz
