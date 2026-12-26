# SPDX-License-Identifier: MIT
# AOT のファイル (形は src/a64/aot_file.h) の 1 ページの中身を、部分ごとの大きさに分ける。
#   python -I tools/a64/aotmeta.py <a64.aot か、共有キャッシュの分の <UUID>.aot>
# a64.aot ("YA64AOTE") は表から、共有キャッシュの分 ("YA64DSC9") はページの番号の表から塊をたどる。
# 塊: 32 バイトの見出し、鍵 (a64.aot は元のページの中身 4096 バイト、共有キャッシュの分は中身のハッシュ 8 バイト)、body からブロックの帳簿、コード。
# ブロックの帳簿 (cblk): 20 バイトの見出し、map[nmap]、入口のビット [(n + 7) / 8]、rel[nrel バイト]、link[nlinkb バイト]、4 の倍数に揃える
import mmap, struct, sys, zlib

f = open(sys.argv[1], 'rb')
m = mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ)
magic, = struct.unpack_from('<Q', m, 0)
offs = []
index = 0
if magic == 0x45544f4134364159:
    seen = set()
    for s in range(1 << 19):
        h, off = struct.unpack_from('<QQ', m, 4096 + 16 * s)
        if h and off not in seen:
            seen.add(off)
            offs.append(off)
elif magic == 0x3943534434364159:
    npages, = struct.unpack_from('<I', m, 20)
    used, = struct.unpack_from('<Q', m, 48)
    offs = [i * 64 for i in struct.unpack_from('<%dI' % npages, m, 4096) if i]
    index = 4 * npages
    print('共有キャッシュの分: ページの番号の表 %.2f MB (%d ページ分)、ファイルの使っている所 %.1f MB' % (index / 2**20, npages, used / 2**20))
else:
    sys.exit('形が違う (YA64AOTE でも YA64DSC9 でもない)')
P = 0
acc = dict(hdr=0, map=0, rel=0, ent=0, pad=0, link=0, code=0, key=0, chunkhdr=0, align=0)
nrel = nlink = nent = nins = nblk = 0
zc = zt = 0
for off in offs:
    cm, size, check, nb, coff, csz, body = struct.unpack_from('<IIQIIII', m, off)
    if cm != 0x4b4e4843:
        continue
    P += 1
    acc['chunkhdr'] += 32
    acc['key'] += body - 32
    acc['code'] += csz
    p = off + body
    for b in range(nb):
        host, idx, bsz, n, nm, nr, nl, nlb, ne = struct.unpack_from('<IHHHHHHHH', m, p)
        s0 = 20 + nm + (n + 7) // 8 + nr + nlb
        s1 = (s0 + 3) & ~3
        acc['hdr'] += 20
        acc['map'] += nm
        acc['rel'] += nr
        acc['ent'] += (n + 7) // 8
        acc['pad'] += s1 - s0
        acc['link'] += nlb
        nrel += nr
        nlink += nl
        nent += ne
        nins += n
        nblk += 1
        p += s1
    # 帳簿とコードの間 (コードは 64 に揃える)、塊の終わり (16 に揃える)、次の塊まで (64 に揃える)
    acc['align'] += (coff - (p - off)) + (((size + 63) & ~63) - coff - csz)
    if P <= 2000:
        raw = bytes(m[off:off + size])
        zt += len(raw)
        zc += len(zlib.compress(raw, 6))
tot = sum(acc.values())
print('pages', P, 'blocks/page %.1f insns/page %.0f  合計 %.2f KB/page' % (nblk / P, nins / P, tot / P / 1024))
for k, v in acc.items():
    print('  %-8s %6.2f KB/page  %4.1f%%' % (k, v / P / 1024, 100.0 * v / tot))
print('  code 全部 %d バイト' % acc['code'])
print('  per block: rel %.1f バイト、link %.1f 個、ent %.1f 個' % (nrel / nblk, nlink / nblk, nent / nblk))
print('zlib -6 on 2000 pages: %.2fx' % (zt / zc))
