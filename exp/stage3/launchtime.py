#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# アプリの起動の時間を、画面の記録 (fb-<秒>.png、scenario.ps1 -ShotEvery 2 など) から粗く取る。クリックした秒から、画面の
# PNG の大きさ (描かれた中身で変わる) が変わり始めた秒と、その後 settle 秒のあいだ変わらなくなった秒 (描き終わり) を出す。
#   python -I exp\stage3\launchtime.py build\logs\2026-12-02-stage3\g10j 160 215 265 [--settle 6] [--span 60]
import argparse, os, re


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('dir')
    ap.add_argument('clicks', nargs='+', type=int)
    ap.add_argument('--settle', type=int, default=6)
    ap.add_argument('--span', type=int, default=60)
    ap.add_argument('--tol', type=float, default=0.02, help='変わったとみなす大きさの割合')
    a = ap.parse_args()
    shots = {}
    for n in os.listdir(a.dir):
        m = re.fullmatch(r'fb-(\d+)\.png', n)
        if m:
            shots[int(m.group(1))] = os.path.getsize(os.path.join(a.dir, n))
    ts = sorted(shots)
    for c in a.clicks:
        before = [t for t in ts if t <= c]
        if not before:
            print('%d: 前の画面が無い' % c)
            continue
        base = shots[before[-1]]
        after = [t for t in ts if c < t <= c + a.span]
        start = next((t for t in after if abs(shots[t] - base) > base * a.tol), None)
        done = None
        if start is not None:
            for t in after:
                if t < start:
                    continue
                win = [u for u in after if t <= u <= t + a.settle]
                if len(win) >= 2 and win[-1] - t >= a.settle - 1 and all(abs(shots[u] - shots[t]) <= shots[t] * a.tol for u in win):
                    done = t
                    break
        seq = ' '.join('%d:%dK' % (t, shots[t] // 1024) for t in after[:20])
        print('クリック %d 秒: 変わり始め %s、描き終わり %s  | %s' % (
            c, '%+d 秒' % (start - c) if start is not None else '-', '%+d 秒' % (done - c) if done is not None else '-', seq))


if __name__ == '__main__':
    main()
