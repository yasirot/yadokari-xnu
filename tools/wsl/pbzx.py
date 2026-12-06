#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Apple の pkg のペイロード (pbzx 形式) をほどいて、中の cpio を標準出力に書く。

pbzx の形 (ビッグエンディアン): "pbzx"、u64 フラグ、その後に「u64 フラグ、u64 長さ、長さ分のデータ」の塊が続く。
データが xz の印 (FD 37 7A 58 5A 00) で始まれば xz、そうでなければそのまま。

使い方: pbzx.py ペイロード > payload.cpio
"""
import lzma
import struct
import sys

XZ_MAGIC = b"\xfd7zXZ\x00"


def main():
    if len(sys.argv) != 2:
        sys.exit("使い方: pbzx.py ペイロード > payload.cpio")
    out = sys.stdout.buffer
    with open(sys.argv[1], "rb") as f:
        if f.read(4) != b"pbzx":
            sys.exit("pbzx ではない")
        f.read(8)
        n = 0
        while True:
            hdr = f.read(16)
            if not hdr:
                break
            if len(hdr) != 16:
                sys.exit(f"塊 {n} のヘッダが途中で切れている")
            _flags, length = struct.unpack(">QQ", hdr)
            data = f.read(length)
            if len(data) != length:
                sys.exit(f"塊 {n} が途中で切れている")
            out.write(lzma.decompress(data) if data.startswith(XZ_MAGIC) else data)
            n += 1


if __name__ == "__main__":
    main()
