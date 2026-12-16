# SPDX-License-Identifier: MIT
"""macOS の InstallAssistant の cryptex-system-arm64e (RIDIFF10、元の無い「全部入り」) から、arm64e の共有キャッシュだけを取り出す。

    python -I tools/aea/ridiff_dsc.py <cryptex-system-arm64e> <出力のフォルダ>

IPSW の無い版 (26.7.3、25G342 など) の共有キャッシュは、Apple のカタログの InstallAssistant.pkg にある (internal/design/arm64.md)。
形 (2026-12-17 に中身から読んだもの。公開の説明は見つからない):
- 頭 62 バイト: 「RIDIFF10」、0x1e から u64 が 4 つ: 表、空の列、データの列の位置、終わり。3 つとも pbzx (xz の塊の並び)
- 表: 出来上がりの SHA-256、出来上がりの大きさ、LZBITMAP で圧縮したファイルごとの塊の大きさ (元と同じに圧縮し直すためのもの)
- データの列: ファイルの中身を圧縮を解いた形で、続けて並べたもの
共有キャッシュのファイルは「dyld_v1  arm64e」で始まり、大きさは頭の署名の位置 + 大きさ。ページごとの署名のハッシュを全部確かめ、合わなければ失敗で終わる。
名前は、本体の頭の subcache の表 (UUID と名前の後ろ) から付ける。.map と .atlas は取らない
"""
import concurrent.futures as cf
import hashlib
import lzma
import os
import struct
import sys

MAGIC = b'dyld_v1  arm64e\0'


def chunks(f, off, end):
    f.seek(off)
    assert f.read(4) == b'pbzx'
    f.read(8)
    p = off + 12
    while p < end:
        size, n = struct.unpack('>QQ', f.read(16))
        p += 16 + n
        yield size, f.read(n)
    assert p == end, 'データの列の終わりが合わない'


def unpack(a):
    size, d = a
    d = lzma.decompress(d) if d[:6] == b'\xfd7zXZ\0' else d
    assert len(d) == size
    return d


def stream(f, off, end, ex, ahead=48):
    q = []
    for c in chunks(f, off, end):
        q.append(ex.submit(unpack, c))
        if len(q) >= ahead:
            yield q.pop(0).result()
    for r in q:
        yield r.result()


def check(path):
    """署名の CodeDirectory のハッシュを全部確かめる。(ページの数, 違う数)"""
    with open(path, 'rb') as f:
        h = f.read(0x38)
        so, sn = struct.unpack_from('<QQ', h, 0x28)
        f.seek(so)
        s = f.read(sn)
        m, _, cnt = struct.unpack_from('>III', s, 0)
        assert m == 0xfade0cc0, '署名が無い'
        cds = [struct.unpack_from('>II', s, 12 + 8 * i) for i in range(cnt)]
        bad = tot = 0
        for t, o in cds:
            if t != 0:
                continue
            ho, _, _, ncode, limit = struct.unpack_from('>IIIII', s, o + 16)
            hs, ht, _, ps = s[o + 36], s[o + 37], s[o + 38], s[o + 39]
            alg = {1: hashlib.sha1, 2: hashlib.sha256, 3: hashlib.sha256, 4: hashlib.sha384}[ht]
            f.seek(0)
            for i in range(ncode):
                d = f.read(min(1 << ps, limit - (i << ps)))
                tot += 1
                bad += alg(d).digest()[:hs] != s[o + ho + i * hs:o + ho + (i + 1) * hs]
        return tot, bad


def main(src, out):
    os.makedirs(out, exist_ok=True)
    got = []
    with open(src, 'rb') as f, cf.ProcessPoolExecutor(max(2, (os.cpu_count() or 4) - 4)) as ex:
        h = f.read(62)
        if h[:8] != b'RIDIFF10':
            sys.exit('RIDIFF10 でない')
        _, _, data, end = struct.unpack_from('<4Q', h, 0x1e)
        buf, pos, g, left = b'', 0, None, 0
        for d in stream(f, data, end, ex):
            buf += d
            while True:
                if g:
                    n = min(left, len(buf))
                    g.write(buf[:n])
                    buf, pos, left = buf[n:], pos + n, left - n
                    if left:
                        break
                    g.close()
                    g = None
                i = buf.find(MAGIC)
                if i < 0:  # 印の途中で切れているかもしれない分だけ残す
                    k = max(0, len(buf) - len(MAGIC))
                    buf, pos = buf[k:], pos + k
                    break
                if len(buf) < i + 0x200:
                    break
                mo, mc = struct.unpack_from('<II', buf, i + 16)
                so, sn = struct.unpack_from('<QQ', buf, i + 0x28)
                if not (0x100 <= mo < 0x1000 and 0 < mc < 64 and so and 0 < sn < 1 << 28 and so + sn < 1 << 33):
                    buf, pos = buf[i + 16:], pos + i + 16  # 文字列の中の印
                    continue
                buf, pos, left = buf[i:], pos + i, so + sn
                uuid = buf[0x58:0x68]
                got.append((os.path.join(out, 'part%02d' % len(got)), uuid, left))
                print('%#13x から %13d バイト  %s' % (pos, left, uuid.hex()), flush=True)
                g = open(got[-1][0], 'wb')
    if not got or left:
        sys.exit('共有キャッシュが見つからないか、途中で切れている')
    # 本体 = subcache の表のあるもの。表の位置と数は頭の 0x188、0x18c、1 つ 56 バイト (UUID、番地の差、名前の後ろ 32 バイト)
    names = {}
    for p, u, n in got:
        with open(p, 'rb') as f:
            so, sc = struct.unpack_from('<II', f.read(0x200), 0x188)
            f.seek(so)
            h = f.read(sc * 56) if 0 < sc < 100 else b''
        if h and len(h) == sc * 56:
            names[u] = 'dyld_shared_cache_arm64e'
            for i in range(sc):
                e = h[i * 56:i * 56 + 56]
                names[e[:16]] = 'dyld_shared_cache_arm64e' + e[24:56].split(b'\0')[0].decode()
    fail = 0
    for p, u, n in got:
        t, b = check(p)
        nm = names.pop(u, None)
        print('%-44s %13d バイト、署名のページ %d、違う %d' % (nm or os.path.basename(p) + ' (表に無い)', n, t, b), flush=True)
        fail += b != 0
        if nm:
            os.replace(p, os.path.join(out, nm))
        else:  # 同じ入れ物の、ほかの用の小さいキャッシュ
            os.remove(p)
    if names:
        sys.exit('足りない: %s' % ', '.join(names.values()))
    sys.exit(fail != 0)


if __name__ == '__main__':
    main(*sys.argv[1:3])
