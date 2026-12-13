#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# 入力の項目 K<名前> の行 (quit-run.ps1 は開く間 0.2 秒おきに頼む) から、2 つの印の間の枠 1 (主スレッド) の状態を時刻の順に出す。
# 主スレッドが何を待って窓が遅れるかを、区間の中の流れで見る (12-08、todo の coldlaunch)。状態: user = 走っている (鎖は rsp から拾った
# もので信じない)、ok 1 = syscall で答えを待っている (鎖を信じてよい)。
#   python -I exp\stage3\ktimeline.py <play-1.log> <dyld_shared_cache_x86_64h> <印 1> <印 2> [名前 (既定 Safari)] [頭の数 (既定 5)]
import os
import re
import sys

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..', 'tools', 'perf'))
from chainsym import Cache  # noqa: E402

LINE = re.compile(r'ydkd-xnu: 鎖 ydkproc (\d+) \((.*?)\) 枠 (\d+) (\S+) kind (\d+) ok (\d) rax (\S+) rsp (\S+) 呼び出しの鎖: (.*)$')
MARK = re.compile(r'ydkd-xnu: perf-mark (\w+): 起動から ([\d.]+) 秒')


def main():
    log, cache, m1, m2 = sys.argv[1:5]
    name = sys.argv[5] if len(sys.argv) > 5 else 'Safari'
    depth = int(sys.argv[6]) if len(sys.argv) > 6 else 5
    c = Cache(cache)
    memo = {}

    def sym(a):
        if a not in memo:
            memo[a] = c.name(a) or '%#x' % a
        return memo[a]

    inside = False
    t = 0.0
    k = 0
    for ln in open(log, encoding='utf-8', errors='replace'):
        mm = MARK.search(ln)
        if mm:
            if mm.group(1) == m1:
                inside, t = True, float(mm.group(2))
                print('== %s (%.2f 秒)' % (m1, t))
            elif inside and mm.group(1) == m2:
                print('== %s (%.2f 秒、%.2f 秒後)' % (m2, float(mm.group(2)), float(mm.group(2)) - t))
                return
            continue
        if not inside:
            continue
        m = LINE.search(ln)
        if not m or m.group(2) != name or m.group(3) != '1':
            continue
        k += 1
        frames = [int(x, 16) for x in m.group(9).split()][:depth]
        state = '待つ ' if m.group(6) == '1' else '走る '
        print('  K%-3d %s%s rax %-6s %s' % (k, state, m.group(4), m.group(7), ' <- '.join(sym(a) for a in frames)))


main()
