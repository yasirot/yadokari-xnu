#!/usr/bin/env python3
# ydk_tl の時系列 (ydk_tl_name=<名前>) の、全部のスレッドの syscall (S → R) とフォルト (F → R) の XNU の中の時間を、番号ごとに
# 合計して出す (12-13。pthread のように 1 つのプロセスの中で回る試しの内訳)。
#   python -I exp/stage3/tlsys.py <記録> [割る数 (1 回あたりにするため。既定 1)] [上位の数]
import re, sys
from collections import defaultdict
sys.stdout.reconfigure(encoding='utf-8')
div = float(sys.argv[2]) if len(sys.argv) > 2 else 1.0
top = int(sys.argv[3]) if len(sys.argv) > 3 else 20
state = {}
agg = defaultdict(lambda: [0, 0.0])
user = 0.0
t_first = t_last = None
for line in open(sys.argv[1], encoding='utf-8', errors='replace'):
    m = re.match(r'ydk_tl: ([\d.]+) (-?\d+) (\S) (0x[0-9a-f]+|0) (0x[0-9a-f]+|0) t(\d+)', line.strip())
    if not m:
        continue
    t, k, a, b, tid = float(m.group(1)), m.group(3), int(m.group(4), 16), int(m.group(5), 16), m.group(6)
    t_first = t if t_first is None else t_first
    t_last = t
    prev = state.get(tid)
    if k == 'R':
        if prev and prev[0] in 'FS':
            key = 'F%#x' % (prev[2] & 0x1f) if prev[0] == 'F' else prev[2]
            agg[key][0] += 1
            agg[key][1] += t - prev[1]
        state[tid] = ('R', t, 0)
    elif k in 'FS':
        if prev and prev[0] == 'R':
            user += t - prev[1]
        state[tid] = (k, t, a if k == 'S' else b)
print(f'{sys.argv[1]}: 区間 {t_last - t_first:.0f} µs、ゲストを走らせた時間の合計 {user / div:.1f} µs (÷{div:g})')
for key, (n, s) in sorted(agg.items(), key=lambda kv: -kv[1][1])[:top]:
    name = key if isinstance(key, str) else ({1: 'M', 2: 'U', 3: 'D'}.get(key >> 24, '?') + str(key & 0xffffff))
    print(f'  {name:8s} 回 {n / div:7.2f}  計 {s / div:8.2f} µs  1 回 {s / max(n, 1):7.2f} µs')
