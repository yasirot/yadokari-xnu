# SPDX-License-Identifier: MIT
"""Apple のカタログの InstallAssistant.pkg (18 GB) から、中の更新用の zip の 1 つのファイルだけを、範囲の読みで取る。

    python -I tools/aea/iaget.py list [25G342]          カタログの macOS の版と pkg の URL
    python -I tools/aea/iaget.py ls <pkg の URL> [語]    zip の中の一覧 (語を含むものだけ)
    python -I tools/aea/iaget.py get <pkg の URL> <名前の終わり> <出力>   取って CRC を確かめる (圧縮なしのものだけ)

例: get <URL> image_patches/cryptex-system-arm64e <出力> → tools/aea/ridiff_dsc.py で arm64e の共有キャッシュを取り出す。
入れ子: xar (pkg) → SharedSupport.dmg (圧縮の無い UDIF) → HFS+ → com_apple_MobileAsset_MacSoftwareUpdate/<ハッシュ>.zip
"""
import bisect
import collections
import os
import plistlib
import queue
import re
import struct
import sys
import threading
import time
import urllib.request
import xml.etree.ElementTree as ET
import zlib

CATALOG = ('https://swscan.apple.com/content/catalogs/others/index-26-15-14-13-12-10.16-10.15-10.14-10.13-10.12-10.11-10.10-10.9-'
           'mountainlion-lion-snowleopard-leopard.merged-1.sucatalog')


class Remote:
    """HTTP の範囲の読み。1 MB の塊で覚える"""
    def __init__(self, url, chunk=1 << 20, keep=256):
        self.url, self.chunk, self.keep, self.mem = url, chunk, keep, collections.OrderedDict()
        with urllib.request.urlopen(urllib.request.Request(url, method='HEAD'), timeout=60) as r:
            self.size = int(r.headers['Content-Length'])

    def fetch(self, a, n):
        for t in range(5):
            try:
                q = urllib.request.Request(self.url, headers={'Range': 'bytes=%d-%d' % (a, a + n - 1)})
                with urllib.request.urlopen(q, timeout=120) as r:
                    d = r.read()
                    if r.status != 206 or len(d) != n:
                        raise OSError('範囲の読みの答えがおかしい (%d、%d バイト)' % (r.status, len(d)))
                    return d
            except OSError:
                if t == 4:
                    raise
                time.sleep(2 * (t + 1))

    def read(self, a, n):
        n = max(0, min(n, self.size - a))
        o, i = bytearray(), a // self.chunk
        while len(o) < n:
            if i not in self.mem:
                self.mem[i] = self.fetch(i * self.chunk, min(self.chunk, self.size - i * self.chunk))
                if len(self.mem) > self.keep:
                    self.mem.popitem(last=False)
            p = a + len(o) - i * self.chunk
            o += self.mem[i][p:p + n - len(o)]
            i += 1
        return bytes(o)


class Spans:
    """下の層 (read を持つ) の飛び飛びの所をつないだもの。spans: [(ここでの位置, 長さ, 下の位置。None なら 0 の並び)]"""
    def __init__(self, base, spans, size):
        self.base, self.size = base, size
        self.spans = sorted(s for s in spans if s[1])
        self.keys = [s[0] for s in self.spans]

    def where(self, a):
        s, n, b = self.spans[bisect.bisect_right(self.keys, a) - 1]
        if not s <= a < s + n:
            raise ValueError('場所の分からない所 %#x' % a)
        return (None if b is None else b + a - s), s + n - a

    def phys(self, a):
        """一番下 (pkg の中) の位置と、そこから続いている長さ"""
        b, n = self.where(a)
        if b is None or not isinstance(self.base, Spans):
            return b, n
        c, m = self.base.phys(b)
        return c, min(n, m)

    def read(self, a, n):
        n, o = max(0, min(n, self.size - a)), bytearray()
        while len(o) < n:
            b, m = self.where(a + len(o))
            m = min(m, n - len(o))
            o += bytes(m) if b is None else self.base.read(b, m)
        return bytes(o)


def sub(base, off, size):
    return Spans(base, [(0, size, off)], size)


def open_dmg(pkg):
    magic, hs, _, tc, _, _ = struct.unpack('>IHHQQI', pkg.read(0, 28))
    if magic != 0x78617221:
        sys.exit('xar (pkg) でない')
    for x in ET.fromstring(zlib.decompress(pkg.read(hs, tc))).iter('file'):
        if x.findtext('name') == 'SharedSupport.dmg':
            d = x.find('data')
            return sub(pkg, hs + tc + int(d.findtext('offset')), int(d.findtext('length')))
    sys.exit('SharedSupport.dmg が無い')


def open_hfs(dmg):
    k = dmg.read(dmg.size - 512, 512)
    xo, xl = struct.unpack_from('>QQ', k, 0xd8)
    for e in plistlib.loads(dmg.read(xo, xl))['resource-fork']['blkx']:
        if 'Apple_HFS' not in e['Name']:
            continue
        b, sp = e['Data'], []
        for i in range(struct.unpack_from('>I', b, 200)[0]):
            t, _, a, c, o, _ = struct.unpack_from('>IIQQQQ', b, 204 + i * 40)
            if c and t in (0, 1, 2):
                sp.append((a * 512, c * 512, o if t == 1 else None))
            elif c and t != 0xffffffff:
                sys.exit('圧縮のある dmg は読めない (%#x)' % t)
        return Hfs(Spans(dmg, sp, max(s[0] + s[1] for s in sp)))
    sys.exit('HFS+ の区画が無い')


class Hfs:
    def __init__(self, v):
        self.v = v
        h = v.read(1024, 512)
        if h[:2] not in (b'H+', b'HX'):
            sys.exit('HFS+ でない')
        self.bs = struct.unpack_from('>I', h, 40)[0]
        self.over, self.dirs, self.files = {}, {}, {}
        for k, d in self.leaves(self.fork(h[192:272])):
            kind, _, cnid, start = struct.unpack_from('>BBII', k, 0)
            if kind == 0:
                self.over.setdefault(cnid, []).append((start, [e for e in struct.iter_unpack('>II', d[:64]) if e[1]]))
        rows = []
        for k, d in self.leaves(self.fork(h[272:352])):
            par, nl = struct.unpack_from('>IH', k, 0)
            nm, t = k[6:6 + nl * 2].decode('utf-16-be'), struct.unpack_from('>h', d, 0)[0]
            if t == 1:
                self.dirs[struct.unpack_from('>I', d, 8)[0]] = (par, nm)
            elif t == 2:
                rows.append((par, nm, struct.unpack_from('>I', d, 8)[0], d[88:168]))
        for par, nm, cnid, raw in rows:
            p = [nm]
            while par > 2:
                par, q = self.dirs[par]
                p.append(q)
            self.files['/'.join(reversed(p))] = (cnid, raw)

    def fork(self, raw, cnid=None):
        ex = [e for e in struct.iter_unpack('>II', raw[16:80]) if e[1]]
        for _, e in sorted(self.over.get(cnid, [])):
            ex += e
        sp, at = [], 0
        for st, n in ex:
            sp.append((at, n * self.bs, st * self.bs))
            at += n * self.bs
        return Spans(self.v, sp, struct.unpack_from('>Q', raw, 0)[0])

    def open(self, path):
        cnid, raw = self.files[path]
        return self.fork(raw, cnid)

    @staticmethod
    def leaves(f):
        if not f.size:
            return
        h = f.read(14, 106)
        n, ns = struct.unpack_from('>I', h, 10)[0], struct.unpack_from('>H', h, 18)[0]
        while n:
            d = f.read(n * ns, ns)
            for i in range(struct.unpack_from('>H', d, 10)[0]):
                e, o = struct.unpack_from('>HH', d, ns - 2 * (i + 2))
                kl = struct.unpack_from('>H', d, o)[0]
                yield d[o + 2:o + 2 + kl], d[o + 2 + kl + (kl & 1):e]
            n = struct.unpack_from('>I', d, 0)[0]


def zipdir(f):
    """{名前: (圧縮の形, 圧縮後, 元, 頭の位置, CRC)}"""
    n = min(f.size, 65558)
    t = f.read(f.size - n, n)
    i = t.rindex(b'PK\5\6')
    cnt, sz, off = struct.unpack_from('<HII', t, i + 10)
    if off == 0xffffffff or cnt == 0xffff:
        z = f.read(struct.unpack_from('<Q', t, t.rindex(b'PK\6\7') + 8)[0], 56)
        cnt, sz, off = struct.unpack_from('<QQQ', z, 32)
    c, o, r = f.read(off, sz), 0, {}
    for _ in range(cnt):
        m, crc, cs, us, nl, xl, cl, lo = struct.unpack_from('<10xH4xIIIHHH8xI', c, o)
        x, q = c[o + 46 + nl:o + 46 + nl + xl], 0
        while q + 4 <= len(x):
            h, l = struct.unpack_from('<HH', x, q)
            if h == 1:
                w = [v[0] for v in struct.iter_unpack('<Q', x[q + 4:q + 4 + (l & ~7)])]
                us = w.pop(0) if us == 0xffffffff else us
                cs = w.pop(0) if cs == 0xffffffff else cs
                lo = w.pop(0) if lo == 0xffffffff else lo
            q += 4 + l
        r[c[o + 46:o + 46 + nl].decode()] = (m, cs, us, lo, crc)
        o += 46 + nl + xl + cl
    return r


def open_zip(url):
    v = open_hfs(open_dmg(Remote(url)))
    p = max((p for p in v.files if p.endswith('.zip')), key=lambda p: struct.unpack_from('>Q', v.files[p][1], 0)[0])
    z = v.open(p)
    return z, zipdir(z)


def get(url, name, out):
    z, d = open_zip(url)
    hit = [k for k in d if k.endswith(name)]
    if len(hit) != 1:
        sys.exit('%s に合うものが %d 個' % (name, len(hit)))
    m, cs, _, lo, crc = d[hit[0]]
    if m != 0:
        sys.exit('圧縮してある (形 %d)' % m)
    a, b = struct.unpack_from('<HH', z.read(lo, 30), 26)
    f, remote = sub(z, lo + 30 + a + b, cs), z
    while isinstance(remote, Spans):
        remote = remote.base
    todo, done, err, at = queue.Queue(), [0], [], 0
    while at < cs:
        p, n = f.phys(at)
        n = min(n, 16 << 20, cs - at)
        todo.put((at, p, n))
        at += n
    with open(out, 'wb') as g:
        g.truncate(cs)

    def work():
        with open(out, 'r+b') as g:
            while not err:
                try:
                    at, p, n = todo.get_nowait()
                except queue.Empty:
                    return
                try:
                    g.seek(at)
                    g.write(bytes(n) if p is None else remote.fetch(p, n))
                    done[0] += n
                except OSError as e:
                    err.append(e)

    th = [threading.Thread(target=work) for _ in range(6)]
    for t in th:
        t.start()
    while any(t.is_alive() for t in th):
        time.sleep(5)
        print('%.2f / %.2f GB' % (done[0] / 1e9, cs / 1e9), flush=True)
    if err:
        sys.exit('取れない: %r' % err[0])
    c = 0
    with open(out, 'rb') as g:
        while b := g.read(64 << 20):
            c = zlib.crc32(b, c)
    print('%s: CRC %08x %s' % (out, c, '一致' if c == crc else '違う (%08x のはず)' % crc))
    return c != crc


def catalog(word):
    with urllib.request.urlopen(CATALOG, timeout=120) as r:
        c = plistlib.loads(r.read())
    rows = []
    for p in c['Products'].values():
        for x in p.get('Packages', []):
            if x['URL'].endswith('/InstallAssistant.pkg'):
                d = p.get('Distributions', {})
                with urllib.request.urlopen(d.get('English') or d.get('en') or next(iter(d.values())), timeout=30) as r:
                    v = re.findall(r'<key>(?:BUILD|VERSION)</key>\s*<string>([^<]+)', r.read().decode('utf-8', 'replace'))
                rows.append('%s  %s  %.1f GB  %s' % (p.get('PostDate'), ' '.join(v), x['Size'] / 1e9, x['URL']))
    for r in sorted(rows, reverse=True):
        if word in r:
            print(r)


if __name__ == '__main__':
    a = sys.argv[1:]
    if a[:1] == ['list']:
        catalog(a[1] if len(a) > 1 else '')
    elif a[:1] == ['ls'] and len(a) > 1:
        for k, e in open_zip(a[1])[1].items():
            if len(a) < 3 or a[2] in k:
                print('%13d %s %s' % (e[2], '圧縮なし' if e[0] == 0 else '圧縮 %d' % e[0], k))
    elif a[:1] == ['get'] and len(a) == 4:
        sys.exit(get(*a[1:]))
    else:
        sys.exit(__doc__)
