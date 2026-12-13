#!/usr/bin/env python3
# ydk_tl の時系列 (ydk_tl_name=<名前>) を、プロセスごとに「ゲストのコードを走った時間 (R → 次の F/S)」「フォルトの XNU の中
# (F → R)」「syscall の XNU の中 (S → R、番号ごと)」に分け、子のプロセス (一番 S の多い pid 以外) の 1 個あたりの中央値を出す (12-13)。
#   python -I exp/stage3/tlproc.py <記録> [上位の数]
import re, sys, statistics as st
from collections import defaultdict
sys.stdout.reconfigure(encoding='utf-8')
ev = defaultdict(list)
for line in open(sys.argv[1], encoding='utf-8', errors='replace'):
    m = re.match(r'ydk_tl: ([\d.]+) (-?\d+) (\S) (0x[0-9a-f]+|0) (0x[0-9a-f]+|0) t(\d+)', line.strip())
    if m:
        ev[int(m.group(2))].append((float(m.group(1)), m.group(3), int(m.group(4), 16), int(m.group(5), 16), int(m.group(6))))
top = int(sys.argv[2]) if len(sys.argv) > 2 else 15
nsys = {p: sum(1 for e in v if e[1] == 'S') for p, v in ev.items()}
parent = max(nsys, key=nsys.get)
per = []
sysagg = defaultdict(list)
for p, v in ev.items():
    if p == parent or not any(e[1] == 'X' for e in v):
        continue
    v.sort()
    tid_state = {}  # スレッドごと: (種類, 時刻, 番号)
    d = defaultdict(float)
    cnt = defaultdict(int)
    for t, k, a, b, tid in v:
        prev = tid_state.get(tid)
        if k == 'R':
            if prev and prev[0] in 'FS':
                key = 'fault' if prev[0] == 'F' else 'sys'
                d[key] += t - prev[1]
                if prev[0] == 'S':
                    sysagg[prev[2]].append(t - prev[1])
            tid_state[tid] = ('R', t, 0)
        elif k in 'FS':
            if prev and prev[0] == 'R':
                d['user'] += t - prev[1]
            if k == 'F':
                cnt['faults'] += 1
            else:
                cnt['syscalls'] += 1
            tid_state[tid] = (k, t, a & 0xffffffff)
    life = v[-1][0] - v[0][0]
    per.append(dict(life=life, user=d['user'], fault_xnu=d['fault'], sys_xnu=d['sys'], faults=cnt['faults'], syscalls=cnt['syscalls']))
if not per:
    sys.exit('子のプロセスが無い')
print(f'{sys.argv[1]}: 親 pid {parent}、子 {len(per)} 個 (1 個あたりの中央値、µs)')
for k in per[0]:
    print(f'  {k:10s} {st.median([r[k] for r in per]):10.1f}')
print(f'syscall の番号ごと (子の全部の合計 ÷ 子の数、µs/子。上位 {top})')
rows = sorted(sysagg.items(), key=lambda kv: -sum(kv[1]))[:top]
for no, v in rows:
    cls = {1: 'M', 2: 'U', 3: 'D'}.get(no >> 24, '?')
    print(f'  {cls}{no & 0xffffff:<5d} 回 {len(v) / len(per):6.1f}/子  計 {sum(v) / len(per):8.1f}  1 回 中央 {st.median(v):7.1f}')
