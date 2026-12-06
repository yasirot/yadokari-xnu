#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""実験 E7a: カーネルの窓の候補を、XNU のポインタの詰め込みの式 (手を入れていない形) に通す。

見ること (窓の番地ごと):
- 戻り: 詰めて戻したら元の番地に戻るか
- 外れたときの行き先: 上半分 (Windows のユーザーモードでは触れず、その場で落ちる) か、下半分 (静かに壊れうる)
- 本物と同じか: 窓の番地を詰めた値が、本物の Mac の番地 (窓 | 0xFFFFF00000000000) を詰めた値と同じか
- zone の見分け: (int32_t)(番地 >> 12) が負 (本物のページ) か正 (キューの番号と取り違える)

式は XNU (xnu-12377.121.6) のもの:
- osfmk/mach/vm_param.h の vm_pack_pointer / vm_unpack_pointer。ビット数 + ずらす量が 39 を超えると、詰めた最上位のビット
  から符号拡張して戻す (VMN 32+8 はビット 39、knote 42+0 はビット 41)
- osfmk/kern/zalloc.c の zone_pva_from_addr / zone_pva_to_addr / zone_pva_is_queue
"""
M64 = (1 << 64) - 1
REAL_KEXT_BASE = 0xFFFFFF7F80000000  # 本物の VM_MIN_KERNEL_AND_KEXT_ADDRESS
SPAN = 0x80000000 + 0x8000000000     # kext 2GB + カーネル 512GB

CANDIDATES = [
    ("0x500000000000 (今)", 0x500000000000),
    ("0x7F7F80000000 (上の端、下 47 ビット一致)", 0x7F7F80000000),
    ("0x0F7F80000000 (下 44 ビット一致)", 0x0F7F80000000),
]


def s64(x):
    x &= M64
    return x - (1 << 64) if x >> 63 else x


def pack_signext(addr, bits, shift):
    # !base_relative: return ptr >> shift (詰める型の幅に切られる)
    return (addr >> shift) & ((1 << bits) - 1)


def unpack_signext(packed, bits, shift):
    a = s64(packed << (64 - bits))
    a >>= 64 - bits - shift
    return a & M64


def zone_pva_from_addr(addr):
    return (s64(addr) >> 12) & 0xFFFFFFFF


def zone_pva_to_addr(pva):
    p = pva - (1 << 32) if pva >> 31 else pva
    return (p << 12) & M64


def where(a):
    return "上半分 (落ちる)" if a >> 47 else "下半分 (静かに壊れうる)"


def main():
    for name, base in CANDIDATES:
        print(f"== 窓 {name}: kext {base:#x}、カーネル {base + 0x80000000:#x}、末尾 {base + SPAN - 1:#x}")
        real_base = REAL_KEXT_BASE
        points = [("先頭", base), ("カーネルの先頭", base + 0x80000000), ("image", base + 0x80100000),
                  ("末尾", base + SPAN - 0x1000)]
        mirror = all(((p | 0xFFFFF00000000000) & M64) - real_base == p - base for _, p in points)
        print(f"   本物と下 44 ビットが一致 (本物 = 窓 | 0xFFFFF00000000000): {'はい' if mirror else 'いいえ'}")
        for label, p in points:
            real = (p - base + real_base) & M64
            cells = []
            for sname, bits, shift in (("VMN(32+8)", 32, 8), ("knote(42+0)", 42, 0)):
                pk = pack_signext(p, bits, shift)
                back = unpack_signext(pk, bits, shift)
                same = pk == pack_signext(real, bits, shift)
                cells.append(f"{sname}: {'戻る' if back == p else '外れ→' + where(back)}"
                             f"{'、本物と同じ値' if same else ''}")
            pva = zone_pva_from_addr(p)
            back = zone_pva_to_addr(pva)
            queue = (pva - (1 << 32) if pva >> 31 else pva) > 0
            same = pva == zone_pva_from_addr(real)
            cells.append(f"zone: {'キューと取り違え' if queue else 'ページ'}、"
                         f"{'戻る' if back == p else '外れ→' + where(back)}{'、本物と同じ値' if same else ''}")
            print(f"   {label:8s} {p:#016x}: " + " / ".join(cells))


if __name__ == "__main__":
    main()
