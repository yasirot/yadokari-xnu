# SPDX-License-Identifier: MIT
"""
E12: rzscan.py の operand の取り方 (lite の文字列から) を capstone の detail と比べる。1 image のすべての関数の命令で:
  - メモリの operand: base の種類 (sp bp rip o)、index の有無、disp、大きさ
  - 読み書き: rzscan の「丸ごとの書き (2)」を detail が読み書き (3) と言うもの (kill しすぎ = 危ない向き)、
    rzscan の「読む (1)」を detail が書く (2 か 3) と言うもの (W が足りない = 危ない向き)
  - rsp を書く命令 (call ret jmp を除く) で rzscan が rsp の変化を見ないもの、rbp を書く命令で rbp の変化を見ないもの
  - メモリに触る命令 (detail の operand か、暗に rsp 以外のメモリ) を rzscan が見落としたもの
  python checkops.py <キャッシュの本体> <image の名前の末尾>
"""
import collections, os, sys

import capstone
from capstone import x86

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import dsc, rzscan


def main():
    c = dsc.Cache(sys.argv[1])
    for n, a in c.images():
        if n.endswith(sys.argv[2]):
            break
    im = dsc.Image(c, n, a)
    fs = im.func_starts()
    lite = rzscan.mk_md()
    det = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_64)
    det.detail = True
    det.skipdata = True
    bad = collections.Counter()
    ex = collections.defaultdict(list)
    total = 0
    bymn = collections.Counter()
    RSPR = {x86.X86_REG_RSP, x86.X86_REG_ESP, x86.X86_REG_SP, x86.X86_REG_SPL}
    RBPR = {x86.X86_REG_RBP, x86.X86_REG_EBP, x86.X86_REG_BP, x86.X86_REG_BPL}

    def note(k, ins, extra=""):
        bad[k] += 1
        if len(ex[k]) < 4:
            ex[k].append("%x %s %s %s" % (ins.address, ins.mnemonic, ins.op_str, extra))

    for seg, sect, sa, ss, fl in im.text_sects():
        code = c.rd(sa, ss)
        st = [x for x in fs if sa <= x < sa + ss]
        if not st or st[0] != sa:
            st = [sa] + st
        b = st + [sa + ss]
        for i in range(len(st)):
            lo, hi = b[i], b[i + 1]
            ins_l = rzscan.decode(lite, code, sa, lo, hi, [])
            tabs = rzscan.find_tables(code, sa, lo, hi, ins_l)
            if tabs:
                ins_l = rzscan.decode(lite, code, sa, lo, hi, tabs)
            byaddr = {x.a: x for x in ins_l}
            for s0, e0 in [(lo, hi)]:
                for d in det.disasm(code[s0 - sa:e0 - sa], s0):
                    L = byaddr.get(d.address)
                    if L is None or d.mnemonic == ".byte":
                        continue
                    total += 1
                    base = L.mn.split()[-1]
                    dm = [o for o in d.operands if o.type == x86.X86_OP_MEM]
                    if base in rzscan.NOACC or base.startswith("prefetch"):
                        continue
                    mine = [m for m in L.mems if not (m[0] == "o" and m[1] and m[2] == 0 and m[3] == 0)] \
                        if base in rzscan.IMPLICIT_MEM else list(L.mems)
                    if len(dm) != len(mine):
                        note("メモリの operand の数", d, "%d/%d" % (len(mine), len(dm)))
                        continue
                    for o, m in zip(dm, mine):
                        br = o.mem.base
                        kind = "sp" if br in RSPR else "bp" if br in RBPR else "rip" if br == x86.X86_REG_RIP else "o"
                        if kind != m[0]:
                            note("base", d, "%s/%s" % (m[0], kind))
                        if (o.mem.index != 0) != m[1]:
                            note("index", d)
                        if o.mem.disp != m[2] and not (kind == "o" and br == 0 and (o.mem.disp & ((1 << 64) - 1)) == (m[2] & ((1 << 64) - 1))):
                            note("disp", d, "%d/%d" % (m[2], o.mem.disp))
                        if m[3] and o.size != m[3]:
                            note("大きさ", d, "%d/%d" % (m[3], o.size))
                        if not m[3]:
                            bad["大きさ無し (kill しない)"] += 1
                        acc = o.access
                        if m[4] == 2 and acc & 1:
                            note("丸ごとの書きと見たが detail は読みも", d)
                            bymn[d.mnemonic] += 1
                        if m[4] == 1 and acc & 2:
                            note("読みと見たが detail は書き", d)
                        if m[4] == 3 and acc == 1:
                            bad["読み書きと見たが detail は読み (安全な向き)"] += 1
                        if m[4] == 3 and acc == 2:
                            bad["読み書きと見たが detail は書きだけ (安全な向き)"] += 1
                    try:
                        rr, ww = d.regs_access()
                    except capstone.CsError:
                        continue
                    ww = set(ww)
                    if L.cls == 0 and ww & RSPR and L.spe is None:
                        note("rsp を書くのに見ていない", d)
                    if L.spe is not None and L.cls == 0 and not ww & RSPR:
                        note("rsp を書かないのに変化と見た", d)
                    if ww & RBPR and L.bpe is None and not (L.spe and L.spe[0] == "leave"):
                        note("rbp を書くのに見ていない", d)
    print("命令", total)
    print("丸ごとの書きと見たが detail は読みも: 命令ごと", bymn.most_common())
    for k, v in bad.most_common():
        print("%-40s %d" % (k, v))
        for e in ex.get(k, []):
            print("    ", e)


if __name__ == "__main__":
    main()
