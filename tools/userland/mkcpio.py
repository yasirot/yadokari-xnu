#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""ファイルを並べて cpio (newc) の RAM ディスクを作る (arch 層の ramfs がルートに広げる)。

   python -I tools/userland/mkcpio.py <出力.cpio> 置き場所=元のファイル ... [置き場所@=リンクの先 ...]

- 置き場所=元: 元のファイルを置き場所に (実行の印は元のファイルの先頭が Mach-O か #! なら 0755、ほかは 0644)
- 置き場所@=先: シンボリックリンク
親のディレクトリと /dev は自動で作る。例 (本物の macOS の dyld を試す):
   mkcpio.py build/xnu-boot/x3.cpio sbin/launchd=mac_data/bin/echo usr/lib/dyld=mac_data/usr/lib/dyld
"""
import os
import stat
import sys

if len(sys.argv) < 3:
    sys.exit(__doc__)
out = sys.argv[1]
entries = {}


def add(path, mode, data=b""):
    path = path.strip("/")
    parts = path.split("/")
    for i in range(1, len(parts)):
        d = "/".join(parts[:i])
        entries.setdefault(d, (stat.S_IFDIR | 0o755, b""))
    entries[path] = (mode, data)


add("dev", stat.S_IFDIR | 0o755)
for arg in sys.argv[2:]:
    if "@=" in arg:
        dest, target = arg.split("@=", 1)
        add(dest, stat.S_IFLNK | 0o777, target.encode())
        continue
    dest, src = arg.split("=", 1)
    with open(src, "rb") as f:
        data = f.read()
    magic = int.from_bytes(data[:4], "little") if len(data) >= 4 else 0
    exe = magic in (0xFEEDFACF, 0xFEEDFACE, 0xBEBAFECA) or data[:2] == b"#!"
    add(dest, stat.S_IFREG | (0o755 if exe else 0o644), data)


def pad4(b):
    return b + b"\0" * (-len(b) % 4)


blob = bytearray()
ino = 1
for path in sorted(entries, key=lambda p: (p.count("/"), p)):
    mode, data = entries[path]
    name = path.encode() + b"\0"
    fields = [ino, mode, 0, 0, 2 if stat.S_ISDIR(mode) else 1, 0, len(data), 0, 0, 0, 0, len(name), 0]
    blob += pad4(b"070701" + "".join("%08X" % v for v in fields).encode() + name)
    blob += pad4(data)
    ino += 1
name = b"TRAILER!!!\0"
blob += pad4(b"070701" + "".join("%08X" % v for v in [0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, len(name), 0]).encode() + name)
with open(out, "wb") as f:
    f.write(blob)
print("cpio: %s (%d 個、%d バイト)" % (out, len(entries), len(blob)))
