#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# YDK_SLOWTRAP=<名前> の起動の play.log から、遅い取り決め (トラップはカーネルの中が 100 µs 超、umap / uunmap は 100 µs 超) を
# 区切りの印ごと (行の「<印> の前」= その印の前の区間) に、種類と時間の帯でまとめる。番地は 4 GB ごとの塊でも数える
# (共有キャッシュは 0x7ff8xxxxxxxx、Cryptex の dylib などは低い番地)。12-08、todo の coldlaunch。
#   python -I -X utf8 exp\stage3\slowtrap.py build\logs\daily\<日時>\play-1.log [印 (既定 w1,w2)] [番地の塊の行数 (既定 8)]
import re
import sys
from collections import defaultdict

path = sys.argv[1]
labels = (sys.argv[2] if len(sys.argv) > 2 else 'w1,w2').split(',')
top = int(sys.argv[3]) if len(sys.argv) > 3 else 8
TRAP = re.compile(r'遅い トラップ \((\S+) の前 [\d.]+ ms\) upid (-?\d+) 枠 (\d+) 種類 (\S+) 番地 (0x[0-9a-f]+) rip (0x[0-9a-f]+): '
                  r'カーネル (\d+) µs、渡すまで (\d+) µs')
MAP = re.compile(r'遅い (umap|uunmap) \((\S+) の前 [\d.]+ ms\) upid (-?\d+) 番地 (0x[0-9a-f]+) 長さ (0x[0-9a-f]+): (\d+) µs、道 (0x[0-9a-f]+)、'
                 r'CPU (\d+) µs、Windows の中 (\d+) µs')
DEN = re.compile(r'遅い取り決めの分母 \((\S+) まで、[^)]*\): umap (\d+) 回 / ([\d.]+) ms、uunmap (\d+) 回 / ([\d.]+) ms')
BANDS = [(100, 300), (300, 1000), (1000, 3000), (3000, 10000), (10000, 1 << 62)]

traps = defaultdict(list)   # 印 → [(種類, µs, 番地, rip, 枠)]
maps = defaultdict(list)    # 印 → [(umap|uunmap, µs, Windows の中 µs, 道)]
den = {}
for line in open(path, encoding='utf-8', errors='replace'):
    m = TRAP.search(line)
    if m:
        traps[m.group(1)].append((m.group(4), int(m.group(7)), int(m.group(5), 16), int(m.group(6), 16), int(m.group(3))))
        continue
    m = MAP.search(line)
    if m:
        maps[m.group(2)].append((m.group(1), int(m.group(6)), int(m.group(9)), m.group(7)))
        continue
    m = DEN.search(line)
    if m:
        den[m.group(1)] = (int(m.group(2)), float(m.group(3)), int(m.group(4)), float(m.group(5)))

for lb in labels:
    t = traps.get(lb, [])
    print('== %s の前の区間: 遅いトラップ %d 回 / %.1f ms (うち主スレッド = 枠 1: %d 回 / %.1f ms)' % (
        lb, len(t), sum(x[1] for x in t) / 1000, sum(1 for x in t if x[4] == 1), sum(x[1] for x in t if x[4] == 1) / 1000))
    kinds = defaultdict(list)
    for x in t:
        kinds[x[0]].append(x)
    for k, xs in sorted(kinds.items(), key=lambda kv: -sum(x[1] for x in kv[1])):
        bands = ' '.join('%d-%s:%d' % (a, '' if b > 1e9 else b, sum(1 for x in xs if a <= x[1] < b)) for a, b in BANDS)
        print('  %-10s %6d 回 %9.1f ms  (帯 µs %s)' % (k, len(xs), sum(x[1] for x in xs) / 1000, bands))
    blk = defaultdict(lambda: [0, 0])
    for x in t:
        b = blk[(x[0], x[2] >> 32)]
        b[0] += 1
        b[1] += x[1]
    print('  番地の 4 GB の塊 (種類、塊の頭、回数、ms):')
    for (k, hi), (n, us) in sorted(blk.items(), key=lambda kv: -kv[1][1])[:top]:
        print('    %-10s 0x%04x_xxxxxxxx %6d 回 %8.1f ms' % (k, hi, n, us / 1000))
    mp = maps.get(lb, [])
    for kind in ('umap', 'uunmap'):
        xs = [x for x in mp if x[0] == kind]
        if xs:
            print('  遅い %-6s %5d 回 / %.1f ms (Windows の中 %.1f ms)' % (kind, len(xs), sum(x[1] for x in xs) / 1000, sum(x[2] for x in xs) / 1000))
