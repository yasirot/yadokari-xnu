#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# play.log の perf-name の行から、続き番号の印 (既定 n00、n01、…。typing-run.ps1 がページを開いた後 0.5 秒おきに入れる) の
# 間ごとに、名前の合うプロセスの CPU (ydkproc の user + kernel) の増えを出す。本物の Mac の側 (tools/perf/opentime/pagecpu.c) と
# 同じ決めで「働き終わる」時刻も出す: 50 ms 使った後、0.5 秒の増えが 50 ms を切った初めの区間の頭。
#   python -I -X utf8 exp\stage3\cpustep.py build\logs\daily\<日時>\play-1.log [名前 (既定 com.apple.WebKit.WebContent)] [印の頭 (既定 n)]
# ydkproc の時間はフォルトの往復の分 (Windows の例外の配り) を含む。Mac の側はプロセスの user + sys
import re
import sys


def main():
    path = sys.argv[1]
    name = sys.argv[2] if len(sys.argv) > 2 else 'com.apple.WebKit.WebContent'
    pre = sys.argv[3] if len(sys.argv) > 3 else 'n'
    pat = re.compile(r'^' + re.escape(pre) + r'\d+$')
    times, cpu = {}, {}
    for line in open(path, encoding='utf-8', errors='replace'):
        if line.startswith('ydkd-xnu: perf-mark '):
            p = line.split()
            m = p[2].rstrip(':')
            if pat.match(m):
                try:
                    times[m] = float(p[4])
                except (IndexError, ValueError):
                    pass
        elif line.startswith('ydkd-xnu: perf-name\t'):
            f = line.rstrip('\n').split('\t')
            if len(f) >= 13 and pat.match(f[1]) and f[2] == name:
                cpu[f[1]] = (float(f[10]), float(f[11]))
    marks = sorted(times, key=lambda m: times[m])
    if len(marks) < 2:
        sys.exit('印が足りない: %s' % ' '.join(marks))
    t0 = times[marks[0]]
    u0, k0 = cpu.get(marks[0], (0.0, 0.0))
    used, done = 0.0, None
    print('%s の CPU (ms)。印 %s から: 秒 | この区間 user / kernel | 積み上げ' % (name, marks[0]))
    for a, b in zip(marks, marks[1:]):
        ua, ka = cpu.get(a, (0.0, 0.0))
        ub, kb = cpu.get(b, (ua, ka))
        d = (ub - ua) + (kb - ka)
        used += d
        if done is None and used - d >= 50 and d < 50:
            done = times[a] - t0
        print('  %5.2f〜%5.2f | %5.0f / %5.0f | %6.0f' % (times[a] - t0, times[b] - t0, ub - ua, kb - ka, used))
    ue, ke = cpu.get(marks[-1], (u0, k0))
    print('合計 %.2f 秒 (user %.2f、kernel %.2f)。働き終わる: %s' % (
        used / 1000, (ue - u0) / 1000, (ke - k0) / 1000, ('%.2f 秒' % done) if done is not None else '区間の中では切れない'))


main()
