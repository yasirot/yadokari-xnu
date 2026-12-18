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
FIX_REBASE, FIX_BIND = 0, 1
DESC_MAGIC = 0x4B343641  # 'A64K'
DESC_VERSION = 2
DESC_SIZE = 192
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
    img.exports = [(x["value"], x["name"]) for x in allsyms if x["type"] & 0x0F == 0x0F and not x["type"] & 0xE0 and not x["type"] & 0x10]
    km = [x for x in allsyms if x["name"] == "_kmod_info" and x["type"] & 0x0E == 0x0E]
    if not km:
        die("_kmod_info が無い")
    k = km[0]["value"]
    img.start, img.stop = rebase_at.get(k + KMOD_START), rebase_at.get(k + KMOD_STOP)
    if img.start is None:
        die("kmod_info の start が無い")
    return img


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
    for vtoff, n, names, vals in vts:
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
    # 依存する arm64 の kext のクラス (--arm-dep): (名前, arm64 の枠の名前, 親のカーネルのクラス)
    for n2, names2, b2 in deps:
        base.setdefault(n2, b2)
    depnames = {n2: names2 for n2, names2, b2 in deps}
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
    kc = sorted(k for k in want if k in kern)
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
    flags = bytes((1 if method_token(n) in ("C1", "C2", "D1", "D2") else 0) | (RET_KIND.get(rk.get(n), 0) << 4) for n in img.imports)
    body = struct.pack("<IIIIII", 0x31305456, len(kc), len(kx), getmeta[0], strs_off, flags_off) + kc_ent + kx_ent + arrays + strs + flags
    unpaired = sum(1 for k in kc for v in pair_slots(kern[k]["arm"], kern[k]["x86"]) if v < 0)
    info = ["%s (親 %s [%s]、arm64 %d 枠 → x86_64 %d 枠)" % (n[5:], b, h, len(names), len(recipe)) for _, b, names, recipe, n, h in kx]
    if internal:
        info.append("kext の中だけのクラス %d: %s" % (len(internal), " ".join(internal)))
    return bytes(body), info, len(kc), unpaired


# ---------- 外枠 (x86_64 の MH_OBJECT) ----------

def write_wrapper(img, bid, ver, out_exe, vtblob=b""):
    exps = sorted(set(img.exports))
    und0 = 1 + len(exps)  # 記号の表: 0 番が _kmod_info、続いて書き出す記号、その後が未定義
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
    fix = bytearray()
    for off, kind, idx, val in img.fix:
        fix += struct.pack("<IIIIq", off, kind, idx, 0, val)
    ent_off = len(fix)
    for v in img.inits + img.terms:
        fix += struct.pack("<Q", v)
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
    return pl["CFBundleIdentifier"], exports, classes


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
    libs = pl.get("OSBundleLibraries", {})
    for lib in a.drop_lib:
        if libs.pop(lib, None) is not None:
            print("a64kext: 依存 %s を外した (その記号は解けないまま。呼べば止まる)" % lib)
    pl["CFBundleExecutable"] = exe
    pl["YDKA64Wrapped"] = True
    with open(os.path.join(a.o, "Contents", "Info.plist"), "wb") as f:
        plistlib.dump(pl, f)
    deps = [load_arm_dep(p) for p in a.arm_dep]
    vtblob, info = b"", []
    if any(n.startswith("__ZTV") for _, n in img.syms) or any(n.startswith("__ZTV") for n in img.imports):
        if not a.vt:
            die("C++ の kext には --vt (tools/a64vtables.py の表) が要る")
        with open(a.vt) as f:
            vtblob, info, nkc, unp = build_vt(img, json.load(f), [c for _, _, cl in deps for c in cl])
        print("a64kext: C++ のクラス %d (%s)。カーネルのクラスの表 %d (arm64 にしか無い枠 %d)" % (len(info), "、".join(info), nkc, unp))
    # 依存する arm64 の kext が書き出した記号は、_a64k. を付けた名前で取り込む (kxld がその kext の外枠から解く)
    ren = 0
    for depid, exports, _ in deps:
        for i, n in enumerate(img.imports):
            if n in exports:
                img.imports[i] = "_a64k." + n
                ren += 1
    if deps:
        print("a64kext: 依存する arm64 の kext %s から取り込む記号 %d" % (" ".join(d[0] for d in deps), ren))
    write_wrapper(img, bid, ver, os.path.join(a.o, "Contents", "MacOS", exe), vtblob)
    nb = sum(1 for f in img.fix if f[1] == FIX_BIND)
    print("a64kext: %s (%s) image %#x、直し %d (bind %d)、取り込み %d、初期化 %d、後始末 %d" %
          (a.o, bid, len(img.data), len(img.fix), nb, len(img.imports), len(img.inits), len(img.terms)))


if __name__ == "__main__":
    main()
