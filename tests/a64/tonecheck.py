#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# YDK_AUDIO_DUMP の音 (48 kHz、2 チャンネル、float。左右は逆の符号) が、とぎれの無い正弦波かを見る: tonecheck.py <ファイル> <Hz (100 の倍数)>
# 0.1 秒以上の無音で区切った区間ごとに、480 フレーム (10 ms) ずつ正弦波を当てはめ、大きさの揺れ、当てはまらない残り、位相の飛びを出す。
# 飛びか音の抜けがあれば終了コード 1。頭と尻の 80 ms、40 ms は見ない
import array, math, statistics as st, sys
a = array.array('f')
with open(sys.argv[1], 'rb') as f:
    a.frombytes(f.read())
hz = int(sys.argv[2])
B, GAP = 480, 4800
L, R = a[0::2], a[1::2]
seg, s, e = [], None, None
for i, v in enumerate(L):
    if abs(v) > 1e-7:
        if s is None:
            s = i
        elif i - e > GAP:
            seg.append((s, e + 1))
            s = i
        e = i
if s is not None:
    seg.append((s, e + 1))
si = [math.sin(2 * math.pi * hz * i / 48000) for i in range(B)]
co = [math.cos(2 * math.pi * hz * i / 48000) for i in range(B)]
bad = not seg
print('全部で %.2f 秒、音の区間 %d 個' % (len(L) / 48000, len(seg)))
for s, e in seg:
    n = (e - s) // B
    if n < 20:
        print('  %7.2f 秒から %.3f 秒: 短い (見ない)' % (s / 48000, (e - s) / 48000))
        continue
    amp, ph, res = [], [], []
    for k in range(n):
        y = L[s + k * B:s + (k + 1) * B]
        p = 2 / B * sum(v * w for v, w in zip(y, si))
        q = 2 / B * sum(v * w for v, w in zip(y, co))
        amp.append(math.hypot(p, q))
        ph.append(math.atan2(q, p))
        res.append(math.sqrt(sum((v - p * u - q * w) ** 2 for v, u, w in zip(y, si, co)) / B))
    m = st.median(amp) or 1e-12
    res = [r / (m / math.sqrt(2)) for r in res]
    step = [math.remainder(ph[k + 1] - ph[k], 2 * math.pi) for k in range(n - 1)]
    mid = st.median(step)
    r = range(8, n - 4)
    gap = [k for k in r if abs(step[k] - mid) > 0.05 or res[k] > 0.05 or amp[k] < 0.9 * m]
    ppm = sum(step[k] for k in r) / (2 * math.pi * hz) / (len(r) * B / 48000) * 1e6
    lr = max(abs(L[i] + R[i]) for i in range(s, e))
    bad |= bool(gap)
    print('  %7.2f 秒から %.2f 秒: 大きさ %.5f、残り 中央 %.5f 最大 %.5f、左右の食い違い %.1e、速さのずれ %+.0f ppm、とぎれ %d 個%s' % (
        s / 48000, (e - s) / 48000, m, st.median(res), max(res[k] for k in r), lr, ppm, len(gap),
        ' (秒: %s)' % ', '.join('%.2f' % (k * B / 48000) for k in gap[:12]) if gap else ''))
sys.exit(1 if bad else 0)
