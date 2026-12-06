#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
#
# ファイルを入れた FAT16 のディスクイメージ (パーティションの表の無い superfloppy) を作る。ゲストに 3 つ目の
# ディスク (play.ps1 の -ExtraDisk) として付けると、macOS が /Volumes/<ラベル> に付ける。ホストからゲストへファイルを
# 渡すため (Metal の段 1: reims の Metal の bundle の tar.gz。internal/design/metal-stage1.md)。
#   python -I tools/mkfatimg.py <出力の .img> <ラベル> <入れるファイル> <8.3 の名前 (例 REIMS.TGZ)> [<MB>]
#   python -I tools/mkfatimg.py <出力の .img> <ラベル> <ファイル>=<8.3 の名前> [<ファイル>=<8.3 の名前> ...] [<MB>]
# 長い名前 (LFN) は作らない (8.3 の名前だけ)。
import struct
import sys


def main():
    out, label = sys.argv[1:3]
    rest = sys.argv[3:]
    mb = 32
    if rest and rest[-1].isdigit():
        mb = int(rest[-1])
        rest = rest[:-1]
    if len(rest) == 2 and '=' not in rest[0]:
        pairs = [(rest[0], rest[1])]  # 前の形: <ファイル> <8.3 の名前>
    else:
        pairs = [tuple(p.rsplit('=', 1)) for p in rest]
    assert pairs and len(pairs) <= 511, '入れるファイルを 1 つ以上'
    files = []
    for src, name83 in pairs:
        base, _, ext = name83.upper().partition('.')
        assert 1 <= len(base) <= 8 and len(ext) <= 3, '8.3 の名前にする'
        files.append((name83, base, ext, open(src, 'rb').read()))
    sector, spc, reserved, nfats, root_entries = 512, 4, 1, 2, 512
    total = mb * 1024 * 1024 // sector
    root_secs = root_entries * 32 // sector
    # FAT の大きさ: 集まり (cluster) の数から決める (2 バイトずつ)
    fat_secs = 1
    while True:
        clusters = (total - reserved - nfats * fat_secs - root_secs) // spc
        need = ((clusters + 2) * 2 + sector - 1) // sector
        if need <= fat_secs:
            break
        fat_secs = need
    assert 4085 <= clusters < 65525, 'FAT16 の集まりの数にならない (大きさを変える)'
    csize = sector * spc

    img = bytearray(total * sector)
    lab = label.upper().encode('ascii')[:11].ljust(11, b' ')
    bs = bytearray(512)
    bs[0:3] = b'\xeb\x3c\x90'
    bs[3:11] = b'MSWIN4.1'
    struct.pack_into('<HBHBHHBHHHII', bs, 11, sector, spc, reserved, nfats, root_entries,
                     total if total < 65536 else 0, 0xF8, fat_secs, 32, 64, 0, total if total >= 65536 else 0)
    struct.pack_into('<BBBI', bs, 36, 0x80, 0, 0x29, 0x59444B31)
    bs[43:54] = lab
    bs[54:62] = b'FAT16   '
    bs[510:512] = b'\x55\xaa'
    img[0:512] = bs

    fat = bytearray(fat_secs * sector)
    struct.pack_into('<HH', fat, 0, 0xFFF8, 0xFFFF)
    root = (reserved + nfats * fat_secs) * sector
    first_data = (reserved + nfats * fat_secs + root_secs) * sector
    # 1 つ目の項目: ボリュームのラベル。その後にファイル (属性 0x20)。集まりは 2 から順に続けて置く
    img[root:root + 11] = lab
    img[root + 11] = 0x08
    nextc = 2
    for i, (name83, base, ext, data) in enumerate(files):
        nclus = max(1, (len(data) + csize - 1) // csize)
        assert nextc - 2 + nclus <= clusters, 'ファイルが入らない'
        for k in range(nclus):
            c = nextc + k
            struct.pack_into('<H', fat, c * 2, 0xFFFF if k == nclus - 1 else c + 1)
        ent = root + 32 * (i + 1)
        img[ent:ent + 11] = base.encode('ascii').ljust(8, b' ') + ext.encode('ascii').ljust(3, b' ')
        img[ent + 11] = 0x20
        struct.pack_into('<HI', img, ent + 26, nextc, len(data))
        off = first_data + (nextc - 2) * csize
        img[off:off + len(data)] = data
        print(f'  {name83} {len(data)} バイト (集まり {nextc} から {nclus} 個)')
        nextc += nclus
    for k in range(nfats):
        off = (reserved + k * fat_secs) * sector
        img[off:off + len(fat)] = fat
    open(out, 'wb').write(img)
    print(f'{out}: FAT16 {mb} MB、ラベル {label}、ファイル {len(files)} 個')


if __name__ == '__main__':
    main()
