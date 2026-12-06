#!/usr/bin/env python3
# E10: トランポリンの置き場所の見積もり。共有キャッシュの実行できる mapping の中で、どの image のセクションにも入らず、
# すべて 0 のバイトの塊 (ページの端の詰め物など) がどれだけあるか。Mach-O のファイル (dyld など) は __TEXT の中の同じもの。
#   python3 -I slack.py <キャッシュの本体> [Mach-O ...]
import os, struct, sys


def runs_of_zero(data, base, minlen=32):
    out = []
    i, n = 0, len(data)
    while i < n:
        if data[i] != 0:
            i += 1
            continue
        j = i
        while j < n and data[j] == 0:
            j += 1
        if j - i >= minlen:
            out.append((base + i, j - i))
        i = j
    return out


def report(name, gaps):
    tot = sum(l for _, l in gaps)
    big = sum(l for _, l in gaps if l >= 4096)
    print("%-40s gaps %6d  zero bytes %9d (%.1f KB in runs >= 4KB)" % (name, len(gaps), tot, big / 1024))


def cache(main):
    files = [main] + ["%s.%02d" % (main, i) for i in range(1, 64) if os.path.exists("%s.%02d" % (main, i))]
    fh, maps = {}, []
    for f in files:
        h = open(f, "rb")
        fh[f] = h
        hd = h.read(0x200)
        mo, mc = struct.unpack_from("<II", hd, 16)
        h.seek(mo)
        for _ in range(mc):
            a, s, fo, mx, ip = struct.unpack("<QQQII", h.read(32))
            maps.append((a, s, fo, f, ip))

    def vm(va, n):
        for a, s, fo, f, ip in maps:
            if a <= va and va + n <= a + s:
                fh[f].seek(fo + va - a)
                return fh[f].read(n)
        return None

    m = fh[main]
    m.seek(0)
    hd = m.read(0x200)
    imgoff, imgcnt = struct.unpack_from("<II", hd, 448)
    sects = []  # すべての image のすべてのセクション (番地、大きさ)
    for i in range(imgcnt):
        m.seek(imgoff + i * 32)
        addr = struct.unpack("<Q", m.read(8))[0]
        mh = vm(addr, 32)
        if not mh:
            continue
        ncmds, sizeofcmds = struct.unpack_from("<II", mh, 16)
        sects.append((addr, 32 + sizeofcmds))  # Mach-O のヘッダーと load command
        lc = vm(addr + 32, sizeofcmds)
        off = 0
        for _ in range(ncmds):
            cmd, sz = struct.unpack_from("<II", lc, off)
            if cmd == 0x19:
                ns = struct.unpack_from("<I", lc, off + 64)[0]
                for k in range(ns):
                    so = off + 72 + k * 80
                    sa, ss = struct.unpack_from("<QQ", lc, so + 32)
                    if ss:
                        sects.append((sa, ss))
            off += sz
    sects.sort()
    grand = 0
    for a, s, fo, f, ip in maps:
        if not ip & 4:
            continue
        inside = [(x, l) for x, l in sects if a <= x < a + s]
        gaps = []
        cur = a
        for x, l in inside + [(a + s, 0)]:
            if x > cur:
                fh[f].seek(fo + cur - a)
                gaps += runs_of_zero(fh[f].read(x - cur), cur)
            cur = max(cur, x + l)
        report("%s EX %x" % (os.path.basename(f), a), gaps)
        grand += sum(l for _, l in gaps)
    print("cache total zero slack in EX mappings: %.1f KB" % (grand / 1024))


def macho(path):
    d = open(path, "rb").read()
    ncmds = struct.unpack_from("<I", d, 16)[0]
    off = 32
    for _ in range(ncmds):
        cmd, sz = struct.unpack_from("<II", d, off)
        if cmd == 0x19 and d[off + 8:off + 14] == b"__TEXT":
            va, vs, fo, fs = struct.unpack_from("<QQQQ", d, off + 24)
            ns = struct.unpack_from("<I", d, off + 64)[0]
            secs = sorted(struct.unpack_from("<QQI", d, off + 72 + k * 80 + 32)[:3:2] for k in range(ns))
            # セクションの番地と大きさ
            secs = sorted(struct.unpack_from("<QQ", d, off + 72 + k * 80 + 32) for k in range(ns))
            gaps, cur = [], 32 + struct.unpack_from("<I", d, 20)[0]
            for x, l in secs + [(va + fs, 0)]:
                if x - va > cur:
                    gaps += runs_of_zero(d[fo + cur:fo + (x - va)], va + cur, 16)
                cur = max(cur, x - va + l)
            report(os.path.basename(path), gaps)
        off += sz


cache(sys.argv[1])
for p in sys.argv[2:]:
    macho(p)
