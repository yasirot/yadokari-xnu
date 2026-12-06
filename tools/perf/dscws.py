#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""共有キャッシュの影の触った量のビット表 (ydkd-xnu の YDK_DSCWS=1、YDK_DSCWS_OUT の dscws-<UUID>-<名前>.bin) を読む。

    python -I tools/perf/dscws.py <dscws-....bin> [--units 4,64,256,2048,65536] [--now] [--blocks 256]
    python -I tools/perf/dscws.py <dscws-....bin> --runs 64,256 --unit 2048 --gap 0,1,3   (ビューの本数)

mapping ごとに、粒 (KB。mapping の頭から) ごとの印のある粒の数と MB を出す。--now は「今」(W でなめた時に生きていた
ydkproc の分)、既定は「今まで」。--blocks K は K KB の粒で印のある粒の一覧 (mapping の番地からの位置) を出す
(前の起動で埋めた塊の一覧の元)。形は src/ydkd-xnu/shadow.c の ws_dump。
"""
import argparse
import struct
import sys


def load(path):
    with open(path, 'rb') as f:
        b = f.read()
    if b[:8] != b'YDKDSCWS':
        sys.exit(f'{path}: YDKDSCWS で始まらない')
    ver, nmaps = struct.unpack_from('<II', b, 8)
    if ver != 1:
        sys.exit(f'{path}: 版 {ver} は読めない')
    o = 16
    maps = []
    for _ in range(nmaps):
        addr, size, foff, kind, prot = struct.unpack_from('<QQQII', b, o)
        maps.append(dict(addr=addr, size=size, foff=foff, kind=kind, prot=prot))
        o += 32
    npg = struct.unpack_from('<QQ', b, o)
    o += 16
    bm = {}
    for k in range(2):
        nw = (npg[k] + 31) >> 5
        if not npg[k]:
            bm[k] = (b'', b'')
            continue
        cum = b[o:o + nw * 4]
        o += nw * 4
        now = b[o:o + nw * 4]
        o += nw * 4
        bm[k] = (cum, now)
    return maps, npg, bm


def bit(buf, p):
    return (buf[p >> 3] >> (p & 7)) & 1


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('path')
    ap.add_argument('--units', default='4,64,256,2048,65536', help='粒 (KB) のカンマ区切り')
    ap.add_argument('--now', action='store_true', help='「今」を数える (既定は「今まで」)')
    ap.add_argument('--blocks', type=int, default=0, help='この粒 (KB) で印のある粒の一覧を出す')
    ap.add_argument('--runs', default='', help='粒 (KB) のカンマ区切り: 印のある粒の続いた並びの本数 (64MB の単位ごと)')
    ap.add_argument('--unit', type=int, default=65536, help='--runs の単位 (KB。arch 層の遅延の置きの単位)')
    ap.add_argument('--gap', default='0,1,2,3', help='--runs で、間のこの粒数までの空きも埋めた時を出す')
    a = ap.parse_args()
    if a.runs:
        runs(a)
        return
    maps, npg, bm = load(a.path)
    units = [int(x) for x in a.units.split(',')]
    tot = [0] * len(units)
    which = 1 if a.now else 0
    print(f'{a.path}: {"今" if a.now else "今まで"}')
    for m in maps:
        buf = bm[m['kind']][which]
        p0, n = m['foff'] >> 12, m['size'] >> 12
        pages = [p0 + i for i in range(n) if bit(buf, p0 + i)]
        name = '__DATA_CONST' if m['kind'] else ('r-x' if m['prot'] & 4 else 'r--')
        cols = []
        for j, u in enumerate(units):
            upg = max(1, u // 4)
            c = len({(p - p0) // upg for p in pages})
            mb = c * upg * 4 / 1024
            tot[j] += mb
            cols.append(f'{u}KB {mb:.1f}')
        print(f'  {name:12} {m["addr"]:#x} ({m["size"] >> 20} MB): ' + '、'.join(cols) + ' MB')
        if a.blocks:
            upg = max(1, a.blocks // 4)
            bl = sorted({(p - p0) // upg for p in pages})
            print('    ' + ' '.join(f'+{x * a.blocks * 1024:#x}' for x in bl) if bl else '    (無し)')
    print('  合計: ' + '、'.join(f'{u}KB {t:.1f}' for u, t in zip(units, tot)) + ' MB')


def runs(a):
    """埋まった粒の上にだけビューを置く形の、単位 (--unit、mapping の頭から) ごとのビューの本数。空きを埋めると減る"""
    maps, npg, bm = load(a.path)
    which = 1 if a.now else 0
    print(f'{a.path}: {"今" if a.now else "今まで"} (ビューの本数 = {a.unit}KB の単位ごとの、埋まった粒の続いた並び)')
    for u in [int(x) for x in a.runs.split(',')]:
        upg = max(1, u // 4)
        per_unit = (a.unit // 4) // upg
        for gap in [int(x) for x in a.gap.split(',')]:
            total_runs, total_blk, unit_runs = 0, 0, []
            for m in maps:
                buf = bm[m['kind']][which]
                p0, n = m['foff'] >> 12, m['size'] >> 12
                nb = (n + upg - 1) // upg
                filled = [any(bit(buf, p0 + i) for i in range(b * upg, min(n, (b + 1) * upg))) for b in range(nb)]
                for us in range(0, nb, per_unit):
                    seg = filled[us:us + per_unit]
                    # 間の gap 粒以下の空きを埋める
                    f = list(seg)
                    last = None
                    for i, v in enumerate(seg):
                        if v:
                            if last is not None and 0 < i - last - 1 <= gap:
                                for j in range(last + 1, i):
                                    f[j] = True
                            last = i
                    r = sum(1 for i, v in enumerate(f) if v and (i == 0 or not f[i - 1]))
                    if any(seg):
                        unit_runs.append(r)
                    total_runs += r
                    total_blk += sum(f)
            unit_runs.sort()
            med = unit_runs[len(unit_runs) // 2] if unit_runs else 0
            mx = unit_runs[-1] if unit_runs else 0
            mb = total_blk * upg * 4 / 1024
            print(f'  粒 {u}KB、空き {gap} 粒まで埋める: 埋める {mb:.1f} MB、ビュー 計 {total_runs} 本、'
                  f'単位 {len(unit_runs)} 個 (1 単位の中央値 {med} 本、最大 {mx} 本)')


if __name__ == '__main__':
    main()

