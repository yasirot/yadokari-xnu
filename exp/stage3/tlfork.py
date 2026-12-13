#!/usr/bin/env python3
# ydk_tl の時系列 (起動の引数 ydk_tl_name=ubench) から、ubench の fork_exit の 1 回を段に分けて中央値を出す (12-13)。
#   python -I exp/stage3/tlfork.py <console-1.log や run-guest の結果>
# 段: 親の fork の syscall (S 2 → 親の R)、fork → 子の ydkproc を付け始める (T)、付ける段 (T → X)、子が走る (X → 子の exit の S 1。
# フォルト F と syscall S の数と XNU の中の時間)、子の exit → 親の wait4 が戻る (R)、全体 (親の S 2 → wait4 の R)
import re, sys, statistics as st
sys.stdout.reconfigure(encoding='utf-8')  # python -I は PYTHONIOENCODING を見ない (cp932 の端末で µ が書けない)
ev = []
for line in open(sys.argv[1], encoding='utf-8', errors='replace'):
    m = re.match(r'ydk_tl: ([\d.]+) (-?\d+) (\S) (0x[0-9a-f]+|0) (0x[0-9a-f]+|0) t(\d+)', line.strip())
    if m:
        ev.append((float(m.group(1)), int(m.group(2)), m.group(3), int(m.group(4), 16), int(m.group(5), 16), int(m.group(6))))
if not ev:
    sys.exit('ydk_tl の行が無い')
# 親: S 2 (fork) を一番多く出した pid
from collections import Counter
forks = Counter(p for t, p, k, a, b, tid in ev if k == 'S' and a == 0x2000002)
parent = forks.most_common(1)[0][0]
by = {}
for e in ev:
    by.setdefault(e[1], []).append(e)
pe = by[parent]
rows = []
for i, (t, p, k, a, b, tid) in enumerate(pe):
    if not (k == 'S' and a == 0x2000002):
        continue
    # 親の fork が戻る R
    fr = next((x[0] for x in pe[i + 1:] if x[2] == 'R'), None)
    # 子: この時刻の後に T が初めて来る pid (親でない)
    child = None
    for q, evs in by.items():
        if q == parent:
            continue
        tt = [x for x in evs if x[2] == 'T' and x[0] >= t]
        if tt and (child is None or tt[0][0] < child[1]):
            if tt[0][0] - t < 50000:
                child = (q, tt[0][0])
    if child is None:
        continue
    ce = by[child[0]]
    tT = child[1]
    tX = next((x[0] for x in ce if x[2] == 'X' and x[0] >= tT), None)
    tE = next((x[0] for x in ce if x[2] == 'S' and x[3] == 0x2000001 and x[0] >= tT), None)
    if tX is None or tE is None:
        continue
    # 親の wait4 (S 7) の R: 子の exit の後の、親の初めての R
    tW = next((x[0] for x in pe[i + 1:] if x[2] == 'R' and x[0] >= tE), None)
    if tW is None:
        continue
    run = [x for x in ce if tX <= x[0] <= tE]
    nf = sum(1 for x in run if x[2] == 'F')
    ns = sum(1 for x in run if x[2] == 'S')
    # XNU の中: 届いた (F / S) → 次の R
    kin = 0.0
    last = None
    for x in run:
        if x[2] in 'FS':
            last = x[0]
        elif x[2] == 'R' and last is not None:
            kin += x[0] - last
            last = None
    stg = {}
    for x in ce:
        if x[2] in 'abcd' and tT <= x[0] <= tX:
            stg.setdefault(x[2], x[0])
    rows.append(dict(fork_sys=(fr - t) if fr else 0, to_T=tT - t, attach=tX - tT, child_run=tE - tX, faults=nf, syscalls=ns, child_xnu=kin,
                     exit_to_reap=tW - tE, total=tW - t, Ta=stg.get('a', tT) - tT, ab=stg.get('b', tT) - stg.get('a', tT),
                     bc=stg.get('c', tT) - stg.get('b', tT), cd=stg.get('d', tT) - stg.get('c', tT), dX=tX - stg.get('d', tT)))
if not rows:
    sys.exit('fork の回が見つからない')
print(f'{sys.argv[1]}: 親 pid {parent}、fork の回 {len(rows)} (µs の中央値)')
for k in rows[0]:
    v = [r[k] for r in rows]
    print(f'  {k:13s} {st.median(v):10.1f}   (p25 {st.quantiles(v, n=4)[0]:9.1f}, p75 {st.quantiles(v, n=4)[2]:9.1f})')
