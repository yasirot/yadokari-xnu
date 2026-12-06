#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
#
# kext の MH_OBJECT から GOT を除く (Apple の ld64 が kext をリンクするときにすることと同じ)。
#   python3 -I tools/wsl/kextgot.py [-H 記号]... <x86_64 の MH_OBJECT>   (その場で書き換える。-H は記号を隠す)
#
# x86_64 の Mach-O の clang は、外の変数 (カーネルの kdebug_enable など) を GOT 越しに読む
# (movq _x@GOTPCREL(%rip), %reg と X86_64_RELOC_GOT_LOAD)。カーネルの kxld は GOT を作らない (KXLD_USER_OR_GOT 0)
# ので、ld64 の -kext と同じく、命令を leaq _x(%rip), %reg に替え、再配置を X86_64_RELOC_SIGNED にする
# (GOT の中身 = 変数の番地を、lea で直接作る)。mov 以外の GOT の使い方 (X86_64_RELOC_GOT など) は止める
import struct
import sys

MH_MAGIC_64 = 0xfeedfacf
LC_SEGMENT_64 = 0x19
X86_64_RELOC_SIGNED = 1
X86_64_RELOC_GOT_LOAD = 3
X86_64_RELOC_GOT = 4


LC_SYMTAB = 0x2
N_PEXT = 0x10


def hide(b, off0, ncmds, names):
    """names の記号を private extern にする (依存する kext から見えなくする。Xcode の -exported_symbols_list に当たる)"""
    off = off0
    n = 0
    for _ in range(ncmds):
        cmd, cmdsize = struct.unpack_from("<II", b, off)
        if cmd == LC_SYMTAB:
            symoff, nsyms, stroff, _strsize = struct.unpack_from("<IIII", b, off + 8)
            for i in range(nsyms):
                e = symoff + i * 16
                strx = struct.unpack_from("<I", b, e)[0]
                end = b.index(b"\0", stroff + strx)
                if b[stroff + strx:end].decode() in names:
                    b[e + 4] |= N_PEXT
                    n += 1
        off += cmdsize
    return n


def main():
    args = sys.argv[1:]
    names = set()
    while len(args) > 1 and args[0] == "-H":
        names.add(args[1])
        args = args[2:]
    path = args[0]
    b = bytearray(open(path, "rb").read())
    magic, _cpu, _sub, ftype, ncmds, _sz, _fl, _r = struct.unpack_from("<IiiIIIII", b, 0)
    if magic != MH_MAGIC_64 or ftype != 1:
        sys.exit(f"kextgot: x86_64 の MH_OBJECT ではない: {path}")
    off = 32
    fixed = 0
    bad = []
    for _ in range(ncmds):
        cmd, cmdsize = struct.unpack_from("<II", b, off)
        if cmd == LC_SEGMENT_64:
            nsects = struct.unpack_from("<I", b, off + 64)[0]
            for k in range(nsects):
                s = off + 72 + k * 80
                sectname = b[s:s + 16].rstrip(b"\0").decode()
                sect_off, _align, reloff, nreloc = struct.unpack_from("<IIII", b, s + 48)
                for r in range(nreloc):
                    ro = reloff + r * 8
                    addr, info = struct.unpack_from("<iI", b, ro)
                    rtype = info >> 28
                    if rtype not in (X86_64_RELOC_GOT_LOAD, X86_64_RELOC_GOT):
                        continue
                    op = sect_off + addr - 2
                    if rtype == X86_64_RELOC_GOT_LOAD and b[op] == 0x8B:
                        b[op] = 0x8D  # mov r64, [rip+d] -> lea r64, [rip+d]
                        info = (info & 0x0FFFFFFF) | (X86_64_RELOC_SIGNED << 28)
                        struct.pack_into("<iI", b, ro, addr, info)
                        fixed += 1
                    else:
                        bad.append(f"{sectname}+{addr:#x} 種類 {rtype} 命令 {b[op]:#04x}")
        off += cmdsize
    if bad:
        sys.exit("kextgot: 直せない GOT の使い方: " + ", ".join(bad))
    if names:
        print(f"kextgot: 記号 {hide(b, 32, ncmds, names)} 個を隠した")
    open(path, "wb").write(b)
    print(f"kextgot: GOT の読み出し {fixed} 個を lea にした")


if __name__ == "__main__":
    main()
