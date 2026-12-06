#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# play.log の perf-name の行 (区切りの印ごとの名前ごとの積み上げ。uproc.c の uproc_names_mark) から、2 つの印の間の差を
# 名前ごとに出す。重い順 (トラップのカーネルの ms + ydkproc の CPU) に上から。表があふれた分は「(ほか)」の行。
#   python -I -X utf8 exp\stage3\namedelta.py build\logs\daily\<日時>\play-1.log saf0 safT [行数] [main]
# main を付けると、枠 1 (主スレッド) だけの分を出す (perf-name の終わりの 6 欄。無い記録では 0): Windows のスレッドの
# user / kernel ms、トラップで止まっていた回数と ms (渡してから再開まで)、速い syscall の回数と ms (カーネルの中で待って
# いる時間を含む)。区間の壁時計からこの 4 つを引いた残りは、例外を Windows が届けるまでと、CPU を待っていた時間
import sys

COLS = ['pfr', 'pfw', 'pfx', 'int3', 'kern_ms', 'fast', 'fast_kern_ms', 'cpu_user', 'cpu_kern', 'nproc',
        'm_user', 'm_kern', 'm_trap_n', 'm_trap_ms', 'm_fast_n', 'm_fast_ms']
OLD = 10  # 前の記録の欄の数 (主スレッドの欄が無い)


def load(path):
    out = {}
    times = {}
    for line in open(path, encoding='utf-8', errors='replace'):
        if line.startswith('ydkd-xnu: perf-mark '):
            p = line.split()
            if len(p) >= 5:
                try:
                    times[p[2].rstrip(':')] = float(p[4])
                except ValueError:
                    pass
            continue
        if not line.startswith('ydkd-xnu: perf-name\t'):
            continue
        f = line.rstrip('\n').split('\t')
        if len(f) < 3 + OLD:
            continue
        v = [float(x) for x in f[3:3 + len(COLS)]]
        out.setdefault(f[1], {})[f[2]] = v + [0.0] * (len(COLS) - len(v))
    return out, times


def main():
    marks, times = load(sys.argv[1])
    a, b = sys.argv[2], sys.argv[3]
    rest = sys.argv[4:]
    mainmode = 'main' in rest
    nums = [x for x in rest if x.isdigit()]
    top = int(nums[0]) if nums else 15
    if a not in marks or b not in marks:
        sys.exit('印が無い: %s / %s (ある印: %s)' % (a, b, ' '.join(marks)))
    rows = []
    for name, vb in marks[b].items():
        va = marks[a].get(name, [0.0] * len(COLS))
        d = [y - x for x, y in zip(va, vb)]
        cost = d[4] + d[7] + d[8]  # 速い syscall の kern-ms は待っている時間を含むので入れない
        if any(d):
            rows.append((cost, name, d))
    rows.sort(reverse=True)
    wall = (times[b] - times[a]) * 1000 if a in times and b in times else 0
    if mainmode:
        print('%s → %s (%.0f ms): 名前 | 主スレッド user/kern ms | トラップ 回 ms (1 回 µs) | 速い syscall 回 ms | 残り ms' % (a, b, wall))
        for cost, name, d in rows[:top]:
            print('  %-30s %6.0f/%6.0f | %6d %7.1f (%5.1f) | %7d %8.1f | %7.0f' % (
                name, d[10], d[11], d[12], d[13], d[13] * 1000 / d[12] if d[12] else 0, d[14], d[15],
                wall - d[10] - d[11] - d[13] - d[15]))
        return
    # トラップ 1 回の µs = トラップの kern-ms ÷ (PF + int3)。区間の 1 回の重さが、どの名前のものかを見る
    print('%s → %s: 名前 | PF r/w/x | int3 | トラップ kern-ms (1 回 µs) | 速い syscall 回数 kern-ms | CPU user/kern ms | 作った数' % (a, b))
    tot = [0.0] * len(COLS)
    for cost, name, d in rows:
        tot = [x + y for x, y in zip(tot, d)]
    for cost, name, d in [(0, '(合計)', tot)] + rows[:top]:
        nt = d[0] + d[1] + d[2] + d[3]
        print('  %-30s %6d/%6d/%4d | %4d | %7.1f (%5.1f) | %7d %7.1f | %6.0f/%6.0f | %d' % (
            name, d[0], d[1], d[2], d[3], d[4], d[4] * 1000 / nt if nt else 0, d[5], d[6], d[7], d[8], d[9]))


if __name__ == '__main__':
    main()
