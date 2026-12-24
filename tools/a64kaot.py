#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
#
# arm64 の kext のコードを先に x86_64 に訳す (tools/a64kext.py --aot が使う。WSL の clang が要る)。
# 1 命令を src/xnu-arch/a64kaot_rt.h のマクロ 1 つにした C を書き、clang に畳ませて、どこに置いても動く塊 (bytes) にする。
# 塊の先頭が入口 void run(struct a64_cpu *c, uint64_t img, const struct a64k_aot_ops *o): c->pc から、訳した所を出るまで動かす。
# 入口になれる所 (関数の頭、分岐の行き先、呼び出しと無条件の分岐の次) は全部表にある。表に無い pc ではすぐ戻る (呼ぶ側が 1 命令
# 解いてまた呼ぶ) ので、見落としがあっても遅くなるだけで壊れない
import concurrent.futures
import os
import shutil
import struct
import subprocess
import tempfile

L = "/usr/lib/llvm-21/bin/"
HERE = os.path.dirname(os.path.abspath(__file__))
CFLAGS = ["-target", "x86_64-unknown-none-elf", "-std=gnu17", "-O2", "-ffreestanding", "-fPIC", "-fvisibility=hidden", "-mno-red-zone",
          "-mno-sse", "-mno-mmx", "-mcx16", "-msoft-float", "-fno-stack-protector", "-fno-strict-aliasing", "-fno-asynchronous-unwind-tables",
          "-fno-unwind-tables", "-fcf-protection=none", "-Wall", "-Werror", "-Wno-unused-function", "-Wno-unused-label"]


def sx(v, n):
    return v - (1 << n) if v >> (n - 1) & 1 else v


def direct(w, a):
    """直接の分岐の行き先と種類: (行き先, 'b' 無条件 / 'l' bl / 'c' 条件)。違えば None"""
    if w & 0x7C000000 == 0x14000000:
        return a + sx(w & 0x3FFFFFF, 26) * 4, "l" if w >> 31 else "b"
    if w & 0x7E000000 == 0x34000000 or w & 0xFF000010 == 0x54000000:
        return a + sx(w >> 5 & 0x7FFFF, 19) * 4, "c"
    if w & 0x7E000000 == 0x36000000:
        return a + sx(w >> 5 & 0x3FFF, 14) * 4, "c"
    return None


GROUP = {8: "dp_imm", 9: "dp_imm", 4: "ldst", 6: "ldst", 12: "ldst", 14: "ldst", 5: "dp_reg", 13: "dp_reg", 7: "a64_simd", 15: "a64_simd"}


def translate(data, secs, starts, jobs=None):
    """data: image、secs: 命令のセクション [(番地, 大きさ)]、starts: 関数の頭の番地。塊と、訳した命令の数を返す"""
    secs = sorted((a, a + (s & ~3)) for a, s in secs)
    word = lambda a: struct.unpack_from("<I", data, a)[0]
    incode = lambda a: a & 3 == 0 and any(lo <= a < hi for lo, hi in secs)
    heads = set(s for s in starts if incode(s)) | {lo for lo, _ in secs}
    leaders = set(heads)
    for lo, hi in secs:
        for a in range(lo, hi, 4):
            w = word(a)
            d = direct(w, a)
            if d and incode(d[0]):
                leaders.add(d[0])
            if (d and d[1] != "c") or (w >> 25 == 0x6B):  # b、bl、br、blr、ret の次
                if a + 4 < hi:
                    leaders.add(a + 4)
    funcs = []
    for lo, hi in secs:
        hs = sorted(h for h in heads if lo <= h < hi)
        funcs += list(zip(hs, hs[1:] + [hi]))
    top = max(hi for _, hi in secs)
    tabf, tabe = [0] * (top // 4), [0] * (top // 4)
    srcs, n = [], 0
    for k, (lo, hi) in enumerate(funcs):
        ents = sorted(a for a in leaders if lo <= a < hi)
        out = ["FN(f%d)\n{\n\tswitch (e) {" % k]
        for i, a in enumerate(ents):
            tabf[a // 4], tabe[a // 4] = k + 1, i
            out.append("\tcase %d: goto L%x;" % (i, a))
        out.append("\tdefault: return;\n\t}")
        eset = set(ents)
        inside = lambda t: lo <= t < hi
        for a in range(lo, hi, 4):
            w = word(a)
            n += 1
            if a in eset:
                out.append("L%x:;" % a)
            g = w >> 25 & 15
            if g in (10, 11):
                d = direct(w, a)
                if d and d[1] == "b":
                    out.append("\tgoto L%x;" % d[0] if inside(d[0]) else "\tLEAVE(AT(%#xull));" % (d[0] & (1 << 64) - 1))
                elif d and d[1] == "c":
                    t = "goto L%x" % d[0] if inside(d[0]) else "LEAVE(next)"
                    out.append("\t{ B(%#x, %#xu); if (next != AT(%#x)) %s; }" % (a, w, a + 4, t))
                elif w >> 24 == 0xD5:
                    out.append("\t{ B(%#x, %#xu); }" % (a, w))
                else:  # bl、br、blr、ret、svc、brk
                    out.append("\t{ B(%#x, %#xu); LEAVE(next); }" % (a, w))
            elif g in GROUP:
                out.append("\tS(%#x, %s, %#xu);" % (a, GROUP[g], w))
            else:
                out.append("\tLEAVE(AT(%#x));" % a)
        out.append("\tLEAVE(AT(%#x));\n}" % hi)
        srcs.append(((hi - lo) // 4, "\n".join(out)))
    tmp = tempfile.mkdtemp(prefix="a64kaot-")
    try:
        with open(os.path.join(tmp, "string.h"), "w") as f:  # 標準の見出しの代わり (interp.c が使うもの)
            f.write("#pragma once\n#include <stddef.h>\n#define memcpy __builtin_memcpy\n#define memset __builtin_memset\n")
        inc = '#include "%s"\n' % os.path.join(HERE, "..", "src", "xnu-arch", "a64kaot_rt.h")
        files, cur, sz = [], [], 0
        for s, t in srcs + [(1 << 30, None)]:
            if cur and (t is None or sz + s > 1500):
                p = os.path.join(tmp, "t%d.c" % len(files))
                with open(p, "w") as f:
                    f.write(inc + "\n".join(cur))
                files.append(p)
                cur, sz = [], 0
            if t:
                cur.append(t)
                sz += s
        with open(os.path.join(tmp, "main.c"), "w") as f:
            f.write(inc + "const struct a64k_aot_ops *a64k_aot_o = (void *)1;\n")
            f.write("static const uint16_t tf[%d] = {%s};\nstatic const uint16_t te[%d] = {%s};\n" % (
                len(tabf), ",".join(map(str, tabf)), len(tabe), ",".join(map(str, tabe))))
            f.write("".join("FN(f%d);\n" % k for k in range(len(funcs))))
            f.write('__attribute__((section(".text.head"), used)) void run(struct a64_cpu *c, uint64_t img, const struct a64k_aot_ops *o)\n{\n'
                    "\ta64k_aot_o = o;\n\tfor (;;) {\n\t\tuint64_t p = c->pc - img, q = p >> 2;\n"
                    "\t\tif (q >= %d || (p & 3))\n\t\t\treturn;\n\t\tuint32_t e = te[q];\n\t\tswitch (tf[q]) {\n%s"
                    "\t\tdefault: return;\n\t\t}\n\t\tif (c->pc == img + p)\n\t\t\treturn;\n\t}\n}\n" % (
                        len(tabf), "".join("\t\tcase %d: f%d(c, img, e); break;\n" % (k + 1, k) for k in range(len(funcs)))))
        files.append(os.path.join(tmp, "main.c"))

        def cc(p):
            r = subprocess.run([L + "clang", *CFLAGS, "-isystem", tmp, "-c", p, "-o", p[:-1] + "o"], capture_output=True, text=True)
            if r.returncode:
                raise SystemExit("a64kaot: %s\n%s" % (p, r.stderr[:3000]))
            return p[:-1] + "o"
        with concurrent.futures.ThreadPoolExecutor(jobs or os.cpu_count()) as ex:
            objs = list(ex.map(cc, files))
        ld = os.path.join(tmp, "x.ld")
        with open(ld, "w") as f:
            f.write("ENTRY(run) SECTIONS { . = 0; .all : { *(.text.head) *(.text .text.*) *(.rodata .rodata.*) . = ALIGN(16); *(.data .data.*) "
                    "*(.bss .bss.* COMMON) . = ALIGN(16); } /DISCARD/ : { *(.comment) *(.note*) *(.eh_frame*) } }\n")
        elf = os.path.join(tmp, "x.elf")
        subprocess.run([L + "ld.lld", "-pie", "--no-dynamic-linker", "-z", "norelro", "-z", "notext", "-T", ld, "-o", elf, *objs], check=True)
        rel = subprocess.run([L + "llvm-readelf", "-r", "--wide", elf], capture_output=True, text=True, check=True).stdout
        if "R_X86_64" in rel:
            raise SystemExit("a64kaot: 塊に番地の直しが残っている\n" + rel[:1000])
        und = subprocess.run([L + "llvm-nm", "-u", elf], capture_output=True, text=True).stdout.strip()
        if und:
            raise SystemExit("a64kaot: 塊に解けない記号が残っている: " + und[:500])
        subprocess.run([L + "llvm-objcopy", "-O", "binary", "-j", ".all", elf, elf + ".bin"], check=True)
        with open(elf + ".bin", "rb") as f:
            return f.read(), n, len(funcs), sum(1 for x in tabf if x)
    finally:
        shutil.rmtree(tmp, ignore_errors=True)