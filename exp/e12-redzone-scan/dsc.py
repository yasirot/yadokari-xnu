# SPDX-License-Identifier: MIT
# E12: 共有キャッシュ (x86_64) を読む。ファイルは mmap で開き、番地 → バイトを引く。image、__text、LC_FUNCTION_STARTS、
# 書き出しの記号 (nlist) を取る。
import glob, mmap, struct


class Cache:
    def __init__(self, main):
        self.files = [main] + sorted(glob.glob(main + ".[0-9][0-9]"))
        self.mm = []
        self.maps = []  # (vmaddr, size, fileoff, file index, maxprot, initprot)
        for fi, p in enumerate(self.files):
            f = open(p, "rb")
            m = mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ)
            f.close()
            self.mm.append(m)
            moff, mcnt = struct.unpack_from("<II", m, 0x10)
            for i in range(mcnt):
                a, sz, fo, mx, ini = struct.unpack_from("<QQQII", m, moff + i * 32)
                self.maps.append((a, sz, fo, fi, mx, ini))
        self.maps.sort()

    def where(self, va, n=1):
        for a, sz, fo, fi, mx, ini in self.maps:
            if a <= va and va + n <= a + sz:
                return fi, fo + va - a
        return None

    def rd(self, va, n):
        w = self.where(va, n)
        if w is None:
            return None
        return self.mm[w[0]][w[1]:w[1] + n]

    def images(self):
        m = self.mm[0]
        off, cnt = struct.unpack_from("<II", m, 0x1C0)
        if cnt == 0:
            off, cnt = struct.unpack_from("<II", m, 0x18)
        out = []
        for i in range(cnt):
            addr, mt, ino, po, pad = struct.unpack_from("<QQQII", m, off + i * 32)
            e = m.find(b"\0", po)
            out.append((m[po:e].decode(), addr))
        return out


class Image:
    """1 つの image の load command から: セクション、__TEXT、__LINKEDIT、関数の先頭、記号"""

    def __init__(self, c, name, addr):
        self.c, self.name, self.addr = c, name, addr
        mh = c.rd(addr, 32)
        ncmds, szc = struct.unpack_from("<II", mh, 16)
        lc = c.rd(addr + 32, szc)
        self.sects = []  # (segname, sectname, addr, size, flags)
        self.segs = {}
        self.fs = None
        self.symtab = None
        self.dic = None
        o = 0
        for _ in range(ncmds):
            cmd, sz = struct.unpack_from("<II", lc, o)
            if cmd == 0x19:
                sn = lc[o + 8:o + 24].split(b"\0")[0].decode()
                vm, vs, fo, fsz = struct.unpack_from("<QQQQ", lc, o + 24)
                self.segs[sn] = (vm, vs, fo, fsz)
                ns = struct.unpack_from("<I", lc, o + 64)[0]
                for k in range(ns):
                    so = o + 72 + k * 80
                    sect = lc[so:so + 16].split(b"\0")[0].decode()
                    seg = lc[so + 16:so + 32].split(b"\0")[0].decode()
                    sa, ss = struct.unpack_from("<QQ", lc, so + 32)
                    fl = struct.unpack_from("<I", lc, so + 64)[0]
                    self.sects.append((seg, sect, sa, ss, fl))
            elif cmd == 0x26:  # LC_FUNCTION_STARTS
                self.fs = struct.unpack_from("<II", lc, o + 8)
            elif cmd == 0x29:  # LC_DATA_IN_CODE
                self.dic = struct.unpack_from("<II", lc, o + 8)
            elif cmd == 0x2:
                self.symtab = struct.unpack_from("<IIII", lc, o + 8)
            o += sz

    def le_va(self, dataoff):
        vm, vs, fo, fsz = self.segs["__LINKEDIT"]
        return vm + (dataoff - fo)

    def text_sects(self):
        return [s for s in self.sects if s[4] & 0x80000400 and s[3]]

    def func_starts(self):
        if not self.fs or not self.fs[1]:
            return []
        d = self.c.rd(self.le_va(self.fs[0]), self.fs[1])
        a = self.segs["__TEXT"][0]
        out, i, n = [], 0, len(d)
        while i < n:
            v = sh = 0
            while True:
                b = d[i]
                i += 1
                v |= (b & 0x7F) << sh
                sh += 7
                if not b & 0x80 or i >= n:
                    break
            if v == 0:
                break
            a += v
            out.append(a)
        return out

    def data_in_code(self):
        if not self.dic or not self.dic[1]:
            return []
        d = self.c.rd(self.le_va(self.dic[0]), self.dic[1])
        out = []  # (mach header からの位置、長さ、種類)。種類 2〜5 は jump table
        for i in range(0, len(d) - 7, 8):
            off, ln, kind = struct.unpack_from("<IHH", d, i)
            out.append((off, ln, kind))
        return out

    def symbols(self):
        """番地 → 名前 (定義された記号だけ。共有キャッシュでは主に書き出しの記号)"""
        if not self.symtab:
            return {}
        symoff, nsyms, stroff, strsize = self.symtab
        syms = self.c.rd(self.le_va(symoff), nsyms * 16)
        strs = self.c.rd(self.le_va(stroff), strsize)
        if syms is None or strs is None:
            return {}
        out = {}
        for i in range(nsyms):
            sx, ty, sect, desc, val = struct.unpack_from("<IBBHQ", syms, i * 16)
            if val and ty & 0x0E == 0x0E and not ty & 0xE0:
                e = strs.find(b"\0", sx)
                out.setdefault(val, strs[sx:e].decode("utf-8", "replace"))
        return out
