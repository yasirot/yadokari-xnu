#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# 署名の照合 (パッチ 0049) の試験のために、fat の実行ファイルを arm64e と x86_64 の両方で同じように壊した写しを作る。
#   python -I tests/a64/tamper.py <元の fat> <出力のフォルダ> <名前の頭>
# できるもの (頭が cs なら cs_ok など。名前の最後が _x のものは x86_64 だけ、無いものは arm64e だけの fat でない Mach-O):
#   ok    CodeDirectory の旗に CS_HARD | CS_KILL を足しただけ (動くはず)。下の 4 つもこの旗を持つ
#   entry 入口のある 4 KB のページの 1 バイトを変えた (殺されるはず)
#   near  入口と同じ 16 KB の中の、別の 4 KB のページを変えた (arm64 は殺されるはず。x86_64 は 4 KB 単位なので、そこを踏むまで動く)
#   head  Mach-O のヘッダの後の空きを変えた (exec が失敗するはず)
#   data  __DATA 系の最初のページを変えた (殺されるはず)
#   soft  旗は足さず、near と同じ所を変えた (動くが、カーネルが不一致を記録するはず)
# 旗は署名の CMS で守られているので本物の Mac では通らない。小さな環境には AMFI が無く、CMS を見ない
import struct, sys

CS_FLAGS = 0x300  # CS_HARD | CS_KILL


def slices(b):
    magic, n = struct.unpack(">II", b[:8])
    assert magic == 0xCAFEBABE, "fat ではない"
    for i in range(n):
        cpu, sub, off, size, _ = struct.unpack(">IIIII", b[8 + 20 * i:28 + 20 * i])
        yield cpu, bytearray(b[off:off + size])


def parse(m):
    ncmds = struct.unpack("<I", m[16:20])[0]
    p = 32
    r = {"segs": {}, "entry": None, "sig": None}
    for _ in range(ncmds):
        cmd, size = struct.unpack("<II", m[p:p + 8])
        if cmd == 0x19:
            name = m[p + 8:p + 24].rstrip(b"\0").decode()
            fo, fs = struct.unpack("<QQ", m[p + 40:p + 56])
            r["segs"][name] = (fo, fs)
        elif cmd == 0x80000028:
            r["entry"] = struct.unpack("<Q", m[p + 8:p + 16])[0]
        elif cmd == 0x1D:
            r["sig"] = struct.unpack("<II", m[p + 8:p + 16])
        p += size
    r["cmds_end"] = p
    return r


def add_flags(m, sig):
    off, _ = sig
    magic, _, n = struct.unpack(">III", m[off:off + 12])
    assert magic == 0xFADE0CC0
    done = 0
    for i in range(n):
        _, bo = struct.unpack(">II", m[off + 12 + 8 * i:off + 20 + 8 * i])
        if struct.unpack(">I", m[off + bo:off + bo + 4])[0] == 0xFADE0C02:
            f = off + bo + 12
            m[f:f + 4] = struct.pack(">I", struct.unpack(">I", m[f:f + 4])[0] | CS_FLAGS)
            shift = m[off + bo + 39]
            done += 1
    assert done
    return shift


def main():
    src, out, stem = sys.argv[1:4]
    for cpu, m in slices(open(src, "rb").read()):
        arm = cpu == 0x0100000C
        suffix = "" if arm else "_x"
        info = parse(m)
        signed = bytearray(m)
        shift = add_flags(signed, info["sig"])
        entry = info["entry"]
        page = entry & ~0xFFF
        unit = entry & ~0x3FFF
        tlo, tsize = info["segs"]["__TEXT"]
        near = next(p for p in (unit + 0x1000, unit + 0x2000, unit + 0x3000, unit) if p != page and p + 0x1000 <= tlo + tsize and p >= 0x1000)
        data = next(info["segs"][s][0] for s in ("__DATA_CONST", "__AUTH_CONST", "__DATA") if s in info["segs"])
        places = {
            "ok": None,
            "entry": page + 0xFF0 if entry & 0xFFF < 0xF00 else page + 8,
            "near": near + 0x7F0,
            "head": info["cmds_end"] + 16,
            "data": data + 0xFFF,
            "soft": near + 0x7F0,
        }
        for k, at in places.items():
            v = bytearray(m if k == "soft" else signed)
            if at is not None:
                v[at] ^= 0x41
            open(f"{out}/{stem}_{k}{suffix}", "wb").write(v)
        print(f"{'arm64e' if arm else 'x86_64'}: 署名の単位 {1 << shift}、入口 {entry:#x}、" +
              "、".join(f"{k} {a:#x}" for k, a in places.items() if a is not None))


main()
