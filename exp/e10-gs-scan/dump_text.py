#!/usr/bin/env python3
# E10: 共有キャッシュの各 image の命令のセクションを、生のバイトのファイルに書き出す (objdump -b binary で逆アセンブルして
# %gs を使う命令を数えるため)。
#   python3 -I dump_text.py <キャッシュの本体> <出力のディレクトリ> [image の名前の一部 ...]
# 出力: <image の短い名前>.<セクション>.<番地 16 進>.bin
import os, struct, sys

main, out = sys.argv[1], sys.argv[2]
want = sys.argv[3:]
os.makedirs(out, exist_ok=True)
files = [main] + ["%s.%02d" % (main, i) for i in range(1, 64) if os.path.exists("%s.%02d" % (main, i))]
maps = []
fh = {}
for f in files:
    h = open(f, "rb")
    fh[f] = h
    hd = h.read(0x200)
    mo, mc = struct.unpack_from("<II", hd, 16)
    h.seek(mo)
    for _ in range(mc):
        a, s, fo, mx, ip = struct.unpack("<QQQII", h.read(32))
        maps.append((a, s, fo, f))


def vm(va, n):
    for a, s, fo, f in maps:
        if a <= va and va + n <= a + s:
            h = fh[f]
            h.seek(fo + va - a)
            return h.read(n)
    return None


m = fh[main]
m.seek(0)
hd = m.read(0x200)
imgoff, imgcnt = struct.unpack_from("<II", hd, 448)
total = 0
for i in range(imgcnt):
    m.seek(imgoff + i * 32)
    addr, mt, ino, poff, pad = struct.unpack("<QQQII", m.read(32))
    m.seek(poff)
    path = m.read(512).split(b"\0")[0].decode()
    short = os.path.basename(path)
    if want and not any(w in path for w in want):
        continue
    mh = vm(addr, 32)
    if not mh or struct.unpack_from("<I", mh)[0] != 0xFEEDFACF:
        continue
    ncmds, sizeofcmds = struct.unpack_from("<II", mh, 16)
    lc = vm(addr + 32, sizeofcmds)
    off = 0
    for _ in range(ncmds):
        cmd, sz = struct.unpack_from("<II", lc, off)
        if cmd == 0x19:
            ns = struct.unpack_from("<I", lc, off + 64)[0]
            for k in range(ns):
                so = off + 72 + k * 80
                sect = lc[so:so + 16].rstrip(b"\0").decode()
                sa, ss = struct.unpack_from("<QQ", lc, so + 32)
                fl = struct.unpack_from("<I", lc, so + 64)[0]
                if fl & 0x80000400 and ss:
                    data = vm(sa, ss)
                    if data:
                        open(os.path.join(out, "%s.%s.%x.bin" % (short, sect.strip("_"), sa)), "wb").write(data)
                        total += ss
        off += sz
print("bytes", total)
