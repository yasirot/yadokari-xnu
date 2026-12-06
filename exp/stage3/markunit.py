#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# play.log の印 (perf-mark) の間ごとに、perf-snap の「回数/時間」の項目の 1 回あたり (µs) を表にする。markdelta.py は差だけ
# なので、区間ごとに 1 回の重さが違うか (例: アプリを開いた直後の umap が 18 µs、ほかは 2〜4 µs) を並べて見るのに使う。
#   python -I -X utf8 exp\stage3\markunit.py build\logs\daily\<日時>\play-1.log [umap,PF-read,PF-write,PF-exec,urun,uunmap,kmap,disk]
# 出すのは 区間の秒 | hc_ms | 項目ごとに「回数 合計ms 1回µs」。umap は 回数/KB/ms、ほかは 回数/ms
import re
import sys


def load(path):
    marks = []
    cur = None
    for line in open(path, encoding='utf-8', errors='replace'):
        m = re.match(r'ydkd-xnu: perf-mark (\w+): 起動から ([\d.]+) 秒', line)
        if m:
            cur = {'name': m.group(1), 't': float(m.group(2)), 'n': 0}
            marks.append(cur)
            continue
        m = re.match(r'ydkd-xnu: perf-snap2? t=\d+ (.*)', line)
        if m and cur is not None and cur['n'] < 2:
            cur['n'] += 1
            for k, v in re.findall(r'(\S+?)=(\S+)', m.group(1)):
                nums = re.findall(r'-?[\d.]+', v)
                if nums:
                    cur[k] = [float(x) for x in nums]
    return marks


def main():
    marks = load(sys.argv[1])
    keys = (sys.argv[2] if len(sys.argv) > 2 else 'umap,PF-read,PF-write,PF-exec,urun,uunmap,disk').split(',')
    print('%-20s %6s %6s | %s' % ('区間', '秒', 'hc_ms', ' | '.join('%-24s' % (k + ' 回/ms/µs') for k in keys)))
    for a, b in zip(marks, marks[1:]):
        cols = []
        for k in keys:
            if k not in a or k not in b:
                cols.append('%-24s' % '-')
                continue
            n = b[k][0] - a[k][0]
            ms = b[k][-1] - a[k][-1]
            cols.append('%8d %6d %7.1f ' % (n, ms, ms * 1000 / n if n else 0))
        hc = b['hc_ms'][0] - a['hc_ms'][0] if 'hc_ms' in a and 'hc_ms' in b else 0
        print('%-20s %6.1f %6d | %s' % (a['name'] + '-' + b['name'], b['t'] - a['t'], hc, ' | '.join(cols)))


main()
