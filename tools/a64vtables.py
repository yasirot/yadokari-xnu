#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
#
# カーネルの C++ のクラスの vtable の並びを、arm64e と x86_64 の両方で名前の列にする (internal/design/arm64.md の
# 「arm64 だけの kext」、段 K3)。tools/a64kext.py が、arm64 の kext のクラスの vtable を x86_64 の並びに直す表を作るのに使う。
#   python3 -I tools/a64vtables.py <arm64e のカーネル> <その dSYM の DWARF の Mach-O> <x86_64 の xnu.dylib> -o <出力.json>
# arm64e のカーネルは KDK のもの (kernel.release.t8103。ゲストと同じ版)。記号は dSYM から (カーネル自身には書き出しの記号しか無い)。
# x86_64 は yadokari-xnu が動かす xnu.dylib そのもの (ローカルの記号もある)。
# 出力: {"classes": {"9IOService": {"arm": [名前...], "x86": [名前...]}, ...}}。キーは __ZTV の後ろ (マングルしたクラス名)。
# 枠は vtable の番地点 (先頭の 2 語の後) から。0 か、次の記号か、コードを指さない値で終わる
import argparse
import bisect
import json
import struct
import sys


def macho(path):
    b = open(path, "rb").read()
    if struct.unpack_from(">I", b, 0)[0] == 0xCAFEBABE:
        die("fat は渡さない")
    ct = struct.unpack_from("<I", b, 4)[0]
    ncmds = struct.unpack_from("<I", b, 16)[0]
    o, segs, syms = 32, [], []
    for _ in range(ncmds):
        cmd, csz = struct.unpack_from("<II", b, o)
        if cmd == 0x19:
            name = b[o + 8:o + 24].split(b"\0")[0].decode()
            vm, vs, fo, fs = struct.unpack_from("<QQQQ", b, o + 24)
            ns = struct.unpack_from("<I", b, o + 64)[0]
            sects = []
            for k in range(ns):
                so = o + 72 + k * 80
                sects.append((b[so:so + 16].split(b"\0")[0].decode(), struct.unpack_from("<QQ", b, so + 32), struct.unpack_from("<I", b, so + 64)[0]))
            segs.append((name, vm, vs, fo, fs, sects))
        elif cmd == 0x2:
            symoff, nsyms, stroff, strsize = struct.unpack_from("<IIII", b, o + 8)
            for i in range(nsyms):
                sx, ty, sect, desc, val = struct.unpack_from("<IBBHQ", b, symoff + i * 16)
                if ty & 0xE0 or ty & 0x0E != 0x0E:
                    continue
                syms.append((val, b[stroff + sx:b.index(b"\0", stroff + sx)].decode(errors="replace")))
        o += csz
    return b, ct, segs, syms


def die(m):
    sys.exit("a64vtables: " + m)


class Img:
    def __init__(self, path, sympath=None):
        self.b, self.ct, self.segs, syms = macho(path)
        if sympath:
            _, _, _, syms = macho(sympath)
        self.base = [s for s in self.segs if s[0] == "__TEXT"][0][1]
        # 同じ番地に名前が複数あれば、__Z で始まるものを選ぶ (ltmp など一時の名前より)
        self.name = {}
        for a, n in syms:
            if a not in self.name or (n.startswith("__Z") and not self.name[a].startswith("__Z")):
                self.name[a] = n
        self.addrs = sorted(self.name)
        self.vt = [(a, n) for a, n in syms if n.startswith("__ZTV")]
        self.code = [(s[1], s[1] + s[2]) for s in self.segs if any(f & 0x80000400 for _, _, f in s[5])]

    def u64(self, vm):
        for name, v, vs, fo, fs, _ in self.segs:
            if v <= vm < v + fs:
                return struct.unpack_from("<Q", self.b, fo + vm - v)[0]
        return None

    def is_code(self, a):
        return any(lo <= a < hi for lo, hi in self.code)

    def target(self, raw):
        if self.ct == 0x0100000C:  # arm64e のカーネル: chained fixups の ARM64E_KERNEL (7)。番地は __TEXT からのずれ
            if raw >> 62 & 1:
                return None  # bind (カーネルには無いはず)
            off = raw & 0xFFFFFFFF if raw >> 63 else raw & 0x7FFFFFFFFFF
            return self.base + off
        return raw  # x86_64 の dylib (DYLD_INFO): ファイルの値がそのまま (ずらす前の) 番地

    def vtables(self):
        out = {}
        for a, n in self.vt:
            i = bisect.bisect_right(self.addrs, a)
            end = self.addrs[i] if i < len(self.addrs) else a + 8 * 4096
            names = []
            p = a + 16
            while p < end:
                raw = self.u64(p)
                if not raw:
                    break
                t = self.target(raw)
                if t is None or not self.is_code(t):
                    break
                names.append(self.name.get(t, "?%x" % (t - self.base)))
                p += 8
            out[n[5:]] = names
        return out


def kext_vtables(path):
    """
    fat の kext (KDK の Apple の kext。x86_64 と arm64e) の、両方のスライスの vtable を名前の列にする。kext の中の関数は記号の表、
    取り込んだ関数 (カーネルなど) はその記号の名前。arm64e は chained fixups (ARM64E_KERNEL)、x86_64 は昔ながらの再配置
    (外の記号は外部の再配置、kext の中は値がそのまま番地)
    """
    b = open(path, "rb").read()
    if struct.unpack_from(">I", b, 0)[0] != 0xCAFEBABE:
        die("%s は fat でない" % path)
    out = {}
    for i in range(struct.unpack_from(">I", b, 4)[0]):
        ct, cs, fo, sz, al = struct.unpack_from(">IIIII", b, 8 + i * 20)
        m = b[fo:fo + sz]
        ncmds = struct.unpack_from("<I", m, 16)[0]
        o, segs, syms, cf, dys, st = 32, [], [], None, None, None
        for _ in range(ncmds):
            cmd, csz = struct.unpack_from("<II", m, o)
            if cmd == 0x19:
                segs.append((m[o + 8:o + 24].split(b"\0")[0].decode(),) + struct.unpack_from("<QQQQii", m, o + 24))
            elif cmd == 0x2:
                st = struct.unpack_from("<IIII", m, o + 8)
            elif cmd == 0xB:
                dys = struct.unpack_from("<18I", m, o + 8)
            elif cmd == 0x80000034:
                cf = struct.unpack_from("<II", m, o + 8)
            o += csz
        symoff, nsyms, stroff, strsize = st
        allsym = []
        for k in range(nsyms):
            sx, ty, sect, desc, val = struct.unpack_from("<IBBHQ", m, symoff + k * 16)
            allsym.append((ty, val, m[stroff + sx:m.index(b"\0", stroff + sx)].decode(errors="replace")))
        name = {}
        for ty, val, n in allsym:
            if ty & 0xE0 == 0 and ty & 0x0E == 0x0E and (val not in name or n.startswith("__Z")):
                name[val] = n

        def u64(vm):
            for sn, v, vs, f, fs, mp, ip in segs:
                if v <= vm < v + fs:
                    return struct.unpack_from("<Q", m, f + vm - v)[0]
            return None

        slot = {}  # vtable の枠の番地 → 名前
        if ct == 0x0100000C:  # arm64e: chained fixups
            fo2 = cf[0]
            ver, starts_off, imp_off, sym_off, imp_cnt, imp_fmt, sym_fmt = struct.unpack_from("<IIIIIII", m, fo2)
            imports = []
            for k in range(imp_cnt):
                v = struct.unpack_from("<I", m, fo2 + imp_off + k * 4)[0]
                p = fo2 + sym_off + (v >> 9)
                imports.append(m[p:m.index(b"\0", p)].decode())
            def arm_name(vm):
                raw = u64(vm)
                if raw is None:
                    return None
                if raw >> 62 & 1:
                    return imports[raw & 0xFFFF]
                t = raw & 0xFFFFFFFF if raw >> 63 else raw & 0x7FFFFFFFFFF
                if not any(s[1] <= t < s[1] + s[2] and s[6] & 4 for s in segs):
                    return None  # コードを指さない: vtable の終わり
                return name.get(t, "?%x" % t)
            getname = arm_name
        else:  # x86_64: 外部の再配置 (kext の r_address は最初のセグメントの頭から)
            base = segs[0][1]
            ext = {}
            for k in range(dys[15]):
                ra, info = struct.unpack_from("<iI", m, dys[14] + k * 8)
                if (info >> 27) & 1:
                    ext[base + ra] = allsym[info & 0xFFFFFF][2]
            def x86_name(vm):
                if vm in ext:
                    return ext[vm]
                raw = u64(vm)
                if raw is None or raw == 0:
                    return None
                return name.get(raw, "?%x" % raw)
            getname = x86_name
        addrs = sorted(name)
        res = {}
        for ty, val, n in allsym:
            if not n.startswith("__ZTV") or ty & 0x0E != 0x0E or ty & 0xE0:
                continue
            j = bisect.bisect_right(addrs, val)
            end = addrs[j] if j < len(addrs) else val + 8 * 4096
            names, p = [], val + 16
            while p < end:
                nm = getname(p)
                if nm is None:
                    break
                names.append(nm)
                p += 8
            res[n[5:]] = names
        out["arm" if ct == 0x0100000C else "x86"] = res
    return out


def return_kinds(dsym):
    """
    DWARF (llvm-dwarfdump) から、関数の戻り値のうち x86_64 と arm64 で渡し方が違うものを名前ごとに出す:
    u8/s8/u16/s16 (arm64 の呼ぶ側は 32 ビットまで広がっていると思う。x86_64 の呼ばれた側は下のバイトしか決めない)、
    sret (構造体を隠れたポインタで返す: arm64 は x8、x86_64 は第 1 引数)、fp (浮動小数点: arm64 は v0、x86_64 は xmm0)
    """
    import re
    import subprocess
    p = subprocess.Popen(["/usr/lib/llvm-21/bin/llvm-dwarfdump", "--debug-info", dsym], stdout=subprocess.PIPE, text=True,
                         errors="replace", bufsize=1 << 20)
    die = re.compile(r"^0x([0-9a-f]+):\s+DW_TAG_(\w+)")
    attr = re.compile(r"^\s+DW_AT_(\w+)\s+\((.*)\)\s*$")
    types, funcs = {}, []
    cur = None

    def done(c):
        if c is None:
            return
        tag, a = c[1], c[2]
        if tag == "subprogram":
            if "linkage_name" in a and "type" in a:
                funcs.append(("_" + a["linkage_name"].strip('"'), a["type"]))
            elif "name" in a and "type" in a and "external" in a:
                # C の関数には linkage_name が無い (developer_mode_state など、bool を返すもの)
                funcs.append(("_" + a["name"].strip('"'), a["type"]))
        elif tag in ("base_type", "typedef", "class_type", "structure_type", "union_type", "enumeration_type", "const_type",
                     "volatile_type", "pointer_type", "reference_type", "rvalue_reference_type", "ptr_to_member_type"):
            types[c[0]] = (tag, a.get("name", "").strip('"'), a.get("byte_size"), a.get("calling_convention"), a.get("type"),
                           a.get("encoding"))

    for line in p.stdout:
        m = die.match(line)
        if m:
            done(cur)
            cur = (int(m.group(1), 16), m.group(2), {})
            continue
        if cur is None:
            continue
        m = attr.match(line)
        if m and m.group(1) in ("linkage_name", "type", "name", "byte_size", "calling_convention", "encoding", "external"):
            v = m.group(2)
            if m.group(1) == "type":
                v = int(v.split()[0], 16)
            cur[2][m.group(1)] = v
    done(cur)
    p.wait()

    def kind(ref, depth=0):
        t = types.get(ref)
        if t is None or depth > 16:
            return None
        tag, name, size, cc, sub, enc = t
        if tag in ("typedef", "const_type", "volatile_type"):
            return kind(sub, depth + 1)
        if tag in ("pointer_type", "reference_type", "rvalue_reference_type"):
            return None
        sz = int(size, 16) if size else 0
        if tag in ("class_type", "structure_type", "union_type"):
            return "sret" if (cc and "reference" in cc) or sz > 16 else None
        if tag == "base_type":
            if enc and "float" in enc:
                return "fp"
            if sz in (1, 2):
                signed = enc in ("DW_ATE_signed", "DW_ATE_signed_char")
                return ("s" if signed else "u") + ("8" if sz == 1 else "16")
            return None
        if tag == "enumeration_type":
            return {1: "u8", 2: "u16"}.get(sz)
        return None

    out = {}
    for n, ref in funcs:
        k = kind(ref)
        if k:
            out[n] = k
    return out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("arm")
    ap.add_argument("armsym")
    ap.add_argument("x86")
    ap.add_argument("-o", required=True)
    ap.add_argument("--kext", action="append", default=[], help="fat の kext の実行ファイル (KDK の IOSurface など。何度でも)")
    a = ap.parse_args()
    arm = Img(a.arm, a.armsym).vtables()
    x86 = Img(a.x86).vtables()
    fromkext = set()
    for kp in a.kext:
        kv = kext_vtables(kp)
        n0 = len(arm)
        arm.update(kv.get("arm", {}))
        x86.update(kv.get("x86", {}))
        fromkext |= set(kv.get("x86", {}))
        print("a64vtables: %s から arm64 %d、x86_64 %d クラス" % (kp, len(kv.get("arm", {})), len(kv.get("x86", {}))))
    both = sorted(set(arm) & set(x86))
    ret = return_kinds(a.armsym)
    out = {"classes": {k: dict({"arm": arm[k], "x86": x86[k]}, **({"kext": True} if k in fromkext else {})) for k in both}, "ret": ret}
    import collections
    print("a64vtables: 戻り値の渡し方が違う関数 %d (%s)" % (len(ret), dict(collections.Counter(ret.values()))))
    with open(a.o, "w") as f:
        json.dump(out, f, separators=(",", ":"))
    # 名前で対にできない arm64 の枠の数 (arm64 にしか無い関数)
    unpaired = sum(1 for k in both for n in arm[k] if n not in set(x86[k]))
    print("a64vtables: arm64 %d、x86_64 %d、両方 %d クラス。対にできない arm64 の枠 %d" % (len(arm), len(x86), len(both), unpaired))
    for k in ("8OSObject", "11OSMetaClass", "15IORegistryEntry", "9IOService"):
        if k in out["classes"]:
            c = out["classes"][k]
            print("  %s: arm64 %d 枠、x86_64 %d 枠、対にできない %s" % (k, len(c["arm"]), len(c["x86"]), [n for n in c["arm"] if n not in set(c["x86"])][:8]))


if __name__ == "__main__":
    main()
