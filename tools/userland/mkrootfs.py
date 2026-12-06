#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""yadokari-xnu の小さなディストリの RAM ディスク (cpio の newc) を作る。arch 層の ramfs がルートに広げる
(src/xnu-arch/ramfs_ydk.c)。

   python -I tools/userland/mkrootfs.py <出力.cpio> <busybox> <busybox.links> <木のディレクトリ>

- /bin/busybox と、busybox.links (busybox の make busybox.links) の各アプレットへのシンボリックリンク
- /sbin/launchd -> ../bin/busybox (XNU が最初に実行する。busybox はこの名前ならコンソールのログインの ash になる)
- 木のディレクトリ (tools/userland/rootfs) の中身をそのまま (/etc など)。木の .links はシンボリックリンクの一覧
- 空のディレクトリ: /dev (devfs が付く)、/tmp (1777)、/root、/home、/var/tmp、/usr/bin、/usr/sbin
中身の時刻は木のファイルの時刻、作ったものは busybox の時刻。所有者はすべて root。
"""
import os
import stat
import sys

if len(sys.argv) != 5:
    sys.exit(__doc__)
OUT, BUSYBOX, LINKS, TREE = sys.argv[1:]

entries = {}  # パス (先頭の / なし) -> (mode, data, mtime)


def add(path, mode, data=b"", mtime=0):
    path = path.strip("/")
    parts = path.split("/")
    for i in range(1, len(parts)):
        d = "/".join(parts[:i])
        if d not in entries:
            entries[d] = (stat.S_IFDIR | 0o755, b"", mtime)
    entries[path] = (mode, data, mtime)


bb_mtime = int(os.path.getmtime(BUSYBOX))
with open(BUSYBOX, "rb") as f:
    add("bin/busybox", stat.S_IFREG | 0o755, f.read(), bb_mtime)
for d, m in (("dev", 0o755), ("tmp", 0o1777), ("root", 0o700), ("home", 0o755), ("var/tmp", 0o1777),
             ("usr/bin", 0o755), ("usr/sbin", 0o755)):
    add(d, stat.S_IFDIR | m, b"", bb_mtime)

with open(LINKS, encoding="utf-8") as f:
    for line in f:
        p = line.strip().strip("/")
        if not p or p == "bin/busybox":
            continue
        depth = p.count("/")
        target = "busybox" if p.startswith("bin/") and depth == 1 else "../" * depth + "bin/busybox"
        add(p, stat.S_IFLNK | 0o777, target.encode(), bb_mtime)
add("sbin/launchd", stat.S_IFLNK | 0o777, b"../bin/busybox", bb_mtime)

# 木の .links: 1 行に「置き場所 リンクの先」のシンボリックリンク (Windows の木ではリンクを持ちにくいので)
links_file = os.path.join(TREE, ".links")
if os.path.exists(links_file):
    with open(links_file, encoding="utf-8") as f:
        for line in f:
            line = line.strip()
            if line and not line.startswith("#"):
                dest, target = line.split(None, 1)
                add(dest, stat.S_IFLNK | 0o777, target.encode(), bb_mtime)

for dirpath, dirnames, filenames in os.walk(TREE):
    dirnames.sort()
    rel = os.path.relpath(dirpath, TREE).replace(os.sep, "/")
    if rel != ".":
        add(rel, stat.S_IFDIR | 0o755, b"", int(os.path.getmtime(dirpath)))
    for name in sorted(filenames):
        if rel == "." and name == ".links":
            continue
        src = os.path.join(dirpath, name)
        with open(src, "rb") as f:
            data = f.read()
        p = name if rel == "." else rel + "/" + name
        magic = int.from_bytes(data[:4], "little") if len(data) >= 4 else 0
        macho = magic in (0xFEEDFACF, 0xFEEDFACE, 0xBEBAFECA)
        if not macho and b"\0" not in data:
            data = data.replace(b"\r\n", b"\n")  # テキストだけ (Windows で書いた /etc など)
        exe = data.startswith(b"#!") or macho
        mode = 0o755 if exe else 0o644
        add(p, stat.S_IFREG | mode, data, int(os.path.getmtime(src)))


def pad4(b):
    return b + b"\0" * (-len(b) % 4)


out = bytearray()
ino = 1
# 親を子より先に (パスの順)
for path in sorted(entries, key=lambda p: (p.count("/"), p)):
    mode, data, mtime = entries[path]
    name = path.encode() + b"\0"
    nlink = 2 if stat.S_ISDIR(mode) else 1
    fields = [ino, mode, 0, 0, nlink, mtime, len(data), 0, 0, 0, 0, len(name), 0]
    out += pad4(b"070701" + "".join("%08X" % v for v in fields).encode() + name)
    out += pad4(data)
    ino += 1
name = b"TRAILER!!!\0"
out += pad4(b"070701" + "".join("%08X" % v for v in [0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, len(name), 0]).encode() + name)
with open(OUT, "wb") as f:
    f.write(out)
print("rootfs: %s (%d 個、%d バイト)" % (OUT, len(entries), len(out)))
