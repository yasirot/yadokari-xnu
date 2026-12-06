#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
#
# 生の APFS のコンテナ (区画の中身だけ。例: インストーラーの x86_64SURamDisk.dmg) を、GPT の区画 1 つのディスクの
# イメージに包む。ydkd-xnu の --disk=… で付けると disk<N>s1 が APFS の区画になり、AppleAPFSContainerScheme が付く
# (区画の無い丸ごとのディスクには付かない)。
#   python -I tools/mkgptimg.py <生の APFS> <出力.img>
# 区画は LBA 40 (20 KiB。4 KiB の境) から。大きさは 4 KiB に切り上げる。UDIF の dmg (終わりに koly) は断る
# (それは tools/mkbaseimg.sh で区画ごとに取り出す)。入力は読むだけ。
import os, struct, sys, uuid, zlib

SECTOR = 512
ENTRIES = 128
ENTRY_SIZE = 128
TABLE_SECTORS = ENTRIES * ENTRY_SIZE // SECTOR  # 32
FIRST_LBA = 40
APFS_TYPE = uuid.UUID('7C3457EF-0000-11AA-AA11-00306543ECAC')


def header(cur, backup, first_usable, last_usable, disk_guid, table_lba, table_crc):
    h = struct.pack('<8sIIIIQQQQ16sQIII', b'EFI PART', 0x00010000, 92, 0, 0, cur, backup, first_usable, last_usable,
                    disk_guid.bytes_le, table_lba, ENTRIES, ENTRY_SIZE, table_crc)
    crc = zlib.crc32(h) & 0xffffffff
    h = h[:16] + struct.pack('<I', crc) + h[20:]
    return h.ljust(SECTOR, b'\0')


def main():
    if len(sys.argv) != 3:
        sys.exit('使い方: mkgptimg.py <生の APFS> <出力.img>')
    src, out = sys.argv[1], sys.argv[2]
    size = os.path.getsize(src)
    with open(src, 'rb') as f:
        head = f.read(4096)
        f.seek(max(0, size - 512))
        tail = f.read(4)
    if tail == b'koly':
        sys.exit(f'{src} は UDIF の dmg (終わりに koly)。tools/mkbaseimg.sh を使う')
    if head[32:36] != b'NXSB':
        sys.exit(f'{src} の頭に APFS のコンテナの印 (NXSB) が無い')
    part_bytes = (size + 4095) // 4096 * 4096
    part_sectors = part_bytes // SECTOR
    last_part = FIRST_LBA + part_sectors - 1
    total = last_part + 1 + TABLE_SECTORS + 1
    last_lba = total - 1
    disk_guid, part_guid = uuid.uuid4(), uuid.uuid4()

    entry = struct.pack('<16s16sQQQ72s', APFS_TYPE.bytes_le, part_guid.bytes_le, FIRST_LBA, last_part, 0,
                        'disk image'.encode('utf-16-le').ljust(72, b'\0'))
    table = entry.ljust(ENTRIES * ENTRY_SIZE, b'\0')
    tcrc = zlib.crc32(table) & 0xffffffff

    mbr = bytearray(SECTOR)
    struct.pack_into('<B3sB3sII', mbr, 446, 0, b'\x00\x02\x00', 0xEE, b'\xff\xff\xff', 1, min(total - 1, 0xffffffff))
    mbr[510:512] = b'\x55\xaa'

    with open(out, 'wb') as o, open(src, 'rb') as f:
        o.write(mbr)
        o.write(header(1, last_lba, 34, last_lba - 33, disk_guid, 2, tcrc))
        o.write(table)
        o.write(b'\0' * ((FIRST_LBA - 2 - TABLE_SECTORS) * SECTOR))
        n = 0
        while True:
            b = f.read(8 << 20)
            if not b:
                break
            o.write(b)
            n += len(b)
        o.write(b'\0' * (part_bytes - n))
        o.write(table)
        o.write(header(last_lba, 1, 34, last_lba - 33, disk_guid, last_lba - TABLE_SECTORS, tcrc))
    print(f'{out}: {total * SECTOR} バイト (区画 1: LBA {FIRST_LBA}〜{last_part}、APFS、{size} バイトの中身)')


if __name__ == '__main__':
    main()
