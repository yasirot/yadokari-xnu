#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""ld64.lld が作った x86_64 の実行ファイルを、dyld を使わない静的な実行ファイル (LC_UNIXTHREAD) に直す。

ld64.lld は -static を実装しておらず、必ず LC_MAIN と /usr/lib/dyld の LC_LOAD_DYLINKER と MH_DYLDLINK を付ける
(internal/research/ld64-lld-static.md)。XNU は LC_MAIN か MH_DYLDLINK があれば dyld を読み込むので、そのままでは
静的なバイナリとして動かない。ここでは次のように直す。

- LC_MAIN を LC_UNIXTHREAD (x86_THREAD_STATE64。rip だけを入れる) に替える
- LC_LOAD_DYLINKER、LC_DYLD_INFO_ONLY、LC_DYLD_CHAINED_FIXUPS、LC_DYLD_EXPORTS_TRIE、LC_DYSYMTAB、
  LC_FUNCTION_STARTS、LC_DATA_IN_CODE を外す (__LINKEDIT の中身はそのまま残る)
- MH_DYLDLINK と MH_PIE を落とす (リンクした番地にそのまま置く)
- dylib に依るもの、rebase と bind が要るものは断る

ロードコマンドが増えるので、リンクのときに -headerpad で余白を取っておく (例: -headerpad 0x400)。

使い方: mkstatic.py 入力 出力
"""
import struct
import sys

MH_MAGIC_64 = 0xFEEDFACF
CPU_TYPE_X86_64 = 0x01000007
CPU_TYPE_ARM64 = 0x0100000C
MH_DYLDLINK = 0x4
MH_PIE = 0x200000
LC_SEGMENT_64 = 0x19
LC_UNIXTHREAD = 0x5
LC_MAIN = 0x80000028
LC_LOAD_DYLINKER = 0xE
LC_DYLD_INFO_ONLY = 0x80000022
LC_DYLD_INFO = 0x22
LC_DYLD_CHAINED_FIXUPS = 0x80000034
LC_DYLD_EXPORTS_TRIE = 0x80000033
LC_DYSYMTAB = 0xB
LC_FUNCTION_STARTS = 0x26
LC_DATA_IN_CODE = 0x29
DYLIB_CMDS = {0xC, 0x80000018, 0x8000001F, 0x20, 0x80000023}
DROP = {LC_LOAD_DYLINKER, LC_DYLD_INFO_ONLY, LC_DYLD_INFO, LC_DYLD_CHAINED_FIXUPS, LC_DYLD_EXPORTS_TRIE,
        LC_DYSYMTAB, LC_FUNCTION_STARTS, LC_DATA_IN_CODE}
x86_THREAD_STATE64 = 4
x86_THREAD_STATE64_COUNT = 42
TS_RIP = 16
ARM_THREAD_STATE64 = 6
ARM_THREAD_STATE64_COUNT = 68
ARM_TS_PC = 32


def die(msg):
    sys.stderr.write(f"mkstatic: {msg}\n")
    sys.exit(1)


def main():
    if len(sys.argv) != 3:
        die("使い方: mkstatic.py 入力 出力")
    d = bytearray(open(sys.argv[1], "rb").read())
    if len(d) < 32:
        die("短すぎる")
    magic, cpu, _sub, ftype, ncmds, sizeofcmds, flags, _r = struct.unpack_from("<IIIIIIII", d, 0)
    if magic != MH_MAGIC_64 or cpu not in (CPU_TYPE_X86_64, CPU_TYPE_ARM64) or ftype != 2:
        die("x86_64 か arm64 の MH_EXECUTE ではない")

    cmds = []
    off = 32
    text = None
    entryoff = None
    first_sect_off = len(d)
    for _ in range(ncmds):
        cmd, size = struct.unpack_from("<II", d, off)
        body = bytes(d[off:off + size])
        if cmd in DYLIB_CMDS:
            die("dylib に依っている")
        if cmd in (LC_DYLD_INFO_ONLY, LC_DYLD_INFO):
            ro, rs, bo, bs, wo, ws, lo, ls, eo, es = struct.unpack_from("<10I", d, off + 8)
            # 弱い定義の bind (ws) は、ほかの image と弱い記号をまとめるためのもの。dylib に依らない静的なバイナリでは
            # リンクのときに決まっているので要らない
            if rs or bs or ls:
                die("rebase か bind が要る (静的なバイナリにできない)")
        if cmd == LC_DYLD_CHAINED_FIXUPS:
            die("chained fixups がある (静的なバイナリにできない)")
        if cmd == LC_SEGMENT_64:
            segname = body[8:24].rstrip(b"\0").decode()
            vmaddr, vmsize, fileoff, filesize = struct.unpack_from("<QQQQ", body, 24)
            nsects = struct.unpack_from("<I", body, 64)[0]
            if segname == "__TEXT":
                text = (vmaddr, fileoff)
            for k in range(nsects):
                s_off = struct.unpack_from("<I", body, 72 + k * 80 + 48)[0]
                s_size = struct.unpack_from("<Q", body, 72 + k * 80 + 40)[0]
                if s_off and s_size:
                    first_sect_off = min(first_sect_off, s_off)
        if cmd == LC_MAIN:
            entryoff = struct.unpack_from("<Q", body, 8)[0]
        elif cmd not in DROP:
            cmds.append(body)
        off += size

    if text is None:
        die("__TEXT が無い")
    if entryoff is None:
        die("LC_MAIN が無い")
    if cpu == CPU_TYPE_ARM64:
        regs = [0] * 34  # x0〜x28、fp、lr、sp、pc、cpsr と詰め物
        regs[ARM_TS_PC] = text[0] + (entryoff - text[1])
        thread = struct.pack("<IIII", LC_UNIXTHREAD, 16 + 272, ARM_THREAD_STATE64, ARM_THREAD_STATE64_COUNT)
        thread += struct.pack("<34Q", *regs)
    else:
        regs = [0] * 21
        regs[TS_RIP] = text[0] + (entryoff - text[1])
        thread = struct.pack("<IIII", LC_UNIXTHREAD, 16 + 168, x86_THREAD_STATE64, x86_THREAD_STATE64_COUNT)
        thread += struct.pack("<21Q", *regs)
    cmds.append(thread)

    blob = b"".join(cmds)
    if 32 + len(blob) > first_sect_off:
        die(f"ロードコマンドが入りきらない ({32 + len(blob):#x} > {first_sect_off:#x})。-headerpad を大きくする")
    # 古いロードコマンドの範囲を 0 で埋めてから書く
    d[32:32 + sizeofcmds] = b"\0" * sizeofcmds
    d[32:32 + len(blob)] = blob
    flags &= ~(MH_DYLDLINK | MH_PIE)
    struct.pack_into("<IIIIIIII", d, 0, magic, cpu, _sub, ftype, len(cmds), len(blob), flags, _r)
    open(sys.argv[2], "wb").write(d)


if __name__ == "__main__":
    main()
