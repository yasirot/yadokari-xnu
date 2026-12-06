#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# play.log の perf-snap / perf-snap2 (10 秒ごとの積み上げ) から、2 つの時刻の間の差を出す (アプリの起動の間に何が
# 増えたかを見る)。「名前=回数/時間ms」や「名前=回数/KB/ms」の欄を拾う。
#   python -I exp\stage3\snapdelta.py build\logs\2026-12-02-stage3\g10k\play.log 160 170 210 220
import re, sys


def snaps(path):
    out = {}
    for line in open(path, encoding='utf-8', errors='replace'):
        m = re.match(r'ydkd-xnu: perf-snap2? t=(\d+) (.*)', line)
        if not m:
            continue
        t = int(m.group(1))
        d = out.setdefault(t, {})
        for k, v in re.findall(r'(\S+?)=(\S+)', m.group(2)):
            nums = re.findall(r'[\d.]+', v)
            if nums:
                d[k] = [float(x) for x in nums]
    return out


def near(s, t):
    return min(s, key=lambda x: abs(x - t))


def main():
    s = snaps(sys.argv[1])
    ts = [int(x) for x in sys.argv[2:]]
    for a, b in zip(ts[::2], ts[1::2]):
        ta, tb = near(s, a), near(s, b)
        print('== %d → %d 秒 (記録の %d → %d)' % (a, b, ta, tb))
        da, db = s[ta], s[tb]
        rows = []
        for k in db:
            if k in da and len(da[k]) == len(db[k]):
                diff = [y - x for x, y in zip(da[k], db[k])]
                if any(abs(x) > 0 for x in diff):
                    rows.append((k, diff))
        for k, diff in rows:
            print('  %-16s %s' % (k, ' / '.join('%g' % round(x, 1) for x in diff)))


if __name__ == '__main__':
    main()
