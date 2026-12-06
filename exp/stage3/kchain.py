#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# 入力の項目 K<名前> の行 (uproc.c の uproc_chain_dump: 枠ごとの状態とユーザーの呼び出しの鎖) をまとめる。信じてよい行
# (ok 1 = syscall で渡して答えを待っている枠) だけを、プロセスの名前と鎖の頭の数個 (記号) で数え、多い順に出す。
#   python -I exp\stage3\kchain.py <play-1.log> <dyld_shared_cache_x86_64h> [頭の数 4] [名前の前方一致]...
# 記号は tools/perf/chainsym.py の Cache で引く (共有キャッシュの外の番地はそのまま)。
import collections
import os
import re
import sys

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..', 'tools', 'perf'))
from chainsym import Cache  # noqa: E402

LINE = re.compile(r'ydkd-xnu: 鎖 ydkproc (\d+) \((.*?)\) 枠 (\d+) (\S+) kind (\d+) ok (\d) rax (\S+) rsp (\S+) 呼び出しの鎖: (.*)$')


def main():
    log, cache = sys.argv[1], sys.argv[2]
    depth = int(sys.argv[3]) if len(sys.argv) > 3 and sys.argv[3].isdigit() else 4
    want = [w for w in sys.argv[3:] if not w.isdigit()]
    c = Cache(cache)
    memo = {}

    def sym(a):
        if a not in memo:
            memo[a] = c.name(a) or '%#x' % a
        return memo[a]

    groups = collections.Counter()
    bad = collections.Counter()
    for ln in open(log, encoding='utf-8', errors='replace'):
        m = LINE.search(ln)
        if not m:
            continue
        name = m.group(2)
        if want and not any(name.startswith(w) for w in want):
            continue
        if m.group(6) != '1':
            bad[name] += 1
            continue
        frames = [int(x, 16) for x in m.group(9).split()][:depth]
        key = (name, m.group(7), ' <- '.join(sym(a) for a in frames))
        groups[key] += 1
    cur = None
    for (name, rax, chain), n in sorted(groups.items(), key=lambda kv: (kv[0][0], -kv[1])):
        if name != cur:
            cur = name
            print('== %s (信じない行 %d)' % (name, bad[name]))
        print('  %5d  rax %s  %s' % (n, rax, chain))


if __name__ == '__main__':
    main()
