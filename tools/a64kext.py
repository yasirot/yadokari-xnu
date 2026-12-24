#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
#
# arm64e の kext を、x86_64 の XNU が読める「外枠」の kext にする (internal/design/arm64.md の「arm64 だけの kext」)。
#
# 外枠は x86_64 の MH_OBJECT (カーネルの kxld がリンクする。パッチ 0008)。中身:
#   - arm64e の image (セグメントを vm の位置に並べたもの。データとして __DATA,__a64k_img に置く)
#   - image の中のポインタの直し (fixup) の表。rebase は image の中の位置、bind は取り込む記号の番号
#   - 取り込む記号ごとの x86_64 の欄 (__DATA,__a64k_imp)。kxld がカーネルと依存先の kext の記号で埋める。
#     arm64 にしか無い記号もあるので、どれも弱い参照 (N_WEAK_REF) にする。無ければ kxld が「無い」印の番地を入れる
#   - kmod_info と、x86_64 の入口 4 つ (start、stop、C++ の初期化と後始末)。入口はカーネルの arch 層
#     (src/xnu-arch/a64k_ydk.c の ydk_a64k_*) へ、この kext の記述 (desc) を添えて飛ぶだけ
# arm64 のコードは arch 層の変換器が動かす。arm64 のコードが image の外の番地へ飛べば、それは x86_64 の関数として呼ぶ。
#
#   python3 -I tools/a64kext.py -o <出力.kext> <arm64e の kext のディレクトリ>
#       Apple の kext (MH_KEXT_BUNDLE、chained fixups の ARM64E_KERNEL 形式)
#   python3 -I tools/a64kext.py -o <出力.kext> -O <arm64e の .o> -p <Info.plist> -s <開始の関数> -t <終わりの関数>
#       自作の試験 kext。ld64.lld は arm64e の署名付きポインタを結べないので、オブジェクトをここで並べて結ぶ
import argparse
import json
import os
import plistlib
import shutil
import struct
import sys

CPU_ARM64 = 0x0100000C
CPU_X86_64 = 0x01000007
MH_OBJECT, MH_KEXT_BUNDLE = 1, 11
LC_SEGMENT_64, LC_SYMTAB, LC_DYSYMTAB, LC_BUILD_VERSION = 0x19, 0x2, 0xB, 0x32
LC_DYLD_CHAINED_FIXUPS = 0x80000034
FIX_REBASE, FIX_BIND, FIX_BIND_ALT = 0, 1, 2  # FIX_BIND_ALT: 候補の取り込みを順に試し、無ければ kext の中の代わり (Graft の取り込み)
DESC_MAGIC = 0x4B343641  # 'A64K'
DESC_VERSION = 2
DESC_SIZE = 192
AOT_MAGIC = 0x31544F414B343641  # 'A64KAOT1'
KMOD_SIZE = 196  # kmod_info_t (#pragma pack(4))
KMOD_START, KMOD_STOP = 0xB4, 0xBC


def die(msg):
    sys.exit("a64kext: " + msg)


def align(v, a):
    return (v + a - 1) & ~(a - 1)


class Image:
    """変換器に渡す形: image の中身、直しの表、取り込む記号、初期化と後始末の関数、start と stop"""

    def __init__(self):
        self.data = bytearray()
        self.fix = []      # (位置, 種類, 取り込みの番号, 値)。rebase の値は image の中の位置、bind の値は足す数
        self.imports = []  # 名前
        self.inits = []
        self.terms = []
        self.start = None
        self.stop = None
        self.syms = []  # (image の中の位置, 名前): 定義した記号 (vtable の枠の名前に使う)
        self.alts = []  # FIX_BIND_ALT の候補: (取り込みの番号の並び, 代わりの image の中の位置 か None)
        self.graft = None  # Graft の manifest (__DATA,__graft) を読んだもの
        self.graft_libs = []
        self.code = []  # 命令のセクション (番地, 大きさ)
        self.stubs = []  # 取り込みの関数への飛び石のセクション (__auth_stubs など。番地, 大きさ)
        self.sret = set()  # 構造体を x8 で返す取り込み (呼ぶ所から見つけたもの。find_sret)
        self.divs = {}  # 署名付きの直しの位置 → 区別の値 (vtable の枠の印。別の kext が名前の無い枠を探すのに使う)
        self.exports = []  # (image の中の位置, 名前): 外に見える記号 (別の arm64 の kext が取り込む。外枠は _a64k. を付けて書き出す)

    def imp(self, name):
        if name not in self.imports:
            self.imports.append(name)
        return self.imports.index(name)


def rd_cstr(b, off):
    return b[off:b.index(b"\0", off)].decode()


def load_cmds(m):
    magic, ct, cs, ft, ncmds, sz, fl = struct.unpack_from("<IIIIIII", m, 0)
    if magic != 0xFEEDFACF:
        die("64 ビットの Mach-O ではない")
    o, cmds = 32, []
    for _ in range(ncmds):
        cmd, csz = struct.unpack_from("<II", m, o)
        cmds.append((cmd, o, csz))
        o += csz
    return ct, ft, cmds


def sections_of(m, o):
    """LC_SEGMENT_64 の区画: (segname, sectname, addr, size, offset, align, reloff, nreloc, flags)"""
    nsect = struct.unpack_from("<I", m, o + 64)[0]
    out = []
    for k in range(nsect):
        so = o + 72 + k * 80
        sn = m[so:so + 16].split(b"\0")[0].decode()
        gn = m[so + 16:so + 32].split(b"\0")[0].decode()
        a, s, fo, al, ro, nr, fl = struct.unpack_from("<QQIIIII", m, so + 32)
        out.append(dict(seg=gn, sect=sn, addr=a, size=s, off=fo, align=al, reloff=ro, nreloc=nr, flags=fl))
    return out


def symbols_of(m, cmds):
    for cmd, o, _ in cmds:
        if cmd == LC_SYMTAB:
            symoff, nsyms, stroff, strsize = struct.unpack_from("<IIII", m, o + 8)
            out = []
            for i in range(nsyms):
                sx, ty, sect, desc, val = struct.unpack_from("<IBBHQ", m, symoff + i * 16)
                out.append(dict(name=rd_cstr(m, stroff + sx), type=ty, sect=sect, desc=desc, value=val))
            return out
    return []


# ---------- 入口 1: Apple の kext (MH_KEXT_BUNDLE、chained fixups) ----------

def from_kext_bundle(m):
    ct, ft, cmds = load_cmds(m)
    if ct != CPU_ARM64 or ft != MH_KEXT_BUNDLE:
        die("arm64 の kext (MH_KEXT_BUNDLE) ではない")
    img = Image()
    segs, sects, cf = [], [], None
    for cmd, o, _ in cmds:
        if cmd == LC_SEGMENT_64:
            name = m[o + 8:o + 24].split(b"\0")[0].decode()
            vm, vs, fo, fs = struct.unpack_from("<QQQQ", m, o + 24)
            segs.append((name, vm, vs, fo, fs))
            sects += sections_of(m, o)
        elif cmd == LC_DYLD_CHAINED_FIXUPS:
            cf = struct.unpack_from("<II", m, o + 8)
    if cf is None:
        die("LC_DYLD_CHAINED_FIXUPS が無い")
    if any(s[1] != 0 for s in segs[:1]):
        die("最初のセグメントが 0 から始まらない")
    end = max(vm + vs for name, vm, vs, fo, fs in segs if name != "__LINKEDIT")
    img.data = bytearray(end)
    for name, vm, vs, fo, fs in segs:
        if name != "__LINKEDIT":
            img.data[vm:vm + fs] = m[fo:fo + fs]

    def vm2file(a):
        for name, vm, vs, fo, fs in segs:
            if vm <= a < vm + fs:
                return a - vm + fo
        die("番地 %#x がファイルに無い" % a)

    fo = cf[0]
    ver, starts_off, imp_off, sym_off, imp_cnt, imp_fmt, sym_fmt = struct.unpack_from("<IIIIIII", m, fo)
    if imp_fmt != 1 or sym_fmt != 0:
        die("取り込みの形 %d / 名前の形 %d は知らない" % (imp_fmt, sym_fmt))
    for i in range(imp_cnt):
        v = struct.unpack_from("<I", m, fo + imp_off + i * 4)[0]
        img.imports.append(rd_cstr(m, fo + sym_off + (v >> 9)))
    so = fo + starts_off
    nseg = struct.unpack_from("<I", m, so)[0]
    for s in range(nseg):
        sio = struct.unpack_from("<I", m, so + 4 + s * 4)[0]
        if not sio:
            continue
        q = so + sio
        size, page_size, pfmt, seg_off, max_valid, page_count = struct.unpack_from("<IHHQIH", m, q)
        if pfmt != 7:
            die("ポインタの形 %d は知らない (ARM64E_KERNEL の 7 だけ)" % pfmt)
        for pg in range(page_count):
            ps = struct.unpack_from("<H", m, q + 22 + pg * 2)[0]
            if ps == 0xFFFF:
                continue
            if ps & 0x8000:
                die("1 ページに鎖が複数ある形は知らない")
            a = seg_off + pg * page_size + ps
            while True:
                v = struct.unpack_from("<Q", m, vm2file(a))[0]
                auth, bind = v >> 63, (v >> 62) & 1
                if auth:
                    img.divs[a] = (v >> 32) & 0xFFFF
                if bind:
                    add = 0 if auth else ((v >> 32) & 0x7FFFF)
                    if add & 0x40000:
                        add -= 0x80000
                    img.fix.append((a, FIX_BIND, v & 0xFFFF, add))
                else:
                    tgt = (v & 0xFFFFFFFF) if auth else (v & 0x7FFFFFFFFFF)
                    img.fix.append((a, FIX_REBASE, 0, tgt))
                struct.pack_into("<Q", img.data, a, 0)
                nxt = (v >> 51) & 0x7FF
                if not nxt:
                    break
                a += nxt * 4
    rebase_at = {f[0]: f[3] for f in img.fix if f[1] == FIX_REBASE}
    for s in sects:
        t = s["flags"] & 0xFF
        if t in (9, 0xA):
            for a in range(s["addr"], s["addr"] + s["size"], 8):
                if a not in rebase_at:
                    die("%s の %#x に rebase が無い" % (s["sect"], a))
                (img.inits if t == 9 else img.terms).append(rebase_at[a])
    allsyms = symbols_of(m, cmds)
    img.syms = [(x["value"], x["name"]) for x in allsyms if x["type"] & 0x0E == 0x0E and not x["type"] & 0xE0]
    # 外に見える記号と、C++ の名前のローカルの記号 (vtable の枠の関数。別の kext のクラスが親の枠として結ぶ)
    img.exports = [(x["value"], x["name"]) for x in allsyms if x["type"] & 0x0E == 0x0E and not x["type"] & 0xE0
                   and ((x["type"] & 0x01 and not x["type"] & 0x10) or x["name"].startswith("__Z"))]
    km = [x for x in allsyms if x["name"] == "_kmod_info" and x["type"] & 0x0E == 0x0E]
    if not km:
        die("_kmod_info が無い")
    k = km[0]["value"]
    img.start, img.stop = rebase_at.get(k + KMOD_START), rebase_at.get(k + KMOD_STOP)
    if img.start is None:
        die("kmod_info の start が無い")
    for s in sects:
        if s["flags"] & 0xFF == 8 or s["sect"] in ("__auth_stubs", "__stubs"):
            img.stubs.append((s["addr"], s["size"]))
        elif s["flags"] & 0x80000000:
            img.code.append((s["addr"], s["size"]))
    for s in sects:
        if s["seg"] == "__DATA" and s["sect"] == "__graft":
            img.graft = read_graft(bytes(img.data[s["addr"]:s["addr"] + s["size"]]))
    return img


def find_sret(img):
    """
    構造体を返す取り込みの関数を、呼ぶ所から見つける。arm64 は大きい構造体の戻り値の置き場所を x8 で渡し (呼ぶ側が直前に
    x8 をスタックの番地にする)、x86_64 は隠れた第 1 引数で渡すので、実行時に引数をずらす (a64k の sret)。型は kext の
    dSYM にしか無く、KDK にも無い kext がある (IOSurface など) ので、呼ぶ所の形で決める: 取り込みの飛び石を bl で呼ぶ所の
    うち半分を超える所で、直前 (8 命令以内) に x8 を sp か x29 からの番地にして、その後 x8 を読み書きしていないもの
    """
    fixat = {f[0]: f for f in img.fix}

    def u32(a):
        return struct.unpack_from("<I", img.data, a)[0]

    def adrp(w, pc):
        imm = ((w >> 29) & 3) | (((w >> 5) & 0x7FFFF) << 2)
        if imm & 0x100000:
            imm -= 0x200000
        return (pc & ~0xFFF) + (imm << 12)

    stub_imps = {}
    for a0, sz in img.stubs:
        for a in range(a0, a0 + sz - 12, 4):
            w0, w1, w2 = u32(a), u32(a + 4), u32(a + 8)
            if w0 & 0x9F00001F != 0x90000011 or w1 & 0xFFC003FF != 0x91000231:  # adrp x17; add x17, x17, #off
                continue
            got = adrp(w0, a) + ((w1 >> 10) & 0xFFF)
            f = fixat.get(got)
            if not f:
                continue
            if f[1] == FIX_BIND:
                stub_imps[a] = [img.imports[f[2]]]
            elif f[1] == FIX_BIND_ALT:
                stub_imps[a] = [img.imports[i] for i in img.alts[f[2]][0]]
    votes = {}
    for a0, sz in img.code:
        for a in range(a0, a0 + sz, 4):
            w = u32(a)
            if w & 0xFC000000 != 0x94000000:
                continue
            off = w & 0x3FFFFFF
            tgt = a + ((off - (1 << 26)) if off & (1 << 25) else off) * 4
            if tgt not in stub_imps:
                continue
            hit = False
            for k in range(1, 9):
                p = a - 4 * k
                if p < a0:
                    break
                v = u32(p)
                if v & 0xFF8003FF in (0x910003E8, 0x910003A8, 0xD10003A8):  # add x8, sp|x29, #i / sub x8, x29, #i
                    hit = True
                    break
                if v & 0xFC000000 in (0x94000000, 0x14000000) or v & 0xFFFFFC1F == 0xD63F0000 or \
                        (v & 31) == 8 or ((v >> 5) & 31) == 8 or ((v >> 16) & 31) == 8:
                    break  # 呼び出しか飛び先、または x8 を使う命令: そこで見るのをやめる
            for n in stub_imps[tgt]:
                h, c = votes.get(n, (0, 0))
                votes[n] = (h + hit, c + 1)
    img.sret = {n for n, (h, c) in votes.items() if h * 2 > c}
    if img.sret:
        print("a64kext: 構造体を x8 で返す取り込み (呼ぶ所の形から) %d: %s" % (len(img.sret), " ".join(sorted(img.sret)[:8])))


# ---------- Graft の consumer (ref/reims-vgpu/guest/graft/docs/manifest.md の版 5) ----------
# Graft は arm64 のゲストで、kext (consumer) が __DATA,__graft の manifest に書いた取り込みを実行時に結ぶ kext。この道具は同じ
# manifest を読んで、Graft の代わりに読み込みの時に結ぶ (kxld と変換器が解く)。どの consumer にも同じに効く:
#   - sites: consumer の中で取り込みを指す場所 (ビルドは manifest の後ろの placeholder を指させている)。候補の名前を順に試し
#     (FIX_BIND_ALT)、どれも無ければ consumer の中の代わり (fallback)
#   - vtables と fills: システムの kext のクラスを継ぐ consumer のクラスの vtable のうち、上書きしない枠。親の本物の関数を結ぶ
#   - libraries: 依存に足す (OSBundleLibraries)
#   - synthClasses (親の vtable が版で変わるクラスを実行時に組む): まだ扱わない (名前を出す)
GRAFT_TABLES = ["strings", "libraries", "imports", "candidates", "sites", "classes", "slots", "vtables", "overrides", "segments",
                "fills", "selectors", "synthOverrides", "synthClasses"]


def read_graft(m):
    magic, ver, size, hs = struct.unpack_from("<IIII", m, 0)
    if magic != 0x54465247 or ver != 5:
        die("Graft の manifest の形 %#x 版 %d は知らない (arm64e の版 5 だけ)" % (magic, ver))
    t = {n: struct.unpack_from("<II", m, 16 + 8 * i) for i, n in enumerate(GRAFT_TABLES)}
    so = t["strings"][0]

    def st(x):
        return m[so + x:m.index(b"\0", so + x)].decode() if x else ""

    def rows(name, fmt):
        o, c = t[name]
        sz = struct.calcsize(fmt)
        return [struct.unpack_from(fmt, m, o + sz * i) for i in range(c)]

    g = {"libs": [st(r[0]) for r in rows("libraries", "<II")],
         "imports": rows("imports", "<IIIIQ"),
         "cands": [st(r[0]) for r in rows("candidates", "<I")],
         "sites": rows("sites", "<QQqIBBH"),
         "classes": [(st(r[0]), st(r[1]), r[2], r[3], r[4]) for r in rows("classes", "<IIIIIII")],
         "vtables": rows("vtables", "<QIIIIII"),
         "overrides": [r[0] for r in rows("overrides", "<I")],
         "fills": [r[0] for r in rows("fills", "<IHBB")],
         "synth": [(st(r[1]), st(r[2])) for r in rows("synthClasses", "<QIIIIIIII")],
         "synthc": [(r[0], st(r[1]), st(r[2]), st(r[3]), r[5], r[7], r[8]) for r in rows("synthClasses", "<QIIIIIIII")],
         "synthov": rows("synthOverrides", "<QIIHBBI"),
         "sels": [st(r[0]) for r in rows("selectors", "<I")],
         "gate": st(struct.unpack_from("<I", m, 16 + 8 * len(GRAFT_TABLES))[0])}
    return g


def vcall_discs(code, base=0):
    """
    arm64e のコードの仮想関数の呼び出しから、vtable の枠のずれ → 署名の区別の値 (diversity) の組を拾う。呼び出しは
    「x16 = 枠の番地 (ldr xN, [x16, #ずれ]! か、mov x17, #ずれ; add x16, x16, x17)、movk x16, #区別, lsl #48、blraa」の形
    """
    out = {}
    pend = None
    regs = {16}
    for i in range(0, len(code) - 4, 4):
        w = struct.unpack_from("<I", code, i)[0]
        if pend is None:
            regs = {16}
        if w & 0xFFE00C00 == 0xF8400C00 and (w >> 5) & 31 == 16:  # ldr xN, [x16, #imm]!
            imm = (w >> 12) & 0x1FF
            pend = (imm - 512 if imm & 0x100 else imm, i)
        elif w & 0xFF8003FF == 0x91000210:  # add x16, x16, #imm (lsl 12 も)
            pend = (((w >> 10) & 0xFFF) << (12 if w & 0x400000 else 0), i)
        elif w & 0xFFE0001F == 0xD2800011:  # movz x17, #imm
            m17 = ((w >> 5) & 0xFFFF) << (16 * ((w >> 21) & 3))
            w2 = struct.unpack_from("<I", code, i + 4)[0]
            if w2 == 0x8B110210:  # add x16, x16, x17
                pend = (m17, i)
        elif w & 0xFFFFFFE0 == 0xAA1003E0 and pend:  # mov xM, x16 (枠の番地を別のレジスタに写す)
            regs.add(w & 31)
        elif w & 0xFFE00000 == 0xF2E00000 and pend and (w & 31) in regs and i - pend[1] <= 32:  # movk xR, #d, lsl #48
            off = pend[0]
            if off % 8 == 0 and off >= 0:
                out.setdefault(off // 8, set()).add((w >> 5) & 0xFFFF)
            pend = None
    return out


def method_key(name):
    """マングルした名前からクラスを除いた残り (const の印、関数の名前と引数)。入れ子の名前でなければ None"""
    if not name.startswith("__ZN"):
        return None
    i, k = 4, ""
    while i < len(name) and name[i] in "KVr":
        k += name[i]
        i += 1
    j = i
    while j < len(name) and name[j].isdigit():
        j += 1
    if j == i:
        return None
    n = int(name[i:j])
    return k + name[j + n:]


def apply_graft(img, kern, deps):
    """Graft の manifest どおりに、sites を取り込みに、vtable の上書きしない枠を親の本物の関数に結ぶ"""
    g = img.graft
    fixidx = {f[0]: i for i, f in enumerate(img.fix)}
    nsite = 0
    for off, ph, add, ii, width, opc, div in g["sites"]:
        lib, first, cnt, flags, fb = g["imports"][ii]
        names = g["cands"][first:first + cnt]
        alt = ([img.imp(n) for n in names], None if fb == 0xFFFFFFFFFFFFFFFF else fb)
        img.alts.append(alt)
        rec = (off, FIX_BIND_ALT, len(img.alts) - 1, add)
        if off in fixidx:
            img.fix[fixidx[off]] = rec
        else:
            img.fix.append(rec)
            fixidx[off] = len(img.fix) - 1
        nsite += 1
    # 親のクラスの arm64 の並び (依存の arm64 の kext のクラスか、カーネルのクラスの表)
    depnames = {n2: names2 for _, _, cl, _, _ in deps for n2, names2, b2 in cl}
    depdivs = {n2: dv for d in deps for n2, dv in d[4].items()}
    nfill, miss = 0, []
    fills, ovr = g["fills"], g["overrides"]
    for ap, ci, slotcount, fo, oc, ff, fc in g["vtables"]:
        cname, vsym, lib, isize, pslots = g["classes"][ci]
        parent = depnames.get(vsym) or (kern.get(vsym[5:], {}) or {}).get("arm")
        if not parent:
            miss.append(cname)
            continue
        for k in fills[ff:ff + fc]:
            if k >= len(parent) or parent[k].startswith("?"):
                miss.append("%s[%d]" % (cname, k))
                continue
            p = ap + 8 * k
            rec = (p, FIX_BIND, img.imp(parent[k]), 0)
            if p in fixidx:
                img.fix[fixidx[p]] = rec
            else:
                img.fix.append(rec)
                fixidx[p] = len(img.fix) - 1
            nfill += 1
    # 合成クラス: 親の本物の並び (依存の arm64 の kext のクラス) を写し、上書きを名前 (selectors) で置く。名前の無い枠
    # (親の純粋仮想) は、上書きの区別の値 (diversity) と、親の kext のコードの仮想関数の呼び出しから拾った枠ごとの区別の値で置く
    discs = {}
    for _, _, _, code, _ in deps:
        if code:
            for k, v in vcall_discs(code).items():
                discs.setdefault(k, set()).update(v)
    nsyn = []
    for vto, cname, pname, sib, cap, fo, oc in g["synthc"]:
        pv = depnames.get("__ZTV%d%s" % (len(pname), pname))
        if not pv:
            miss.append("%s(親 %s が無い)" % (cname, pname))
            continue
        if 2 + len(pv) > cap:
            die("合成クラス %s: 親 %s の枠 %d が、%s の vtable の長さ %d に入らない" % (cname, pname, len(pv), cname, cap - 2))
        lay = [("imp", n) for n in pv]
        pkeys = {}
        for k, n in enumerate(pv):
            mk = method_key(n)
            if mk:
                pkeys.setdefault(mk, []).append(k)
        placed, unplaced = 0, []
        for impl, fs, sc, div, opc, fl, _ in g["synthov"][fo:fo + oc]:
            sels = g["sels"][fs:fs + sc]
            ks = [k for s in sels for k in pkeys.get(method_key(s) or "", [])]
            pd = depdivs.get("__ZTV%d%s" % (len(pname), pname)) or []
            if not ks:  # 名前の無い枠 (純粋仮想): 親の vtable の枠の区別の値で
                ks = [k for k in range(len(pv)) if pv[k] == "___cxa_pure_virtual" and k < len(pd) and pd[k] == div]
            if not ks:  # 親の kext のコードの仮想関数の呼び出しから拾った区別の値で
                ks = [k for k, ds in discs.items() if div in ds and k < len(pv) and pv[k] == "___cxa_pure_virtual"]
            if ks:
                lay[ks[0]] = ("arm", impl)
                placed += 1
            elif fl & 1:
                unplaced.append(sels[0])
        for k in range(len(pv)):
            if lay[k][0] == "imp" and lay[k][1] == "___cxa_pure_virtual":
                unplaced.append("純粋仮想の枠 %d" % k)
        if unplaced:
            miss.append("%s の上書き %s を置けない" % (cname, " ".join(unplaced[:6])))
        ap = vto + 16
        for k in range(cap - 2):
            p = ap + 8 * k
            if k < len(lay):
                rec = (p, FIX_BIND, img.imp(lay[k][1]), 0) if lay[k][0] == "imp" else (p, FIX_REBASE, 0, lay[k][1])
                if p in fixidx:
                    img.fix[fixidx[p]] = rec
                else:
                    img.fix.append(rec)
                    fixidx[p] = len(img.fix) - 1
            elif p in fixidx:
                img.fix[fixidx[p]] = None  # 親の並びの後ろ: 枠でなくなる
        nsyn.append("%s (親 %s の %d 枠、上書き %d)" % (cname, pname, len(pv), placed))
    img.fix = [f for f in img.fix if f is not None]
    g["synth"] = []
    img.graft_libs = [l for l in g["libs"]]
    if nsyn:
        print("a64kext: Graft の合成クラス: " + "、".join(nsyn))
    print("a64kext: Graft の manifest: 取り込みの場所 %d、親から埋めた vtable の枠 %d%s%s" % (
        nsite, nfill, ("、埋められない " + " ".join(miss[:8])) if miss else "",
        ("、まだ組まない合成クラス " + " ".join("%s(親 %s)" % s for s in g["synth"])) if g["synth"] else ""))

# ---------- 入口 2: 自作の試験 kext (arm64e の MH_OBJECT) ----------

ARM64_RELOC = dict(UNSIGNED=0, SUBTRACTOR=1, BRANCH26=2, PAGE21=3, PAGEOFF12=4, GOT_LOAD_PAGE21=5,
                   GOT_LOAD_PAGEOFF12=6, POINTER_TO_GOT=7, ADDEND=10, AUTH=11)


def from_object(m, start_name, stop_name):
    ct, ft, cmds = load_cmds(m)
    if ct != CPU_ARM64 or ft != MH_OBJECT:
        die("arm64 のオブジェクト (MH_OBJECT) ではない")
    sects = []
    for cmd, o, _ in cmds:
        if cmd == LC_SEGMENT_64:
            sects += sections_of(m, o)
    syms = symbols_of(m, cmds)
    img = Image()
    # 並べる: コードを先に、残りを後に。__LD と __DWARF (巻き戻しとデバッグの情報) は載せない
    keep = [i for i, s in enumerate(sects) if s["seg"] not in ("__LD", "__DWARF")]
    keep.sort(key=lambda i: 0 if sects[i]["flags"] & 0x80000400 else 1)
    newaddr, cur = {}, 0
    for i in keep:
        s = sects[i]
        cur = align(cur, 1 << s["align"])
        newaddr[i] = cur
        cur += s["size"]
    stubs_at = align(cur, 4)
    data = bytearray(stubs_at)
    for i in keep:
        s = sects[i]
        if s["flags"] & 0xFF not in (1, 0xC, 0x12):  # zerofill でなければ中身を写す
            data[newaddr[i]:newaddr[i] + s["size"]] = m[s["off"]:s["off"] + s["size"]]

    def where(addr):
        """元のオブジェクトの番地 → image の中の位置"""
        for i in keep:
            s = sects[i]
            if s["addr"] <= addr < s["addr"] + max(s["size"], 1):
                return newaddr[i] + addr - s["addr"]
        die("番地 %#x がどの区画にも無い" % addr)

    def sym_target(n):
        """記号 → ('local', 位置) か ('import', 名前)"""
        sy = syms[n]
        if sy["type"] & 0x0E == 0x0E:
            return ("local", where(sy["value"]))
        if sy["type"] & 0x0E == 0 and sy["type"] & 0x01:
            return ("import", sy["name"])
        die("記号 %s の形 %#x は知らない" % (sy["name"], sy["type"]))

    stubs, got, later = {}, {}, []  # 取り込む関数の踏み台、GOT の欄 (記号の鍵 → 番号)、後で書く (adrp、ldr、bl)

    def got_slot(t):
        if t not in got:
            got[t] = len(got)
        return got[t]

    def stub(name):
        if name not in stubs:
            stubs[name] = len(stubs)
        return stubs[name]

    for i in keep:
        s = sects[i]
        base = newaddr[i]
        addend, sub = 0, None
        for r in range(s["nreloc"]):
            ra, info = struct.unpack_from("<II", m, s["reloff"] + r * 8)
            if ra & 0x80000000:
                die("scattered の再配置は知らない")
            sym, pcrel, ln, ext, ty = info & 0xFFFFFF, (info >> 24) & 1, (info >> 25) & 3, (info >> 27) & 1, info >> 28
            p = base + ra
            if ty == ARM64_RELOC["ADDEND"]:
                addend = sym if sym < 0x800000 else sym - 0x1000000
                continue
            if ty == ARM64_RELOC["SUBTRACTOR"]:
                sub = sym_target(sym) if ext else ("local", where(sym))
                continue
            if ty in (ARM64_RELOC["UNSIGNED"], ARM64_RELOC["AUTH"]):
                if ln == 3:
                    raw = struct.unpack_from("<Q", data, p)[0]
                    if ty == ARM64_RELOC["AUTH"]:
                        raw = raw & 0xFFFFFFFF
                        raw = raw - (1 << 32) if raw & 0x80000000 else raw
                    elif raw & (1 << 63):
                        raw -= 1 << 64
                else:
                    raw = struct.unpack_from("<i", data, p)[0]
                if sub is not None:
                    a = sym_target(sym) if ext else ("local", where(raw))
                    if a[0] != "local" or sub[0] != "local":
                        die("差の再配置の相手が外にある")
                    v = a[1] - sub[1] + (raw if ext else 0)
                    struct.pack_into("<q" if ln == 3 else "<i", data, p, v)
                    sub = None
                    continue
                if ln != 3:
                    die("32 ビットの絶対番地の再配置は結べない (%s の %#x)" % (s["sect"], ra))
                if ext:
                    t = sym_target(sym)
                    if t[0] == "local":
                        img.fix.append((p, FIX_REBASE, 0, t[1] + raw))
                    else:
                        img.fix.append((p, FIX_BIND, img.imp(t[1]), raw))
                else:
                    if ty == ARM64_RELOC["AUTH"]:
                        die("区画を指す署名付きポインタは知らない")
                    img.fix.append((p, FIX_REBASE, 0, where(raw)))
                struct.pack_into("<Q", data, p, 0)
                continue
            if ty == ARM64_RELOC["BRANCH26"]:
                if not ext:
                    die("区画を指す bl は知らない")
                t = sym_target(sym)
                if t[0] == "import":
                    stub(t[1])
                later.append(("bl", p, t, addend))
            elif ty in (ARM64_RELOC["PAGE21"], ARM64_RELOC["PAGEOFF12"]):
                if not ext:
                    die("区画を指す adrp は知らない")
                t = sym_target(sym)
                if t[0] != "local":
                    die("外の記号 %s を adrp で直に指している (GOT を通すようにコンパイルする)" % t[1])
                later.append(("page" if ty == ARM64_RELOC["PAGE21"] else "off", p, t[1] + addend, None))
            elif ty in (ARM64_RELOC["GOT_LOAD_PAGE21"], ARM64_RELOC["GOT_LOAD_PAGEOFF12"]):
                t = sym_target(sym)
                later.append(("gpage" if ty == ARM64_RELOC["GOT_LOAD_PAGE21"] else "goff", p, got_slot(t), None))
            elif ty == ARM64_RELOC["POINTER_TO_GOT"]:
                t = sym_target(sym)
                later.append(("gptr" if pcrel else "gabs", p, got_slot(t), None))
            else:
                die("再配置の種類 %d は知らない (%s の %#x)" % (ty, s["sect"], ra))
            addend = 0
        # __mod_init_func と __mod_term_func
        t = s["flags"] & 0xFF
        if t in (9, 0xA):
            for a in range(base, base + s["size"], 8):
                f = [x for x in img.fix if x[0] == a and x[1] == FIX_REBASE]
                if not f:
                    die("%s の %#x に rebase が無い" % (s["sect"], a))
                (img.inits if t == 9 else img.terms).append(f[0][3])
    # 踏み台 (adrp x16 / ldr x16 / br x16) と GOT を後ろに置く
    for name in stubs:
        got_slot(("import", name))
    got_at = align(stubs_at + 12 * len(stubs), 8)
    data += bytes(got_at + 8 * len(got) - len(data))
    for t, n in got.items():
        a = got_at + 8 * n
        if t[0] == "local":
            img.fix.append((a, FIX_REBASE, 0, t[1]))
        else:
            img.fix.append((a, FIX_BIND, img.imp(t[1]), 0))

    def put(p, ins):
        struct.pack_into("<I", data, p, ins)

    def ins(p):
        return struct.unpack_from("<I", data, p)[0]

    def adrp(p, tgt):
        d = (tgt >> 12) - (p >> 12)
        if not -(1 << 20) <= d < (1 << 20):
            die("adrp が届かない")
        d &= 0x1FFFFF
        put(p, (ins(p) & 0x9F00001F) | ((d & 3) << 29) | ((d >> 2) << 5))

    def lo12(p, tgt):
        i = ins(p)
        if i & 0x3B000000 == 0x39000000:  # ldr/str の符号なしの即値
            sc = i >> 30
            if i & 0x04800000 == 0x04800000:  # SIMD と浮動小数点の 128 ビット
                sc = 4
            if (tgt & 0xFFF) & ((1 << sc) - 1):
                die("ldr の番地が揃っていない")
            put(p, (i & ~(0xFFF << 10)) | (((tgt & 0xFFF) >> sc) << 10))
        elif i & 0x1F000000 == 0x11000000:  # add の即値
            put(p, (i & ~(0xFFF << 10)) | ((tgt & 0xFFF) << 10))
        else:
            die("pageoff12 の命令 %#x は知らない" % i)

    for k, (name, n) in enumerate(stubs.items()):
        sp = stubs_at + 12 * k
        slot = got_at + 8 * got[("import", name)]
        put(sp, 0x90000010)       # adrp x16, slot@PAGE
        adrp(sp, slot)
        put(sp + 4, 0xF9400210)   # ldr x16, [x16, slot@PAGEOFF]
        lo12(sp + 4, slot)
        put(sp + 8, 0xD61F0200)   # br x16
    for kind, p, t, add in later:
        if kind == "bl":
            tgt = (t[1] if t[0] == "local" else stubs_at + 12 * stub(t[1])) + add
            d = (tgt - p) >> 2
            if not -(1 << 25) <= d < (1 << 25):
                die("bl が届かない")
            put(p, (ins(p) & 0xFC000000) | (d & 0x3FFFFFF))
        elif kind == "page":
            adrp(p, t)
        elif kind == "off":
            lo12(p, t)
        elif kind == "gpage":
            adrp(p, got_at + 8 * t)
        elif kind == "goff":
            lo12(p, got_at + 8 * t)
        elif kind == "gptr":
            struct.pack_into("<i", data, p, got_at + 8 * t - p)
        elif kind == "gabs":
            img.fix.append((p, FIX_REBASE, 0, got_at + 8 * t))
    img.data = data

    def find(name):
        for sy in syms:
            if sy["name"] == name and sy["type"] & 0x0E == 0x0E:
                return where(sy["value"])
        die("関数 %s が無い" % name)

    img.start = find(start_name)
    img.stop = find(stop_name) if stop_name else None
    img.syms = [(where(sy["value"]), sy["name"]) for sy in syms if sy["type"] & 0x0E == 0x0E and not sy["type"] & 0xE0
                and sy["sect"] - 1 in keep]
    img.exports = [(where(sy["value"]), sy["name"]) for sy in syms if sy["type"] & 0x0F == 0x0F and not sy["type"] & 0xE0
                   and not sy["type"] & 0x10 and sy["sect"] - 1 in keep]
    return img


# ---------- C++ の vtable (段 K3): arm64 の並びと x86_64 の並び ----------
# カーネルのクラスの両方の並びは tools/a64vtables.py が作る表 (--vt)。kext のクラスごとに、カーネルの中の親 (いちばん近い
# カーネルのクラス) を枠の名前で見つけ、x86_64 の並びの vtable の作り方 (各枠: arm64 の何番目か、親の x86_64 の何番目か) を出す。
# カーネルのクラスごとには、arm64 の各枠が x86_64 の何番目か (無ければ -1) を出す。どちらも変換器 (a64k_ydk.c) が使う

# 戻り値の渡し方の印 (tools/a64vtables.py の ret。変換器 a64k_ydk.c の A64K_RK_*)
RET_KIND = {"u8": 1, "s8": 2, "u16": 3, "s16": 4, "sret": 5, "fp": 6}

CORE_CLASSES = ["8OSObject", "11OSMetaClass", "15OSMetaClassBase", "8OSString", "8OSSymbol", "6OSData", "8OSNumber", "9OSBoolean",
                "7OSArray", "12OSDictionary", "5OSSet", "12OSOrderedSet", "12OSCollection", "10OSIterator", "20OSCollectionIterator",
                "15IORegistryEntry", "9IOService", "12IOUserClient", "10IOWorkLoop", "13IOEventSource", "14IOCommandGate",
                "18IOTimerEventSource", "22IOInterruptEventSource", "28IOFilterInterruptEventSource", "18IOMemoryDescriptor",
                "25IOGeneralMemoryDescriptor", "24IOBufferMemoryDescriptor", "11IOMemoryMap", "12IODMACommand",
                "18IORegistryIterator", "10IONotifier", "11IOResources", "12IOPMrootDomain"]


def pair_slots(arm, x86):
    """arm64 の各枠 → x86_64 の枠の番号 (同じ名前が何度も出る時は、出た順に対にする)。無ければ -1"""
    pos = {}
    for j, n in enumerate(x86):
        pos.setdefault(n, []).append(j)
    used = {}
    out = []
    for n in arm:
        k = used.get(n, 0)
        l = pos.get(n, [])
        out.append(l[k] if k < len(l) else -1)
        used[n] = k + 1
    return out


def method_token(name):
    """__ZN8YdkA64K35startEP9IOService → "5start"、デストラクタ → "D0" など。入れ子の名前でなければ None"""
    i = 4 if name.startswith("__ZN") else -1
    if i < 0:
        return None
    while i < len(name) and name[i] in "KVr":
        i += 1
    last = None
    while i < len(name) and name[i] != "E":
        if name[i].isdigit():
            j = i
            while name[j].isdigit():
                j += 1
            n = int(name[i:j])
            last = name[i:j + n]
            i = j + n
        elif name[i] in "CD" and i + 1 < len(name) and name[i + 1].isdigit():
            last = name[i:i + 2]
            i += 2
        else:
            return None
    return last


def class_keys_in(name):
    """マングルした名前に出てくるクラスの名前 (<長さ><名前>) を拾う (__ZN9IOService5startEPS_ → 9IOService など)"""
    keys, i = set(), 0
    while i < len(name):
        if name[i].isdigit() and (i == 0 or not name[i - 1].isdigit()):
            j = i
            while j < len(name) and name[j].isdigit():
                j += 1
            n = int(name[i:j])
            if 0 < n < 100 and j + n <= len(name):
                keys.add(name[i:j] + name[j:j + n])
            i = j
        else:
            i += 1
    return keys


def build_vt(img, vt, deps=()):
    img.imp("_gOSKextUnresolved")  # 取り込みの並びを先に決める (下の印の数が合うように)
    kern = vt["classes"]
    fixat = {f[0]: f for f in img.fix}
    imps = set(img.imports)
    symat = {}
    for off, n in img.syms:
        if off not in symat or (n.startswith("__Z") and not symat[off].startswith("__Z")):
            symat[off] = n
    offs = sorted(symat)
    vts = []  # (vtable の番地点, 名前, 枠の名前, 枠の中身)
    for off, n in sorted(img.syms):
        if not n.startswith("__ZTV"):
            continue
        i = offs.index(off) + 1
        end = offs[i] if i < len(offs) else len(img.data)
        names, vals = [], []
        p = off + 16
        while p < end and p in fixat:
            f = fixat[p]
            if f[1] == FIX_REBASE:
                names.append(symat.get(f[3], "?"))
                vals.append(("arm", f[3]))
            elif f[1] == FIX_BIND_ALT:
                ii = img.alts[f[2]][0][0]
                names.append(img.imports[ii])
                vals.append(("imp", ii))
            else:
                names.append(img.imports[f[2]])
                vals.append(("imp", f[2]))
            p += 8
        if names:
            vts.append((off + 16, n, names, vals))

    def fits(names, vals, a):
        """kext のクラスの枠 (names) が、親の候補の並び a に前から合うか。合えば、名前がそのまま同じ枠の数"""
        hit = 0
        for k in range(len(a)):
            if vals[k][0] == "imp" or names[k] == a[k]:
                if names[k] != a[k]:
                    return -1
                hit += 1
            else:
                # kext の中の関数 (上書き): 関数の名前 (クラスを除いた最後の部分) が親の枠と同じでなければならない
                mt, kt = method_token(names[k]), method_token(a[k])
                if mt and kt and mt != kt:
                    return -1
        return hit

    # 親 (いちばん近いカーネルのクラス) を 3 段で決める:
    # 1. 親の gMetaClass をカーネルから取り込んでいる (OSDefineMetaClassAndStructors が渡す) カーネルのクラス
    # 2. 決まった kext の中のクラスに前から合う → その親に従う (kext の中のクラスの子。IOMobileFramebufferLegacy など)
    # 3. 前から合う、いちばん長いカーネルのクラス (推定。純粋仮想の枠に新しい仮想関数が重なると誤ることがある)
    # どれも無ければ、kext の中だけの C++ のクラス (x86_64 は使わない)。写しを作らない
    base, how = {}, {}
    depnames = {n2: names2 for n2, names2, b2 in deps}
    for n2, names2, b2 in deps:
        base.setdefault(n2, b2)
    # 依存の kext のクラスの gMetaClass を取り込んでいる (OSDefineMetaClassAndStructors で親に渡している) なら、それが親
    for vtoff, n, names, vals in vts:
        if n in how or n.endswith("9MetaClassE"):
            continue
        best = None
        for n2, names2 in depnames.items():
            if "__ZN%s10gMetaClassE" % n2[5:] in imps and len(names2) <= len(names) and (best is None or len(names2) > best[1]):
                best = (n2, len(names2))
        if best:
            base[n], how[n] = base[best[0]], "依存の " + best[0][5:]
    for vtoff, n, names, vals in vts:
        if n in how:
            continue
        best = None
        for key, c in kern.items():
            a = c["arm"]
            if len(a) > len(names) or ((key == "11OSMetaClass") != n.endswith("9MetaClassE")):
                continue
            if not n.endswith("9MetaClassE") and "__ZN%s10gMetaClassE" % key not in imps:
                continue
            h = fits(names, vals, a)
            if h > 0 and (best is None or len(a) > best[1]):
                best = (key, len(a))
        if best:
            base[n], how[n] = best[0], "gMetaClass"
    for _ in range(4):
        for vtoff, n, names, vals in vts:
            if n in base and how.get(n) is not None:
                continue
            best = None
            cands = [(n2, names2) for _, n2, names2, _ in vts] + list(depnames.items())
            for n2, names2 in cands:
                if n2 == n or n2 not in base or len(names2) > len(names):
                    continue
                if fits(names, vals, names2) > 0 and (best is None or len(names2) > best[1]):
                    best = (n2, len(names2))
            if best:
                base[n], how[n] = base[best[0]], ("依存の " if best[0] in depnames else "kext の ") + best[0][5:]
    for vtoff, n, names, vals in vts:
        if n in base:
            continue
        best = None
        for key, c in kern.items():
            a = c["arm"]
            if len(a) > len(names):
                continue
            h = fits(names, vals, a)
            if h > 0 and (best is None or (len(a), h) > best[1]):
                best = (key, (len(a), h))
        if best:
            base[n], how[n] = best[0], "推定"
    # 依存の kext のクラスの子: 上書きしていない枠 (取り込みの bind) は、親の本物の枠の関数に付け替える。仮の宣言 (非公開の
    # 見出しの代わりに枠の数だけ合わせたもの) で書いた子クラスでも、親が上書きした関数 (start など) が正しく入るように
    for vtoff, n, names, vals in vts:
        h = how.get(n) or ""
        if not h.startswith("依存の "):
            continue
        pn = "__ZTV" + h[len("依存の "):]
        pnames = depnames.get(pn)
        if not pnames:
            continue
        nfix = 0
        for k in range(min(len(pnames), len(names))):
            if vals[k][0] != "imp" or names[k] == pnames[k] or pnames[k].startswith("?"):
                continue
            p = vtoff + 8 * k
            f = fixat[p]
            idx = img.imp(pnames[k])
            img.fix[img.fix.index(f)] = (f[0], f[1], idx, f[3])
            fixat[p] = img.fix[img.fix.index((f[0], f[1], idx, f[3]))]
            names[k] = pnames[k]
            vals[k] = ("imp", idx)
            nfix += 1
        if nfix:
            print("a64kext: %s の枠 %d を親 %s の本物の関数に付け替えた" % (n[5:], nfix, pn[5:]))
    kx = []  # (vtable の番地点, 親のキー, arm64 の枠の名前, x86_64 の作り方, 名前, 決め方)
    internal = []
    for vtoff, n, names, vals in vts:
        if n not in base:
            internal.append(n[5:])
            continue
        b = base[n]
        a, x = kern[b]["arm"], kern[b]["x86"]
        a2x = pair_slots(a, x)
        recipe = []
        for j in range(len(x)):
            ks = [k for k in range(len(a)) if a2x[k] == j]
            recipe.append(ks[0] if ks else -(j + 1))
        recipe += list(range(len(a), len(names)))
        kx.append((vtoff, b, names, recipe, n, how[n]))    # 表に載せるカーネルのクラス: kext のクラスの親、取り込む記号に出てくるクラス、いつも使うもの
    want = set(CORE_CLASSES) | {k[1] for k in kx}
    for n in img.imports:
        want |= class_keys_in(n)
        if n.startswith("__ZTV"):
            want.add(n[5:])
    # 表に載せるのは、カーネルのクラス全部と、取り込みに出てくる kext のクラス (x86_64 のオブジェクトの実際のクラスは、取り込みに
    # 出てこないこともある: IOService::getPlatform() の IOPlatformExpert など。祖先の並びで見せると、その子の仮想関数の枠が無い)
    kc = sorted(k for k in kern if k in want or not kern[k].get("kext"))
    for k in kc:
        img.imp("__ZTV" + k)  # x86_64 の本物の vtable の番地 (kxld が埋める)
    getmeta = [j for j, n in enumerate(kern["8OSObject"]["x86"]) if n.endswith("12getMetaClassEv")]
    if not getmeta:
        die("x86_64 の OSObject の vtable に getMetaClass が無い")
    # 並べる
    strs = bytearray()

    def s_(t):
        o = len(strs)
        strs.extend(t.encode() + b"\0")
        return o

    hdr = 24
    rk = vt.get("ret", {})
    body = bytearray()
    kc_ent, kx_ent = bytearray(), bytearray()
    arrays = bytearray()
    arr_base = hdr + 20 * len(kc) + 28 * len(kx)
    for k in kc:
        m = pair_slots(kern[k]["arm"], kern[k]["x86"])
        o = arr_base + len(arrays)
        arrays += struct.pack("<%dh" % len(m), *m)
        ro = arr_base + len(arrays)  # arm64 の枠ごとの戻り値の渡し方 (1 バイトずつ)
        arrays += bytes(RET_KIND.get(rk.get(n), 0) for n in kern[k]["arm"])
        arrays += bytes((-len(arrays)) % 4)
        kc_ent += struct.pack("<IiIII", s_(k), img.imports.index("__ZTV" + k), len(m), o, ro)
    for vtoff, base, names, recipe, n, _ in kx:
        o = arr_base + len(arrays)
        arrays += struct.pack("<%di" % len(recipe), *recipe)
        no = arr_base + len(arrays)
        arrays += struct.pack("<%dI" % len(names), *[s_(x) for x in names])
        kx_ent += struct.pack("<IIIIIII", vtoff, kc.index(base), len(recipe), o, len(names), s_(n), no)
    strs_off = arr_base + len(arrays)
    # 取り込む関数の印 (1 バイトずつ): 1 = this を返す (arm64 の Apple の ABI のコンストラクタ C1/C2 とデストラクタ D1/D2。
    # x86_64 は何も返さないので、変換器が呼んだ後で x0 を this に戻す)
    flags_off = strs_off + len(strs)
    flags = bytes((1 if method_token(n) in ("C1", "C2", "D1", "D2") else 0) |
                  (RET_KIND.get(rk.get(n) or ("sret" if n in img.sret else None), 0) << 4) for n in img.imports)
    body = struct.pack("<IIIIII", 0x31305456, len(kc), len(kx), getmeta[0], strs_off, flags_off) + kc_ent + kx_ent + arrays + strs + flags
    unpaired = sum(1 for k in kc for v in pair_slots(kern[k]["arm"], kern[k]["x86"]) if v < 0)
    info = ["%s (親 %s [%s]、arm64 %d 枠 → x86_64 %d 枠)" % (n[5:], b, h, len(names), len(recipe)) for _, b, names, recipe, n, h in kx]
    if internal:
        info.append("kext の中だけのクラス %d: %s" % (len(internal), " ".join(internal)))
    return bytes(body), info, len(kc), unpaired


# ---------- 外枠 (x86_64 の MH_OBJECT) ----------

def write_wrapper(img, bid, ver, out_exe, vtblob=b"", aot=b""):
    # kext ごとに必ずある記号 (kmod_info と libkmod の入口) は書き出さない (二つ目の arm64 の kext で重なる)
    boiler = {"_kmod_info", "__realmain", "__antimain", "__kext_apple_cc", "__start", "__stop", "___dso_handle"}
    exps = sorted({n: o for o, n in img.exports if n not in boiler}.items(), key=lambda x: x[0])
    exps = [(o, n) for n, o in exps]
    # C の名前は、x86_64 の kext も結べるようにそのままの名前でも出す (呼ぶと image への実行のフォルトで変換器に入る)。C++ の名前は、kxld が
    # x86_64 の vtable と扱うので出さない
    plain = [(o, n) for o, n in exps if not n.startswith("__Z")]
    und0 = 1 + len(exps) + len(plain)  # 記号の表: 0 番が _kmod_info、続いて書き出す記号、その後が未定義
    names = []  # x86_64 の未定義の記号
    ydk = ["_ydk_a64k_start", "_ydk_a64k_stop", "_ydk_a64k_init", "_ydk_a64k_fini"]
    unres = img.imp("_gOSKextUnresolved")
    for n in ydk + img.imports:
        if n not in names:
            names.append(n)
    # 区画
    text = bytearray()
    for target in ydk:
        reg = 0x15 if target in ydk[:2] else 0x3D  # lea rdx (start と stop の 3 つ目の引数) か lea rdi
        text += bytes([0x48, 0x8D, reg]) + b"\0" * 4 + bytes([0xE9]) + b"\0" * 4
        text += b"\xCC" * 4
    # 候補の表 (FIX_BIND_ALT。初期化と後始末の並びの後ろ): [数, 取り込みの番号..., 代わりの位置の下 32 ビット, 上 32 ビット] を u32 で
    altw, altpos = [], []
    for ims, fb in img.alts:
        altpos.append(len(altw))
        v = 0xFFFFFFFFFFFFFFFF if fb is None else fb
        altw += [len(ims)] + ims + [v & 0xFFFFFFFF, v >> 32]
    fix = bytearray()
    for off, kind, idx, val in img.fix:
        dv = img.divs.get(off)
        fix += struct.pack("<IIIIq", off, kind, altpos[idx] if kind == FIX_BIND_ALT else idx, 0 if dv is None else 0x10000 | dv, val)
    ent_off = len(fix)
    for v in img.inits + img.terms:
        fix += struct.pack("<Q", v)
    fix += struct.pack("<%dI" % len(altw), *altw)
    strs = b"".join(n.encode() + b"\0" for n in img.imports)
    secs = [  # (seg, sect, 中身, align, flags)
        ("__TEXT", "__text", text, 4, 0x80000400),
        ("__DATA", "__data", bytearray(KMOD_SIZE + 4 + DESC_SIZE), 3, 0),
        ("__DATA", "__a64k_img", img.data, 12, 0),
        ("__DATA", "__a64k_imp", bytearray(8 * len(img.imports)), 3, 0),
        ("__DATA", "__a64k_fix", fix, 3, 0),
        ("__DATA", "__a64k_str", bytearray(strs), 0, 0),
        ("__DATA", "__mod_init_func", bytearray(8), 3, 0x9),
        ("__DATA", "__mod_term_func", bytearray(8), 3, 0xA),
        ("__DATA", "__a64k_vt", bytearray(vtblob), 3, 0),
    ]
    if aot:  # 先に訳したもの (tools/a64kaot.py)。desc のすぐ後ろに印と番地を置く (無い外枠では、そこはページの余りの 0)
        secs.append(("__TEXT", "__a64k_aot", bytearray(aot), 12, 0x80000400))
        secs[1][2].extend(bytes(24))
    addr, a = [], 0
    for s in secs:
        a = align(a, 1 << s[3])
        addr.append(a)
        a += len(s[2])
    vmsize = a
    relocs = [[] for _ in secs]  # (r_address, symbolnum, pcrel, length, extern, type)
    data = secs[1][2]
    kmod_at, desc_at = 0, align(KMOD_SIZE, 8)

    def ptr(si, off, tsec, toff):  # 区画 si の off に、区画 tsec の toff を指すポインタ
        struct.pack_into("<Q", secs[si][2], off, addr[tsec] + toff)
        relocs[si].append((off, tsec + 1, 0, 3, 0, 0))

    # x86_64 の入口: lea reg, [rip + desc]; jmp _ydk_a64k_*
    for k, target in enumerate(ydk):
        o = 16 * k
        struct.pack_into("<i", text, o + 3, (addr[1] + desc_at) - (addr[0] + o + 7))
        relocs[0].append((o + 3, 2, 1, 2, 0, 1))                 # X86_64_RELOC_SIGNED、区画 2 (__data)
        relocs[0].append((o + 8, und0 + names.index(target), 1, 2, 1, 2))  # X86_64_RELOC_BRANCH、記号
    # kmod_info
    struct.pack_into("<i", data, 8, 1)  # KMOD_INFO_VERSION
    data[16:16 + 63] = bid.encode()[:63].ljust(63, b"\0")
    data[80:80 + 63] = ver.encode()[:63].ljust(63, b"\0")
    ptr(1, KMOD_START, 0, 0)
    ptr(1, KMOD_STOP, 0, 16)
    # desc
    d = desc_at
    struct.pack_into("<II", data, d, DESC_MAGIC, DESC_VERSION)
    ptr(1, d + 8, 2, 0)
    struct.pack_into("<Q", data, d + 16, len(img.data))
    ptr(1, d + 24, 3, 0)
    ptr(1, d + 32, 5, 0)
    ptr(1, d + 40, 4, 0)
    ptr(1, d + 48, 4, ent_off)
    none = 0xFFFFFFFFFFFFFFFF
    struct.pack_into("<IIIIII", data, d + 56, len(img.imports), len(img.fix), len(img.inits), len(img.terms), unres, len(vtblob))
    if vtblob:
        ptr(1, d + 120, 8, 0)  # C++ の vtable の表 (build_vt)
    struct.pack_into("<QQ", data, d + 80, none if img.start is None else img.start, none if img.stop is None else img.stop)
    data[d + 128:d + 128 + 63] = bid.encode()[:63].ljust(63, b"\0")
    if aot:
        struct.pack_into("<Q", data, d + DESC_SIZE, AOT_MAGIC)
        ptr(1, d + DESC_SIZE + 8, 9, 0)
        struct.pack_into("<Q", data, d + DESC_SIZE + 16, len(aot))
    # 取り込みの欄
    for i, n in enumerate(img.imports):
        relocs[3].append((8 * i, und0 + names.index(n), 0, 3, 1, 0))
    ptr(6, 0, 0, 32)
    ptr(7, 0, 0, 48)
    # 記号の表: 0 番は _kmod_info (外に見える)、1 番から未定義
    strtab = bytearray(b"\0 \0")  # 0 番は空、1 番は " " (Apple の ld と同じく)

    def s_(n):
        o = len(strtab)
        strtab.extend(n.encode() + b"\0")
        return o

    syms = [struct.pack("<IBBHQ", s_("_kmod_info"), 0x0F, 2, 0, addr[1] + kmod_at)]
    # arm64 の image の外に見える記号 (別の arm64 の kext が取り込む)。kxld が C++ の記号 (__ZTV など) と見て x86_64 の vtable と
    # 扱わないよう、_a64k. を付ける。取り込む側の外枠も同じ名前で取り込む (--arm-dep)
    for off, n in exps:
        syms.append(struct.pack("<IBBHQ", s_("_a64k." + n), 0x0F, 3, 0, addr[2] + off))
    for off, n in plain:
        syms.append(struct.pack("<IBBHQ", s_(n), 0x0F, 3, 0, addr[2] + off))
    for n in names:
        weak = n not in ydk and n != "_gOSKextUnresolved"
        syms.append(struct.pack("<IBBHQ", s_(n), 0x01, 0, 0x40 if weak else 0, 0))
    # 中身を並べる
    ncmds = 4
    hdr_sz = 32 + (72 + 80 * len(secs)) + 24 + 80 + 24
    off = align(hdr_sz, 16)
    body = bytearray()
    sec_off = []
    for i, s in enumerate(secs):
        p = off + addr[i]
        sec_off.append(p)
    body_end = off + vmsize
    rel_blobs, rel_off = [], []
    cur = align(body_end, 8)
    for i in range(len(secs)):
        b = bytearray()
        # 記号の番号: 0 番は _kmod_info なので、未定義の names[k] は k + 1。区画の番号は 1 から
        for ra, sn, pc, ln, ex, ty in relocs[i]:
            b += struct.pack("<iI", ra, sn | (pc << 24) | (ln << 25) | (ex << 27) | (ty << 28))
        rel_off.append(cur if relocs[i] else 0)
        rel_blobs.append(b)
        cur += len(b)
    symoff = align(cur, 8)
    stroff = symoff + 16 * len(syms)
    total = stroff + len(strtab)
    out = bytearray(total)
    struct.pack_into("<IIIIIII", out, 0, 0xFEEDFACF, CPU_X86_64, 3, MH_OBJECT, ncmds, hdr_sz - 32, 0x2000)
    o = 32
    struct.pack_into("<II16sQQQQiiII", out, o, LC_SEGMENT_64, 72 + 80 * len(secs), b"", 0, vmsize, off, vmsize, 7, 7, len(secs), 0)
    o += 72
    for i, s in enumerate(secs):
        struct.pack_into("<16s16sQQIIIIIIII", out, o, s[1].encode(), s[0].encode(), addr[i], len(s[2]), sec_off[i], s[3],
                         rel_off[i], len(relocs[i]), s[4], 0, 0, 0)
        o += 80
        out[sec_off[i]:sec_off[i] + len(s[2])] = s[2]
        if relocs[i]:
            out[rel_off[i]:rel_off[i] + len(rel_blobs[i])] = rel_blobs[i]
    struct.pack_into("<IIIIII", out, o, LC_BUILD_VERSION, 24, 1, 26 << 16, 26 << 16, 0)
    o += 24
    struct.pack_into("<IIIIII", out, o, LC_SYMTAB, 24, symoff, len(syms), stroff, len(strtab))
    o += 24
    dys = [0, 0, 0, und0, und0, len(names)] + [0] * 12
    struct.pack_into("<II18I", out, o, LC_DYSYMTAB, 80, *dys)
    for i, sy in enumerate(syms):
        out[symoff + 16 * i:symoff + 16 * i + 16] = sy
    out[stroff:] = strtab
    with open(out_exe, "wb") as f:
        f.write(out)


def load_arm_dep(path):
    """依存する arm64 の kext の外枠 (この道具が作ったもの) から、書き出した記号と C++ のクラス (枠の名前と親) を読む"""
    pl = plistlib.load(open(os.path.join(path, "Contents", "Info.plist"), "rb"))
    b = open(os.path.join(path, "Contents", "MacOS", pl["CFBundleExecutable"]), "rb").read()
    ct, ft, cmds = load_cmds(b)
    sects = {}
    for cmd, o, _ in cmds:
        if cmd == LC_SEGMENT_64:
            for s in sections_of(b, o):
                sects[s["sect"]] = s
    exports = {x["name"][6:] for x in symbols_of(b, cmds) if x["name"].startswith("_a64k.") and x["type"] & 0x0E == 0x0E}
    classes = []
    s = sects.get("__a64k_vt")
    if s and s["size"]:
        v = b[s["off"]:s["off"] + s["size"]]
        magic, nkc, nkx, getmeta, strs, flags = struct.unpack_from("<IIIIII", v, 0)

        def st(o):
            return v[strs + o:v.index(b"\0", strs + o)].decode()

        keys = [st(struct.unpack_from("<IiIII", v, 24 + 20 * i)[0]) for i in range(nkc)]
        for i in range(nkx):
            vt_off, kc, n, recipe, narm, name, names_off = struct.unpack_from("<IIIIIII", v, 24 + 20 * nkc + 28 * i)
            names = [st(x) for x in struct.unpack_from("<%dI" % narm, v, names_off)]
            classes.append((st(name), names, keys[kc]))
    s = sects.get("__a64k_img")
    code = b[s["off"]:s["off"] + s["size"]] if s else b""
    # 直しの表の区別の値 (署名付きの枠)。クラスごとに、枠の番号 → 区別の値
    divs = {}
    fs = sects.get("__a64k_fix")
    dsec = sects.get("__data")
    if fs and dsec:
        nfix = struct.unpack_from("<I", b, dsec["off"] + 200 + 60)[0]
        for i in range(nfix):
            off, kind, idx, pad, val = struct.unpack_from("<IIIIq", b, fs["off"] + 24 * i)
            if pad & 0x10000:
                divs[off] = pad & 0xFFFF
    cdivs = {}
    if s2 := sects.get("__a64k_vt"):
        v = b[s2["off"]:s2["off"] + s2["size"]]
        if v:
            magic, nkc, nkx, getmeta, strs, flags = struct.unpack_from("<IIIIII", v, 0)
            for i in range(nkx):
                vt_off, kc, n, recipe, narm, name, names_off = struct.unpack_from("<IIIIIII", v, 24 + 20 * nkc + 28 * i)
                nm = v[strs + name:v.index(b"\0", strs + name)].decode()
                cdivs[nm] = [divs.get(vt_off + 8 * k) for k in range(narm)]
    return pl["CFBundleIdentifier"], exports, classes, code, cdivs


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("-o", required=True)
    ap.add_argument("-O", help="arm64e の .o (自作の試験 kext)")
    ap.add_argument("-p", help="Info.plist (-O の時)")
    ap.add_argument("-s", help="開始の関数 (-O の時)")
    ap.add_argument("-t", help="終わりの関数 (-O の時)")
    ap.add_argument("--vt", help="tools/a64vtables.py の表 (C++ の kext の時に要る)")
    ap.add_argument("--drop-lib", action="append", default=[], help="OSBundleLibraries から外す依存 (x86_64 に無い kext。何度でも)")
    ap.add_argument("--arm-dep", action="append", default=[], help="依存する arm64 の kext の外枠 (この道具が作ったもの。何度でも)")
    ap.add_argument("--add-lib", action="append", default=[], help="OSBundleLibraries に足す依存 (bundle id=版。Graft などが実行時に結んでいた kext を、kxld に解かせる)")
    ap.add_argument("--aot", action="store_true", help="arm64 のコードを先に x86_64 に訳して一緒に入れる (tools/a64kaot.py。clang が要る)")
    ap.add_argument("kext", nargs="?")
    a = ap.parse_args()
    if a.O:
        if not (a.p and a.s):
            die("-O には -p と -s が要る")
        with open(a.p, "rb") as f:
            pl = plistlib.load(f)
        img = from_object(open(a.O, "rb").read(), "_" + a.s, "_" + a.t if a.t else None)
        exe = pl.get("CFBundleExecutable") or pl["CFBundleName"]
    else:
        with open(os.path.join(a.kext, "Contents", "Info.plist"), "rb") as f:
            pl = plistlib.load(f)
        exe = pl["CFBundleExecutable"]
        b = open(os.path.join(a.kext, "Contents", "MacOS", exe), "rb").read()
        if struct.unpack_from(">I", b, 0)[0] == 0xCAFEBABE:
            n = struct.unpack_from(">I", b, 4)[0]
            for i in range(n):
                ct, cs, fo, sz, al = struct.unpack_from(">IIIII", b, 8 + i * 20)
                if ct == CPU_ARM64:
                    b = b[fo:fo + sz]
                    break
            else:
                die("fat に arm64 が無い")
        img = from_kext_bundle(b)
    bid = pl["CFBundleIdentifier"]
    ver = pl.get("CFBundleVersion", "1.0.0")
    if os.path.isdir(a.o):
        shutil.rmtree(a.o)
    os.makedirs(os.path.join(a.o, "Contents", "MacOS"))
    deps = [load_arm_dep(p) for p in a.arm_dep]
    if img.graft:
        if not a.vt:
            die("Graft の consumer には --vt (tools/a64vtables.py の表) が要る")
        with open(a.vt) as f:
            apply_graft(img, json.load(f)["classes"], deps)
        for lib in img.graft_libs:
            if lib not in pl.setdefault("OSBundleLibraries", {}):
                pl["OSBundleLibraries"][lib] = "1.0"
                print("a64kext: Graft の manifest のライブラリ %s を依存に足した" % lib)
    libs = pl.get("OSBundleLibraries", {})
    for lib in a.drop_lib:
        if libs.pop(lib, None) is not None:
            print("a64kext: 依存 %s を外した (その記号は解けないまま。呼べば止まる)" % lib)
    for lib in a.add_lib:
        k, _, v = lib.partition("=")
        libs[k] = v or "1.0"
        print("a64kext: 依存 %s (%s) を足した" % (k, libs[k]))
    pl["OSBundleLibraries"] = libs
    # Graft (arm64 のゲストで kext の記号を実行時に結ぶ kext) の起動の門: 結び終えると装置に <bundle id>.graft-bound を置き、
    # personality は IOPropertyMatch でそれを待つ。この外枠では kxld と変換器が読み込みの時に結び終えているので、門を外す
    for pn, pv in (pl.get("IOKitPersonalities") or {}).items():
        pm = pv.get("IOPropertyMatch")
        if isinstance(pm, dict):
            gone = [k for k in pm if k.endswith(".graft-bound")]
            for k in gone:
                del pm[k]
            if gone:
                print("a64kext: personality %s の Graft の門 (%s) を外した" % (pn, ", ".join(gone)))
            if not pm:
                del pv["IOPropertyMatch"]
    pl["CFBundleExecutable"] = exe
    pl["YDKA64Wrapped"] = True
    with open(os.path.join(a.o, "Contents", "Info.plist"), "wb") as f:
        plistlib.dump(pl, f)
    find_sret(img)
    vtblob, info = b"", []
    # 自分のクラスを持たない kext (Sandbox など) も、カーネルの C++ のオブジェクト (OSString、OSDictionary など) の仮想関数を呼ぶ
    if any(n.startswith("__ZTV") for _, n in img.syms) or any(n.startswith("__Z") for n in img.imports):
        if not a.vt:
            die("C++ の kext には --vt (tools/a64vtables.py の表) が要る")
        with open(a.vt) as f:
            vtblob, info, nkc, unp = build_vt(img, json.load(f), [c for _, _, cl, _, _ in deps for c in cl])
        print("a64kext: C++ のクラス %d (%s)。カーネルのクラスの表 %d (arm64 にしか無い枠 %d)" % (len(info), "、".join(info), nkc, unp))
    # 依存する arm64 の kext が書き出した記号は、_a64k. を付けた名前で取り込む (kxld がその kext の外枠から解く)
    ren = 0
    for depid, exports, _, _, _ in deps:
        for i, n in enumerate(img.imports):
            if n in exports:
                img.imports[i] = "_a64k." + n
                ren += 1
    if deps:
        print("a64kext: 依存する arm64 の kext %s から取り込む記号 %d" % (" ".join(d[0] for d in deps), ren))
    aot = b""
    if a.aot:
        sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
        import a64kaot
        starts = [o for o, _ in img.syms] + [f[3] for f in img.fix if f[1] == FIX_REBASE]
        aot, ni, nf, ne = a64kaot.translate(img.data, img.code + img.stubs, starts)
        print("a64kext: 先に訳した命令 %d (関数 %d、入口 %d)、%d バイト" % (ni, nf, ne, len(aot)))
    write_wrapper(img, bid, ver, os.path.join(a.o, "Contents", "MacOS", exe), vtblob, aot)
    nb = sum(1 for f in img.fix if f[1] == FIX_BIND)
    print("a64kext: %s (%s) image %#x、直し %d (bind %d)、取り込み %d、初期化 %d、後始末 %d" %
          (a.o, bid, len(img.data), len(img.fix), nb, len(img.imports), len(img.inits), len(img.terms)))


if __name__ == "__main__":
    main()
