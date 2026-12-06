#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# ydk_strace の記録から __mac_syscall (0x200017d) を方針の名前つきで並べる: macsc.py <log> <cache> <slide> <pid,...>
import re, sys, struct, glob
log, cache, slide = sys.argv[1], sys.argv[2], int(sys.argv[3], 16)
pids = set(sys.argv[4].split(','))
files = [cache] + sorted(glob.glob(cache + '.[0-9][0-9]'))
maps = []
for p in files:
    f = open(p, 'rb'); h = f.read(0x200)
    moff, mcnt = struct.unpack_from('<II', h, 0x10); f.seek(moff)
    for i in range(mcnt):
        ad, sz, fo, mx, ini = struct.unpack_from('<QQQII', f.read(32)); maps.append((ad, sz, fo, p))
cache_s = {}
def rd(a):
    if a in cache_s: return cache_s[a]
    t = a - slide; s = '?'
    for ad, sz, fo, p in maps:
        if ad <= t < ad + sz:
            f = open(p, 'rb'); f.seek(fo + t - ad); s = f.read(40).split(b'\0')[0].decode('ascii', 'replace'); break
    cache_s[a] = s; return s
pend = {}
for line in open(log, encoding='utf-8', errors='replace'):
    m = re.match(r'strace: (\d+) 0x200017d\((0x[0-9a-f]+), (0x[0-9a-f]+), (0x[0-9a-f]+)', line)
    if m and m.group(1) in pids:
        pend[m.group(1)] = (rd(int(m.group(2), 16)), int(m.group(3), 16), m.group(4)); continue
    m = re.match(r'strace: (\d+) 0x200017d = (0x[0-9a-f]+)(.*)', line)
    if m and m.group(1) in pend:
        n, c, a = pend.pop(m.group(1))
        print(m.group(1), n, c, 'arg', a, '->', m.group(2), 'CF' if 'CF' in m.group(3) else '')
    m = re.match(r'strace: (\d+) 0x2000152\(.*', line)
    nx = re.match(r'strace: (\d+)   path "(.*)"', line)
    if nx and nx.group(1) in pids and 'noquota' in nx.group(2): print(nx.group(1), '-- stat', nx.group(2))
