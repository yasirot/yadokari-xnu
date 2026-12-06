#!/usr/bin/env python3
# E10 段取り 3: 共有キャッシュの各 image の LC_DATA_IN_CODE (命令のセクションの中のデータ。jump table など) を書き出す
# (gsaudit が jump table の見つけ方の確かめに使う)。1 行に: 番地 長さ 種類 (1 data、2〜4 jump table 8/16/32、5 abs32)。
# 番地は image の Mach-O のヘッダーの番地 + offset。この版のキャッシュでは 5 個の image だけが持つ。
#   python3 -I dice.py <キャッシュの本体> > dice.txt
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


def vm(va, n):
    for a, s, fo, fi in maps:
        if a <= va and va + n <= a + s:
            fh[fi].seek(fo + va - a)
            return fh[fi].read(n)
    return None


m = fh[0]
m.seek(0)
hd = m.read(0x200)
imgoff, imgcnt = struct.unpack_from("<II", hd, 448)
for i in range(imgcnt):
    m.seek(imgoff + i * 32)
    addr = struct.unpack("<Q", m.read(8))[0]
    mh = vm(addr, 32)
    ncmds, szc = struct.unpack_from("<II", mh, 16)
    lc = vm(addr + 32, szc)
    off = 0
    linkedit = None
    dice = None
    for _ in range(ncmds):
        cmd, sz = struct.unpack_from("<II", lc, off)
        if cmd == 0x19 and lc[off + 8:off + 24].rstrip(b"\0") == b"__LINKEDIT":
            vmaddr, vmsize, fileoff = struct.unpack_from("<QQQ", lc, off + 24)
            linkedit = (vmaddr, fileoff)
        elif cmd == 0x29:
            dice = struct.unpack_from("<II", lc, off + 8)
        off += sz
    if not dice or not dice[1] or not linkedit:
        continue
    # dataoff は __LINKEDIT のファイルの中の位置として書かれている (hostfs.c の LC_FUNCTION_STARTS と同じ)
    data = vm(linkedit[0] + dice[0] - linkedit[1], dice[1])
    for e in range(0, len(data) - 7, 8):
        o, l, k = struct.unpack_from("<IHH", data, e)
        print("%d %d %d" % (addr + o, l, k))
